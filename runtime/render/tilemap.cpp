// Grid, Tilemap and TilemapRenderer (tilemap.h): serialized loaders, cell geometry, and chunked drawing.
#include "render/tilemap.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <unordered_map>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "player/player.h"
#include "render/material.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::render {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

#define OFF(T, m) static_cast<uint32_t>(offsetof(T, m))

int32_t prop_main_tex() { static int32_t id = property_id("_MainTex"); return id; }
int32_t prop_alpha_tex() { static int32_t id = property_id("_AlphaTex"); return id; }
int32_t prop_enable_ext_alpha() { static int32_t id = property_id("_EnableExternalAlpha"); return id; }
int32_t prop_renderer_color() { static int32_t id = property_id("_RendererColor"); return id; }
int32_t prop_flip() { static int32_t id = property_id("_Flip"); return id; }

int32_t floor_div(int32_t a, int32_t b) {
    if (b <= 0) return 0;
    int32_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

Color mul(const Color& a, const Color& b) { return {a.r * b.r, a.g * b.g, a.b * b.b, a.a * b.a}; }

bool same_matrix(const Matrix4& a, const Matrix4& b) { return std::memcmp(a.m, b.m, sizeof a.m) == 0; }

}  // namespace

// --- grid geometry ------------------------------------------------------------------------------------------------

Vector3 grid_swizzle(int32_t swizzle, const Vector3& v) {
    switch (swizzle) {
        case 1: return {v.x, v.z, v.y};  // XZY
        case 2: return {v.y, v.x, v.z};  // YXZ
        case 3: return {v.y, v.z, v.x};  // YZX
        case 4: return {v.z, v.x, v.y};  // ZXY
        case 5: return {v.z, v.y, v.x};  // ZYX
        default: return v;               // XYZ
    }
}

Vector3 grid_inverse_swizzle(int32_t swizzle, const Vector3& v) {
    switch (swizzle) {
        case 1: return {v.x, v.z, v.y};
        case 2: return {v.y, v.x, v.z};
        case 3: return {v.z, v.x, v.y};
        case 4: return {v.y, v.z, v.x};
        case 5: return {v.z, v.y, v.x};
        default: return v;
    }
}

Vector3 GridGeometry::cell_to_local_interpolated(const Vector3& c) const {
    const Vector3 s{cell_size.x + cell_gap.x, cell_size.y + cell_gap.y, cell_size.z + cell_gap.z};
    Vector3 l{0, 0, 0};
    switch (CellLayout(layout)) {
        case CellLayout::Hexagon: {
            // Point-top hexagons: odd rows shift half a cell right; rows are 3/4 of a cell apart.
            const int32_t row = int32_t(std::floor(c.y + 0.5f));
            l = {(c.x + ((row & 1) ? 0.5f : 0.0f)) * s.x, c.y * s.y * 0.75f, c.z * s.z};
            break;
        }
        case CellLayout::Isometric:
            l = {(c.x - c.y) * s.x * 0.5f, (c.x + c.y) * s.y * 0.5f, c.z * s.z};
            break;
        case CellLayout::IsometricZAsY:
            l = {(c.x - c.y) * s.x * 0.5f, (c.x + c.y) * s.y * 0.5f + c.z * s.z * 0.5f, 0.0f};
            break;
        default:
            l = {c.x * s.x, c.y * s.y, c.z * s.z};
            break;
    }
    return grid_swizzle(swizzle, l);
}

Vector3 GridGeometry::local_to_cell_interpolated(const Vector3& local) const {
    const Vector3 l = grid_inverse_swizzle(swizzle, local);
    const Vector3 s{cell_size.x + cell_gap.x, cell_size.y + cell_gap.y, cell_size.z + cell_gap.z};
    auto div = [](float a, float b) { return b != 0.0f ? a / b : 0.0f; };
    switch (CellLayout(layout)) {
        case CellLayout::Hexagon: {
            const float y = div(l.y, s.y * 0.75f);
            const int32_t row = int32_t(std::floor(y + 0.5f));
            return {div(l.x, s.x) - ((row & 1) ? 0.5f : 0.0f), y, div(l.z, s.z)};
        }
        case CellLayout::Isometric:
        case CellLayout::IsometricZAsY: {
            const float a = div(l.x, s.x * 0.5f), b = div(l.y, s.y * 0.5f);
            return {(a + b) * 0.5f, (b - a) * 0.5f, layout == int32_t(CellLayout::Isometric) ? div(l.z, s.z) : 0.0f};
        }
        default:
            return {div(l.x, s.x), div(l.y, s.y), div(l.z, s.z)};
    }
}

Vector3Int GridGeometry::local_to_cell(const Vector3& local) const {
    const Vector3 c = local_to_cell_interpolated(local);
    if (layout == int32_t(CellLayout::Hexagon))  // nearest cell center
        return {int32_t(std::floor(c.x + 0.5f)), int32_t(std::floor(c.y + 0.5f)), int32_t(std::floor(c.z + 0.5f))};
    return {int32_t(std::floor(c.x)), int32_t(std::floor(c.y)), int32_t(std::floor(c.z))};
}

// --- Tilemap ------------------------------------------------------------------------------------------------------

uint64_t Tilemap::key(const Vector3Int& p) {
    // 24 bits per axis covers every cell a tilemap can address in practice; z keeps 16.
    return (uint64_t(uint32_t(p.x) & 0xffffffu)) | (uint64_t(uint32_t(p.y) & 0xffffffu) << 24) |
           (uint64_t(uint32_t(p.z) & 0xffffu) << 48);
}

const Tilemap::Tile* Tilemap::find(const Vector3Int& p) const {
    auto it = index.find(key(p));
    return it == index.end() ? nullptr : &tiles[it->second];
}

Tilemap::Tile* Tilemap::find(const Vector3Int& p) {
    auto it = index.find(key(p));
    return it == index.end() ? nullptr : &tiles[it->second];
}

Tilemap::Tile& Tilemap::cell(const Vector3Int& p) {
    auto it = index.find(key(p));
    if (it != index.end()) return tiles[it->second];
    Tile t;
    t.pos = p;
    t.sprite = kNone;
    t.matrix = add_matrix(Matrix4::identity());
    t.color = add_color({1, 1, 1, 1});
    index.emplace(key(p), uint32_t(tiles.size()));
    tiles.push_back(t);
    touch();
    return tiles.back();
}

void Tilemap::remove(const Vector3Int& p) {
    auto it = index.find(key(p));
    if (it == index.end()) return;
    const uint32_t i = it->second;
    index.erase(it);
    if (i + 1 != tiles.size()) {
        tiles[i] = tiles.back();
        index[key(tiles[i].pos)] = i;
    }
    tiles.pop_back();
    touch();
}

void Tilemap::clear() {
    tiles.clear();
    index.clear();
    touch();
}

uint32_t Tilemap::add_matrix(const Matrix4& m) {
    for (size_t i = 0; i < matrices.size(); i++)
        if (same_matrix(matrices[i], m)) return uint32_t(i);
    matrices.push_back(m);
    return uint32_t(matrices.size() - 1);
}

uint32_t Tilemap::add_color(const Color& c) {
    for (size_t i = 0; i < colors.size(); i++)
        if (colors[i].r == c.r && colors[i].g == c.g && colors[i].b == c.b && colors[i].a == c.a) return uint32_t(i);
    colors.push_back(c);
    return uint32_t(colors.size() - 1);
}

uint32_t Tilemap::add_sprite(Sprite* s) {
    if (!s) return kNone;
    for (size_t i = 0; i < sprites.size(); i++)
        if (sprites[i] == s) return uint32_t(i);
    sprites.push_back(s);
    return uint32_t(sprites.size() - 1);
}

Grid* Tilemap::layout_grid() const {
    Transform* t = game_object ? game_object->transform() : nullptr;
    for (; t; t = t->parent) {
        if (!t->game_object) continue;
        for (Component* c : t->game_object->components)
            if (c && !c->is_destroyed() && c->class_id == ClassID::Grid) return static_cast<Grid*>(c);
    }
    return nullptr;
}

GridGeometry Tilemap::geometry() const {
    GridGeometry g;
    if (Grid* grid = layout_grid()) {
        g.cell_size = grid->cell_size;
        g.cell_gap = grid->cell_gap;
        g.layout = grid->cell_layout;
        g.swizzle = grid->cell_swizzle;
    }
    return g;
}

Vector3 Tilemap::cell_center_local(const Vector3Int& p) const {
    return geometry().cell_to_local_interpolated(
        {float(p.x) + tile_anchor.x, float(p.y) + tile_anchor.y, float(p.z) + tile_anchor.z});
}

int32_t Tilemap::current_frame(const Tile& t) const {
    if (t.anim >= anims.size()) return -1;
    const Anim& a = anims[t.anim];
    const int32_t n = int32_t(a.sprites.size());
    if (n <= 0) return -1;
    if (t.anim_frame_override >= 0) return t.anim_frame_override % n;
    if (a.flags & 2u) return 0;  // PauseAnimation
    const player::State& st = player::state;
    const double now = (a.flags & 8u) ? st.unscaled_time : st.time;
    const double fps = double(a.speed) * double(animation_frame_rate);
    if (fps <= 0.0) return 0;
    const int64_t f = int64_t(std::floor((now + double(a.time_offset)) * fps));
    if (a.flags & 1u) return int32_t(std::clamp<int64_t>(f, 0, n - 1));  // LoopOnce
    const int64_t m = f % n;
    return int32_t(m < 0 ? m + n : m);
}

Sprite* Tilemap::current_sprite(const Tile& t) const {
    const int32_t f = current_frame(t);
    if (f >= 0) return anims[t.anim].sprites[size_t(f)];
    return t.sprite < sprites.size() ? sprites[t.sprite] : nullptr;
}

bool Tilemap::local_bounds(Vector3& center, Vector3& extents) const {
    bool any = false;
    Vector3 lo{0, 0, 0}, hi{0, 0, 0};
    for (const Tile& t : tiles) {
        Sprite* sp = current_sprite(t);
        if (!sp || sp->is_destroyed()) continue;
        const Vector3 c = cell_center_local(t.pos);
        const Matrix4 m = orientation_matrix * (t.matrix < matrices.size() ? matrices[t.matrix] : Matrix4::identity());
        for (int i = 0; i < 4; i++) {
            const Vector3 corner{sp->bounds_center.x + ((i & 1) ? 1 : -1) * sp->bounds_extents.x,
                                 sp->bounds_center.y + ((i & 2) ? 1 : -1) * sp->bounds_extents.y, 0};
            Vector3 p = m.point(corner);
            p = {p.x + c.x, p.y + c.y, p.z + c.z};
            if (!any) {
                lo = hi = p;
                any = true;
            } else {
                lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
                hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
            }
        }
    }
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
    return any;
}

void Tilemap::compress_bounds() {
    if (tiles.empty()) {
        origin = {};
        size = {};
        return;
    }
    Vector3Int lo = tiles[0].pos, hi = tiles[0].pos;
    for (const Tile& t : tiles) {
        lo = {std::min(lo.x, t.pos.x), std::min(lo.y, t.pos.y), std::min(lo.z, t.pos.z)};
        hi = {std::max(hi.x, t.pos.x), std::max(hi.y, t.pos.y), std::max(hi.z, t.pos.z)};
    }
    origin = lo;
    size = {hi.x - lo.x + 1, hi.y - lo.y + 1, hi.z - lo.z + 1};
}

// --- TilemapRenderer cache ----------------------------------------------------------------------------------------

struct TilemapRenderer::Cache {
    struct Run {
        Texture2D* texture = nullptr;
        Texture2D* alpha = nullptr;
        const Sprite* sprite = nullptr;  // for its secondary textures
        uint32_t first_vertex = 0, vertex_count = 0;
        uint32_t first_index = 0, index_count = 0;
    };
    struct Chunk {
        Vector3Int key;
        std::vector<uint32_t> tiles;          // tile indices, in draw order
        std::vector<uint32_t> anim_tiles;     // positions in `tiles` of animated tiles
        std::vector<int32_t> anim_frames;     // the frames the geometry was built with
        std::vector<Vector3> pos;
        std::vector<Vector2> uv;
        std::vector<Color> col;
        std::vector<uint16_t> idx;
        std::vector<Run> runs;
        Vector3 lo{0, 0, 0}, hi{0, 0, 0};
        bool built = false;
        bool empty = true;
    };
    const Tilemap* tilemap = nullptr;
    uint64_t version = 0;
    Vector3Int chunk_size;
    int32_t sort_order = -1;
    std::vector<Chunk> chunks;  // in draw order
    int refreshed_frame = -1;   // refresh_cache ran this frame
    Vector3 lo{0, 0, 0}, hi{0, 0, 0};  // all chunks
};

TilemapRenderer::~TilemapRenderer() {
    begin_destroy();
    delete cache;
}

void TilemapRenderer::on_retire() {
    Renderer::on_retire();
    delete cache;
    cache = nullptr;
}

Tilemap* TilemapRenderer::tilemap() const {
    if (!game_object) return nullptr;
    for (Component* c : game_object->components)
        if (c && !c->is_destroyed() && c->class_id == ClassID::Tilemap) return static_cast<Tilemap*>(c);
    return nullptr;
}

void TilemapRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    Tilemap* tm = tilemap();
    if (!tm || !tm->local_bounds(center, extents)) {
        center = {0, 0, 0};
        extents = {0, 0, 0};
    }
}

namespace {

// Orders cells as the renderer's SortOrder draws them: the named corner first (z, then rows, then columns).
bool cell_before(int32_t sort_order, const Vector3Int& a, const Vector3Int& b) {
    if (a.z != b.z) return a.z < b.z;
    const bool top = sort_order == 2 || sort_order == 3;
    const bool right = sort_order == 1 || sort_order == 3;
    if (a.y != b.y) return top ? a.y > b.y : a.y < b.y;
    if (a.x != b.x) return right ? a.x > b.x : a.x < b.x;
    return false;
}

// Appends a tile's sprite geometry (in the tilemap's local space) and extends the last run or starts one.
void append_tile(const Tilemap& tm, const Tilemap::Tile& t, Sprite* sp, std::vector<Vector3>& pos,
                 std::vector<Vector2>& uv, std::vector<Color>& col, std::vector<uint16_t>& idx,
                 std::vector<TilemapRenderer::Cache::Run>& runs, Vector3& lo, Vector3& hi, bool& empty) {
    if (!sp || sp->is_destroyed() || sp->positions.empty() || sp->indices.empty()) return;
    const size_t vn = sp->positions.size();
    using Run = TilemapRenderer::Cache::Run;
    Texture2D* tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
    Texture2D* alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
    // A run's indices are 16-bit, relative to its first vertex.
    if (runs.empty() || runs.back().texture != tex || runs.back().alpha != alpha ||
        (!sp->secondary_textures.empty() && runs.back().sprite != sp) || runs.back().vertex_count + vn > 0xffffu) {
        Run r;
        r.texture = tex;
        r.alpha = alpha;
        r.sprite = sp;
        r.first_vertex = uint32_t(pos.size());
        r.first_index = uint32_t(idx.size());
        runs.push_back(r);
    }
    Run& run = runs.back();
    const uint32_t base = run.vertex_count;
    const Vector3 c = tm.cell_center_local(t.pos);
    const Matrix4 m =
        tm.orientation_matrix * (t.matrix < tm.matrices.size() ? tm.matrices[t.matrix] : Matrix4::identity());
    const Color color = mul(t.color < tm.colors.size() ? tm.colors[t.color] : Color{1, 1, 1, 1}, tm.color);
    for (size_t i = 0; i < vn; i++) {
        Vector3 p = m.point(sp->positions[i]);
        p = {p.x + c.x, p.y + c.y, p.z + c.z};
        pos.push_back(p);
        uv.push_back(i < sp->uvs.size() ? sp->uvs[i] : Vector2{0, 0});
        col.push_back(color);
        if (empty) {
            lo = hi = p;
            empty = false;
        } else {
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
    }
    for (uint16_t ix : sp->indices) idx.push_back(uint16_t(base + ix));
    run.vertex_count += uint32_t(vn);
    run.index_count += uint32_t(sp->indices.size());
}

void build_chunk(const Tilemap& tm, TilemapRenderer::Cache::Chunk& ch) {
    ch.pos.clear();
    ch.uv.clear();
    ch.col.clear();
    ch.idx.clear();
    ch.runs.clear();
    ch.empty = true;
    ch.anim_frames.clear();
    for (uint32_t ti : ch.tiles) {
        const Tilemap::Tile& t = tm.tiles[ti];
        append_tile(tm, t, tm.current_sprite(t), ch.pos, ch.uv, ch.col, ch.idx, ch.runs, ch.lo, ch.hi, ch.empty);
    }
    for (uint32_t k : ch.anim_tiles) ch.anim_frames.push_back(tm.current_frame(tm.tiles[ch.tiles[k]]));
    ch.built = true;
}

// Rebuilds the chunk list when the tilemap or the chunking changed; refreshes animated chunks.
void refresh_cache(TilemapRenderer* r, const Tilemap& tm) {
    if (!r->cache) r->cache = new TilemapRenderer::Cache();
    auto& c = *r->cache;
    const bool same_frame = c.refreshed_frame == frame_number() && c.tilemap == &tm && c.version == tm.version;
    if (same_frame) return;
    c.refreshed_frame = frame_number();
    const Vector3Int cs{std::max(1, r->chunk_size.x), std::max(1, r->chunk_size.y), std::max(1, r->chunk_size.z)};
    if (c.tilemap != &tm || c.version != tm.version || c.sort_order != r->sort_order || c.chunk_size.x != cs.x ||
        c.chunk_size.y != cs.y || c.chunk_size.z != cs.z) {
        c.tilemap = &tm;
        c.version = tm.version;
        c.sort_order = r->sort_order;
        c.chunk_size = cs;
        c.chunks.clear();
        std::unordered_map<uint64_t, size_t> by_key;
        for (uint32_t i = 0; i < tm.tiles.size(); i++) {
            const Tilemap::Tile& t = tm.tiles[i];
            if (t.sprite == Tilemap::kNone && t.anim == Tilemap::kNone) continue;
            const Vector3Int k{floor_div(t.pos.x, cs.x), floor_div(t.pos.y, cs.y), floor_div(t.pos.z, cs.z)};
            auto [it, inserted] = by_key.emplace(Tilemap::key(k), c.chunks.size());
            if (inserted) {
                c.chunks.emplace_back();
                c.chunks.back().key = k;
            }
            c.chunks[it->second].tiles.push_back(i);
        }
        const int32_t so = r->sort_order;
        std::sort(c.chunks.begin(), c.chunks.end(),
                  [so](const auto& a, const auto& b) { return cell_before(so, a.key, b.key); });
        for (auto& ch : c.chunks) {
            std::sort(ch.tiles.begin(), ch.tiles.end(),
                      [&](uint32_t a, uint32_t b) { return cell_before(so, tm.tiles[a].pos, tm.tiles[b].pos); });
            for (uint32_t k = 0; k < ch.tiles.size(); k++)
                if (tm.tiles[ch.tiles[k]].anim != Tilemap::kNone) ch.anim_tiles.push_back(k);
        }
    }
    bool any = false;
    for (auto& ch : c.chunks) {
        if (!ch.built) {
            build_chunk(tm, ch);
        } else {
            for (size_t k = 0; k < ch.anim_tiles.size(); k++) {
                if (tm.current_frame(tm.tiles[ch.tiles[ch.anim_tiles[k]]]) != ch.anim_frames[k]) {
                    build_chunk(tm, ch);
                    break;
                }
            }
        }
        if (ch.empty) continue;
        if (!any) {
            c.lo = ch.lo;
            c.hi = ch.hi;
            any = true;
        } else {
            c.lo = {std::min(c.lo.x, ch.lo.x), std::min(c.lo.y, ch.lo.y), std::min(c.lo.z, ch.lo.z)};
            c.hi = {std::max(c.hi.x, ch.hi.x), std::max(c.hi.y, ch.hi.y), std::max(c.hi.z, ch.hi.z)};
        }
    }
    if (!any) c.lo = c.hi = {0, 0, 0};
}

// Whether a local-space box is inside the camera's view (clip space), conservatively.
bool box_visible(const Matrix4& local_to_clip, const Vector3& lo, const Vector3& hi) {
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
    for (int i = 0; i < 8; i++) {
        const float p[4] = {(i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z, 1.0f};
        float o[4];
        for (int r = 0; r < 4; r++)
            o[r] = local_to_clip.at(r, 0) * p[0] + local_to_clip.at(r, 1) * p[1] + local_to_clip.at(r, 2) * p[2] +
                   local_to_clip.at(r, 3) * p[3];
        if (o[3] <= 1e-6f) return true;  // behind a perspective eye: don't guess
        for (int a = 0; a < 2; a++) {
            const float v = o[a] / o[3];
            mn[a] = std::min(mn[a], v);
            mx[a] = std::max(mx[a], v);
        }
    }
    return !(mx[0] < -1.0f || mn[0] > 1.0f || mx[1] < -1.0f || mn[1] > 1.0f);
}

Material* tilemap_material(const TilemapRenderer* r) {
    Material* mat = r->active_material(0);
    if (!mat) mat = default_sprite_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data)
        return nullptr;
    return mat;
}

void submit_run(const TilemapRenderer* r, Material* mat, const Matrix4& world, const Vector3* pos, const Vector2* uv,
                const Color* col, const uint16_t* idx, const TilemapRenderer::Cache::Run& run) {
    if (run.index_count == 0 || run.vertex_count == 0) return;
    static PropertySheet overrides;
    if (r->has_property_block) overrides = r->property_block;
    else overrides.clear();
    if (!overrides.find(prop_main_tex()))
        overrides.set_texture(prop_main_tex(),
                              run.texture ? static_cast<Texture*>(run.texture) : static_cast<Texture*>(white_texture()));
    if (run.alpha) {
        if (!overrides.find(prop_alpha_tex())) overrides.set_texture(prop_alpha_tex(), run.alpha);
        if (!overrides.find(prop_enable_ext_alpha())) overrides.set_float(prop_enable_ext_alpha(), 1.0f);
    } else if (!overrides.find(prop_enable_ext_alpha())) {
        overrides.set_float(prop_enable_ext_alpha(), 0.0f);
    }
    if (run.sprite) {
        for (const Sprite::SecondaryTexture& st : run.sprite->secondary_textures) {
            if (st.name.empty() || !st.texture || st.texture->is_destroyed()) continue;
            const int32_t pid = property_id(st.name);
            if (!overrides.find(pid)) overrides.set_texture(pid, st.texture);
        }
    }
    const float one[4] = {1, 1, 1, 1};
    if (!overrides.find(prop_renderer_color())) overrides.set_vector(prop_renderer_color(), one);
    if (!overrides.find(prop_flip())) overrides.set_vector(prop_flip(), one);

    TransientStream streams[3];
    streams[0].attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    streams[0].data = pos + run.first_vertex;
    streams[0].stride = sizeof(Vector3);
    streams[0].vertex_count = run.vertex_count;
    streams[1].attrib = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 1, 0};
    streams[1].data = uv + run.first_vertex;
    streams[1].stride = sizeof(Vector2);
    streams[1].vertex_count = run.vertex_count;
    streams[2].attrib = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 2, 0};
    streams[2].data = col + run.first_vertex;
    streams[2].stride = sizeof(Color);
    streams[2].vertex_count = run.vertex_count;

    TransientDraw draw;
    draw.material = mat;
    draw.override_props = &overrides;
    draw.world = world;
    draw.streams = streams;
    draw.stream_count = 3;
    draw.indices = idx + run.first_index;
    draw.index_count = run.index_count;
    draw.index32 = false;
    draw.topology = gfx::Topology::Triangles;
    draw.camera_pass_only = true;
    submit_transient_draw(draw);
}

bool renderer_drawable(const TilemapRenderer* r, uint32_t mask) {
    if (!r || r->is_destroyed() || !r->enabled || r->force_rendering_off) return false;
    if (!r->game_object || r->game_object->is_destroyed()) return false;
    if (!((mask >> (r->game_object->layer & 31)) & 1u)) return false;
    return player::active_in_hierarchy(r->game_object);
}

}  // namespace

void collect_tilemap_items(Camera* cam, std::vector<TilemapItem>& out) {
    const auto& renderers = objects_of_class_raw(ClassID::TilemapRenderer);
    if (renderers.empty() || !cam) return;
    for (Object* o : renderers) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (!renderer_drawable(r, cam->culling_mask)) continue;
        Tilemap* tm = r->tilemap();
        if (!tm || tm->tiles.empty()) continue;
        Material* mat = r->active_material(0);
        if (!mat) mat = default_sprite_material();
        const int32_t q = mat ? mat->queue() : 3000;
        Transform* t = r->game_object->transform();
        if (r->mode == 1) {  // Individual
            for (uint32_t i = 0; i < tm->tiles.size(); i++) {
                const Tilemap::Tile& tile = tm->tiles[i];
                if (tile.sprite == Tilemap::kNone && tile.anim == Tilemap::kNone) continue;
                const Vector3 c = tm->cell_center_local(tile.pos);
                TilemapItem it;
                it.renderer = r;
                it.tile = i;
                it.world_pos = t ? t->transform_point(c) : c;
                it.queue = q;
                out.push_back(it);
            }
        } else {
            refresh_cache(r, *tm);
            const Vector3 c{(r->cache->lo.x + r->cache->hi.x) * 0.5f, (r->cache->lo.y + r->cache->hi.y) * 0.5f,
                            (r->cache->lo.z + r->cache->hi.z) * 0.5f};
            TilemapItem it;
            it.renderer = r;
            it.world_pos = t ? t->transform_point(c) : c;
            it.queue = q;
            out.push_back(it);
        }
    }
}

void draw_tilemap(Camera* cam, TilemapRenderer* r, const uint32_t* tiles, size_t tile_count) {
    if (!r || r->is_destroyed()) return;
    Tilemap* tm = r->tilemap();
    if (!tm) return;
    Material* mat = tilemap_material(r);
    if (!mat) return;
    Transform* t = r->game_object ? r->game_object->transform() : nullptr;
    const Matrix4 world = t ? transform_local_to_world(t) : Matrix4::identity();

    if (tiles) {  // Individual mode: build the given tiles now (they are adjacent in the sorted list)
        static std::vector<Vector3> pos;
        static std::vector<Vector2> uv;
        static std::vector<Color> col;
        static std::vector<uint16_t> idx;
        static std::vector<TilemapRenderer::Cache::Run> runs;
        pos.clear();
        uv.clear();
        col.clear();
        idx.clear();
        runs.clear();
        Vector3 lo, hi;
        bool empty = true;
        for (size_t i = 0; i < tile_count; i++) {
            if (tiles[i] >= tm->tiles.size()) continue;
            const Tilemap::Tile& tile = tm->tiles[tiles[i]];
            append_tile(*tm, tile, tm->current_sprite(tile), pos, uv, col, idx, runs, lo, hi, empty);
        }
        for (const auto& run : runs) submit_run(r, mat, world, pos.data(), uv.data(), col.data(), idx.data(), run);
        return;
    }

    refresh_cache(r, *tm);
    const bool cull = cam && !cam->is_destroyed();
    const Matrix4 local_to_clip =
        cull ? camera_projection(cam) * camera_world_to_camera(cam) * world : Matrix4::identity();
    for (const auto& ch : r->cache->chunks) {
        if (ch.empty) continue;
        if (cull && !box_visible(local_to_clip, ch.lo, ch.hi)) continue;
        for (const auto& run : ch.runs)
            submit_run(r, mat, world, ch.pos.data(), ch.uv.data(), ch.col.data(), ch.idx.data(), run);
    }
}

void invalidate_tilemap_geometry() {
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (r->cache) {
            r->cache->version = 0;
            r->cache->chunks.clear();
        }
    }
}

void forget_sprite_in_tilemaps(const Sprite* s) {
    if (!s) return;
    for (Object* o : objects_of_class_raw(ClassID::Tilemap)) {
        auto* tm = static_cast<Tilemap*>(o);
        bool hit = false;
        for (Sprite*& sp : tm->sprites)
            if (sp == s) sp = nullptr, hit = true;
        for (auto& a : tm->anims)
            for (Sprite*& sp : a.sprites)
                if (sp == s) sp = nullptr, hit = true;
        if (hit) tm->touch();
    }
    // Chunk runs keep the sprite (for its secondary textures) and its textures: drop them all.
    invalidate_tilemap_geometry();
}

// --- serialized loaders and component makers ---------------------------------------------------------------------

namespace {

struct Int3 {
    int32_t x = 0, y = 0, z = 0;
};
const ser::Field kInt3Fields[] = {
    {"x", ser::FieldKind::I32, OFF(Int3, x)},
    {"y", ser::FieldKind::I32, OFF(Int3, y)},
    {"z", ser::FieldKind::I32, OFF(Int3, z)},
};
const ser::FieldTable kInt3Table = {"int3_storage", kInt3Fields, 3};

struct GridData {
    u::PPtr game_object;
    bool enabled = true;
    u::Vector3 cell_size{1, 1, 0}, cell_gap;
    int32_t layout = 0, swizzle = 0;
};
const ser::Field kGridFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, OFF(GridData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, OFF(GridData, enabled), nullptr, nullptr, true},
    {"m_CellSize", ser::FieldKind::Struct, OFF(GridData, cell_size), &u::Vector3::kFields, nullptr, true},
    {"m_CellGap", ser::FieldKind::Struct, OFF(GridData, cell_gap), &u::Vector3::kFields, nullptr, true},
    {"m_CellLayout", ser::FieldKind::I32, OFF(GridData, layout), nullptr, nullptr, true},
    {"m_CellSwizzle", ser::FieldKind::I32, OFF(GridData, swizzle), nullptr, nullptr, true},
};
const ser::FieldTable kGridTable = {"Grid", kGridFields, sizeof kGridFields / sizeof kGridFields[0]};

Object* load_grid(ser::ObjectHandle h) {
    GridData d;
    if (!assets::db().load_into(h, kGridTable, &d)) return nullptr;
    auto* g = new Grid();
    g->managed_class = assets::engine_class(int32_t(ClassID::Grid));
    g->enabled = d.enabled;
    g->cell_size = {d.cell_size.x, d.cell_size.y, d.cell_size.z};
    g->cell_gap = {d.cell_gap.x, d.cell_gap.y, d.cell_gap.z};
    g->cell_layout = d.layout;
    g->cell_swizzle = d.swizzle;
    assets::adopt(h, g);
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return g;
}

struct TileRaw {
    Int3 pos;
    uint32_t tile_index = 0, sprite_index = 0, matrix_index = 0, color_index = 0, object_index = 0xffff, flags = 0;
};
const ser::Field kTileRawFields[] = {
    {"first", ser::FieldKind::Struct, OFF(TileRaw, pos), &kInt3Table},
    {"second.m_TileIndex", ser::FieldKind::U32, OFF(TileRaw, tile_index), nullptr, nullptr, true},
    {"second.m_TileSpriteIndex", ser::FieldKind::U32, OFF(TileRaw, sprite_index), nullptr, nullptr, true},
    {"second.m_TileMatrixIndex", ser::FieldKind::U32, OFF(TileRaw, matrix_index), nullptr, nullptr, true},
    {"second.m_TileColorIndex", ser::FieldKind::U32, OFF(TileRaw, color_index), nullptr, nullptr, true},
    {"second.m_TileObjectToInstantiateIndex", ser::FieldKind::U32, OFF(TileRaw, object_index), nullptr, nullptr, true},
    {"second.m_AllTileFlags", ser::FieldKind::U32, OFF(TileRaw, flags), nullptr, nullptr, true},
};
const ser::FieldTable kTileRawTable = {"TileIndex", kTileRawFields, sizeof kTileRawFields / sizeof kTileRawFields[0]};
const ser::ArrayOps kTileRawVec = {&kTileRawTable, ser::vec_resize<std::vector<TileRaw>>,
                                   ser::vec_at<std::vector<TileRaw>>};

const ser::Field kPPtrElem[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrTable = {"PPtr", kPPtrElem, 1};
const ser::ArrayOps kPPtrVec = {&kPPtrTable, ser::vec_resize<std::vector<u::PPtr>>, ser::vec_at<std::vector<u::PPtr>>};

struct AnimRaw {
    Int3 pos;
    std::vector<u::PPtr> sprites;
    float speed = 1, offset = 0;
    uint32_t flags = 0;
};
const ser::Field kAnimRawFields[] = {
    {"first", ser::FieldKind::Struct, OFF(AnimRaw, pos), &kInt3Table},
    {"second.m_AnimatedSprites", ser::FieldKind::Array, OFF(AnimRaw, sprites), nullptr, &kPPtrVec, true},
    {"second.m_AnimationSpeed", ser::FieldKind::F32, OFF(AnimRaw, speed), nullptr, nullptr, true},
    {"second.m_AnimationTimeOffset", ser::FieldKind::F32, OFF(AnimRaw, offset), nullptr, nullptr, true},
    {"second.m_Flags", ser::FieldKind::U32, OFF(AnimRaw, flags), nullptr, nullptr, true},
};
const ser::FieldTable kAnimRawTable = {"TileAnimationData", kAnimRawFields,
                                       sizeof kAnimRawFields / sizeof kAnimRawFields[0]};
const ser::ArrayOps kAnimRawVec = {&kAnimRawTable, ser::vec_resize<std::vector<AnimRaw>>,
                                   ser::vec_at<std::vector<AnimRaw>>};

struct PPtrRef {
    uint32_t ref_count = 0;
    u::PPtr data;
};
const ser::Field kPPtrRefFields[] = {
    {"m_RefCount", ser::FieldKind::U32, OFF(PPtrRef, ref_count), nullptr, nullptr, true},
    {"m_Data", ser::FieldKind::Struct, OFF(PPtrRef, data), &u::PPtr::kFields},
};
const ser::FieldTable kPPtrRefTable = {"TileSpriteRef", kPPtrRefFields, 2};
const ser::ArrayOps kPPtrRefVec = {&kPPtrRefTable, ser::vec_resize<std::vector<PPtrRef>>,
                                   ser::vec_at<std::vector<PPtrRef>>};

struct MatrixRef {
    uint32_t ref_count = 0;
    Matrix4 m = Matrix4::identity();
};
#define MAT_FIELD(r, c) {"m_Data.e" #r #c, ser::FieldKind::F32, uint32_t(OFF(MatrixRef, m) + ((c) * 4 + (r)) * sizeof(float))}
const ser::Field kMatrixRefFields[] = {
    {"m_RefCount", ser::FieldKind::U32, OFF(MatrixRef, ref_count), nullptr, nullptr, true},
    MAT_FIELD(0, 0), MAT_FIELD(0, 1), MAT_FIELD(0, 2), MAT_FIELD(0, 3),
    MAT_FIELD(1, 0), MAT_FIELD(1, 1), MAT_FIELD(1, 2), MAT_FIELD(1, 3),
    MAT_FIELD(2, 0), MAT_FIELD(2, 1), MAT_FIELD(2, 2), MAT_FIELD(2, 3),
    MAT_FIELD(3, 0), MAT_FIELD(3, 1), MAT_FIELD(3, 2), MAT_FIELD(3, 3),
};
#undef MAT_FIELD
const ser::FieldTable kMatrixRefTable = {"TileMatrixRef", kMatrixRefFields,
                                         sizeof kMatrixRefFields / sizeof kMatrixRefFields[0]};
const ser::ArrayOps kMatrixRefVec = {&kMatrixRefTable, ser::vec_resize<std::vector<MatrixRef>>,
                                     ser::vec_at<std::vector<MatrixRef>>};

struct ColorRef {
    uint32_t ref_count = 0;
    u::Color c{1, 1, 1, 1};
};
const ser::Field kColorRefFields[] = {
    {"m_RefCount", ser::FieldKind::U32, OFF(ColorRef, ref_count), nullptr, nullptr, true},
    {"m_Data", ser::FieldKind::Struct, OFF(ColorRef, c), &u::Color::kFields},
};
const ser::FieldTable kColorRefTable = {"TileColorRef", kColorRefFields, 2};
const ser::ArrayOps kColorRefVec = {&kColorRefTable, ser::vec_resize<std::vector<ColorRef>>,
                                    ser::vec_at<std::vector<ColorRef>>};

struct TilemapData {
    u::PPtr game_object;
    bool enabled = true;
    std::vector<TileRaw> tiles;
    std::vector<AnimRaw> anims;
    std::vector<PPtrRef> assets, sprites, objects;
    std::vector<MatrixRef> matrices;
    std::vector<ColorRef> colors;
    float frame_rate = 1;
    u::Color color{1, 1, 1, 1};
    Int3 origin, size;
    u::Vector3 anchor{0.5f, 0.5f, 0};
    int32_t orientation = 0;
    MatrixRef orientation_matrix;
};
#define ORIENT_FIELD(r, c)                                                                                            \
    {"m_TileOrientationMatrix.e" #r #c, ser::FieldKind::F32,                                                          \
     uint32_t(OFF(TilemapData, orientation_matrix) + OFF(MatrixRef, m) + ((c) * 4 + (r)) * sizeof(float)), nullptr,   \
     nullptr, true}
const ser::Field kTilemapFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, OFF(TilemapData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, OFF(TilemapData, enabled), nullptr, nullptr, true},
    {"m_Tiles", ser::FieldKind::Array, OFF(TilemapData, tiles), nullptr, &kTileRawVec, true},
    {"m_AnimatedTiles", ser::FieldKind::Array, OFF(TilemapData, anims), nullptr, &kAnimRawVec, true},
    {"m_TileAssetArray", ser::FieldKind::Array, OFF(TilemapData, assets), nullptr, &kPPtrRefVec, true},
    {"m_TileSpriteArray", ser::FieldKind::Array, OFF(TilemapData, sprites), nullptr, &kPPtrRefVec, true},
    {"m_TileMatrixArray", ser::FieldKind::Array, OFF(TilemapData, matrices), nullptr, &kMatrixRefVec, true},
    {"m_TileColorArray", ser::FieldKind::Array, OFF(TilemapData, colors), nullptr, &kColorRefVec, true},
    {"m_TileObjectToInstantiateArray", ser::FieldKind::Array, OFF(TilemapData, objects), nullptr, &kPPtrRefVec, true},
    {"m_AnimationFrameRate", ser::FieldKind::F32, OFF(TilemapData, frame_rate), nullptr, nullptr, true},
    {"m_Color", ser::FieldKind::Struct, OFF(TilemapData, color), &u::Color::kFields, nullptr, true},
    {"m_Origin", ser::FieldKind::Struct, OFF(TilemapData, origin), &kInt3Table, nullptr, true},
    {"m_Size", ser::FieldKind::Struct, OFF(TilemapData, size), &kInt3Table, nullptr, true},
    {"m_TileAnchor", ser::FieldKind::Struct, OFF(TilemapData, anchor), &u::Vector3::kFields, nullptr, true},
    {"m_TileOrientation", ser::FieldKind::I32, OFF(TilemapData, orientation), nullptr, nullptr, true},
    ORIENT_FIELD(0, 0), ORIENT_FIELD(0, 1), ORIENT_FIELD(0, 2), ORIENT_FIELD(0, 3),
    ORIENT_FIELD(1, 0), ORIENT_FIELD(1, 1), ORIENT_FIELD(1, 2), ORIENT_FIELD(1, 3),
    ORIENT_FIELD(2, 0), ORIENT_FIELD(2, 1), ORIENT_FIELD(2, 2), ORIENT_FIELD(2, 3),
    ORIENT_FIELD(3, 0), ORIENT_FIELD(3, 1), ORIENT_FIELD(3, 2), ORIENT_FIELD(3, 3),
};
#undef ORIENT_FIELD
const ser::FieldTable kTilemapTable = {"Tilemap", kTilemapFields, sizeof kTilemapFields / sizeof kTilemapFields[0]};

Object* load_tilemap(ser::ObjectHandle h) {
    TilemapData d;
    if (!assets::db().load_into(h, kTilemapTable, &d)) return nullptr;
    auto* tm = new Tilemap();
    tm->managed_class = assets::engine_class(int32_t(ClassID::Tilemap));
    assets::adopt(h, tm);
    tm->enabled = d.enabled;
    tm->animation_frame_rate = d.frame_rate;
    tm->color = {d.color.r, d.color.g, d.color.b, d.color.a};
    tm->origin = {d.origin.x, d.origin.y, d.origin.z};
    tm->size = {d.size.x, d.size.y, d.size.z};
    tm->tile_anchor = {d.anchor.x, d.anchor.y, d.anchor.z};
    tm->orientation = d.orientation;
    tm->orientation_matrix = d.orientation_matrix.m;

    // Shared tables: entries with no references are holes Unity leaves after edits; they load as null.
    auto load_ref = [&](const PPtrRef& r) -> Object* {
        return (r.ref_count == 0 || r.data.null()) ? nullptr : assets::load(h.file, r.data);
    };
    tm->sprites.reserve(d.sprites.size());
    for (const PPtrRef& r : d.sprites) tm->sprites.push_back(dynamic_cast<Sprite*>(load_ref(r)));
    for (const PPtrRef& r : d.assets) tm->assets.push_back(load_ref(r));
    for (const PPtrRef& r : d.objects) tm->objects_to_instantiate.push_back(load_ref(r));
    for (const MatrixRef& r : d.matrices) tm->matrices.push_back(r.m);
    for (const ColorRef& r : d.colors) tm->colors.push_back({r.c.r, r.c.g, r.c.b, r.c.a});
    if (tm->matrices.empty()) tm->matrices.push_back(Matrix4::identity());
    if (tm->colors.empty()) tm->colors.push_back({1, 1, 1, 1});

    auto idx_or_none = [](uint32_t i, size_t n) { return (i == 0xffffu || i == 0xffffffffu || i >= n) ? Tilemap::kNone : i; };
    tm->tiles.reserve(d.tiles.size());
    for (const TileRaw& r : d.tiles) {
        Tilemap::Tile t;
        t.pos = {r.pos.x, r.pos.y, r.pos.z};
        t.sprite = idx_or_none(r.sprite_index, tm->sprites.size());
        t.matrix = r.matrix_index < tm->matrices.size() ? r.matrix_index : 0;
        t.color = r.color_index < tm->colors.size() ? r.color_index : 0;
        t.asset = idx_or_none(r.tile_index, tm->assets.size());
        t.object_to_instantiate = idx_or_none(r.object_index, tm->objects_to_instantiate.size());
        t.flags = r.flags;
        tm->index[Tilemap::key(t.pos)] = uint32_t(tm->tiles.size());
        tm->tiles.push_back(t);
    }
    // Animated cells: identical animations share one entry (a tilemap of one AnimatedTile has one).
    std::unordered_map<std::string, uint32_t> seen;
    for (const AnimRaw& a : d.anims) {
        Tilemap::Tile* t = tm->find({a.pos.x, a.pos.y, a.pos.z});
        if (!t || a.sprites.empty()) continue;
        std::string k(reinterpret_cast<const char*>(a.sprites.data()), a.sprites.size() * sizeof(u::PPtr));
        k.append(reinterpret_cast<const char*>(&a.speed), sizeof a.speed);
        k.append(reinterpret_cast<const char*>(&a.offset), sizeof a.offset);
        k.append(reinterpret_cast<const char*>(&a.flags), sizeof a.flags);
        auto [it, inserted] = seen.emplace(k, uint32_t(tm->anims.size()));
        if (inserted) {
            Tilemap::Anim an;
            an.speed = a.speed;
            an.time_offset = a.offset;
            an.flags = a.flags;
            for (const u::PPtr& p : a.sprites) an.sprites.push_back(dynamic_cast<Sprite*>(assets::load(h.file, p)));
            tm->anims.push_back(std::move(an));
        }
        t->anim = it->second;
    }
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return tm;
}

struct TilemapRendererData {
    u::PPtr game_object;
    bool enabled = true;
    int32_t cast_shadows = 0;
    bool receive_shadows = false;
    uint32_t rendering_layer_mask = 1;
    int32_t renderer_priority = 0;
    std::vector<u::PPtr> materials;
    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    int32_t mask_interaction = 0;
    Int3 chunk_size{32, 32, 32};
    u::Vector3 chunk_culling_bounds;
    int32_t max_chunk_count = 16, max_frame_age = 16, sort_order = 0, mode = 0, detect = 0;
};
const ser::Field kTilemapRendererFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, OFF(TilemapRendererData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, OFF(TilemapRendererData, enabled), nullptr, nullptr, true},
    {"m_CastShadows", ser::FieldKind::I32, OFF(TilemapRendererData, cast_shadows), nullptr, nullptr, true},
    {"m_ReceiveShadows", ser::FieldKind::Bool, OFF(TilemapRendererData, receive_shadows), nullptr, nullptr, true},
    {"m_RenderingLayerMask", ser::FieldKind::U32, OFF(TilemapRendererData, rendering_layer_mask), nullptr, nullptr, true},
    {"m_RendererPriority", ser::FieldKind::I32, OFF(TilemapRendererData, renderer_priority), nullptr, nullptr, true},
    {"m_Materials", ser::FieldKind::Array, OFF(TilemapRendererData, materials), nullptr, &kPPtrVec, true},
    {"m_SortingLayerID", ser::FieldKind::I32, OFF(TilemapRendererData, sorting_layer_id), nullptr, nullptr, true},
    {"m_SortingOrder", ser::FieldKind::I32, OFF(TilemapRendererData, sorting_order), nullptr, nullptr, true},
    {"m_MaskInteraction", ser::FieldKind::I32, OFF(TilemapRendererData, mask_interaction), nullptr, nullptr, true},
    {"m_ChunkSize", ser::FieldKind::Struct, OFF(TilemapRendererData, chunk_size), &kInt3Table, nullptr, true},
    {"m_ChunkCullingBounds", ser::FieldKind::Struct, OFF(TilemapRendererData, chunk_culling_bounds),
     &u::Vector3::kFields, nullptr, true},
    {"m_MaxChunkCount", ser::FieldKind::I32, OFF(TilemapRendererData, max_chunk_count), nullptr, nullptr, true},
    {"m_MaxFrameAge", ser::FieldKind::I32, OFF(TilemapRendererData, max_frame_age), nullptr, nullptr, true},
    {"m_SortOrder", ser::FieldKind::I32, OFF(TilemapRendererData, sort_order), nullptr, nullptr, true},
    {"m_Mode", ser::FieldKind::I32, OFF(TilemapRendererData, mode), nullptr, nullptr, true},
    {"m_DetectChunkCullingBounds", ser::FieldKind::I32, OFF(TilemapRendererData, detect), nullptr, nullptr, true},
};
const ser::FieldTable kTilemapRendererTable = {"TilemapRenderer", kTilemapRendererFields,
                                               sizeof kTilemapRendererFields / sizeof kTilemapRendererFields[0]};

Object* load_tilemap_renderer(ser::ObjectHandle h) {
    TilemapRendererData d;
    if (!assets::db().load_into(h, kTilemapRendererTable, &d)) return nullptr;
    auto* r = new TilemapRenderer();
    r->managed_class = assets::engine_class(int32_t(ClassID::TilemapRenderer));
    assets::adopt(h, r);
    r->enabled = d.enabled;
    r->shadow_casting_mode = d.cast_shadows;
    r->receive_shadows = d.receive_shadows;
    r->rendering_layer_mask = d.rendering_layer_mask;
    r->renderer_priority = d.renderer_priority;
    r->sorting_layer_id = d.sorting_layer_id;
    r->sorting_order = d.sorting_order;
    r->mask_interaction = d.mask_interaction;
    for (const u::PPtr& p : d.materials) r->shared_materials.push_back(dynamic_cast<Material*>(assets::load(h.file, p)));
    r->chunk_size = {d.chunk_size.x, d.chunk_size.y, d.chunk_size.z};
    r->chunk_culling_bounds = {d.chunk_culling_bounds.x, d.chunk_culling_bounds.y, d.chunk_culling_bounds.z};
    r->max_chunk_count = d.max_chunk_count;
    r->max_frame_age = d.max_frame_age;
    r->sort_order = d.sort_order;
    r->mode = d.mode;
    r->detect_chunk_culling_bounds = d.detect;
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
    return r;
}

Component* make_grid() {
    auto* g = new Grid();
    g->managed_class = assets::engine_class(int32_t(ClassID::Grid));
    return g;
}

Component* clone_grid(const Component* src_c) {
    auto* src = static_cast<const Grid*>(src_c);
    auto* g = static_cast<Grid*>(make_grid());
    g->enabled = src->enabled;
    g->cell_size = src->cell_size;
    g->cell_gap = src->cell_gap;
    g->cell_layout = src->cell_layout;
    g->cell_swizzle = src->cell_swizzle;
    return g;
}

Component* make_tilemap() {
    auto* tm = new Tilemap();
    tm->managed_class = assets::engine_class(int32_t(ClassID::Tilemap));
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    return tm;
}

Component* clone_tilemap(const Component* src_c) {
    auto* src = static_cast<const Tilemap*>(src_c);
    auto* tm = new Tilemap();
    tm->managed_class = assets::engine_class(int32_t(ClassID::Tilemap));
    tm->enabled = src->enabled;
    tm->tiles = src->tiles;
    tm->index = src->index;
    tm->sprites = src->sprites;
    tm->matrices = src->matrices;
    tm->colors = src->colors;
    tm->assets = src->assets;
    tm->objects_to_instantiate = src->objects_to_instantiate;
    tm->anims = src->anims;
    tm->animation_frame_rate = src->animation_frame_rate;
    tm->color = src->color;
    tm->origin = src->origin;
    tm->size = src->size;
    tm->tile_anchor = src->tile_anchor;
    tm->orientation = src->orientation;
    tm->orientation_matrix = src->orientation_matrix;
    return tm;
}

Component* make_tilemap_renderer() {
    auto* r = new TilemapRenderer();
    r->managed_class = assets::engine_class(int32_t(ClassID::TilemapRenderer));
    if (Material* def = default_sprite_material()) r->shared_materials.push_back(def);
    return r;
}

Component* clone_tilemap_renderer(const Component* src_c) {
    auto* src = static_cast<const TilemapRenderer*>(src_c);
    auto* r = new TilemapRenderer();
    r->managed_class = assets::engine_class(int32_t(ClassID::TilemapRenderer));
    copy_renderer_fields(src, r);
    r->chunk_size = src->chunk_size;
    r->chunk_culling_bounds = src->chunk_culling_bounds;
    r->max_chunk_count = src->max_chunk_count;
    r->max_frame_age = src->max_frame_age;
    r->sort_order = src->sort_order;
    r->mode = src->mode;
    r->detect_chunk_culling_bounds = src->detect_chunk_culling_bounds;
    return r;
}

const bool g_registered = []() {
    assets::register_factory(ClassID::Grid, load_grid);
    assets::register_factory(ClassID::Tilemap, load_tilemap);
    assets::register_factory(ClassID::TilemapRenderer, load_tilemap_renderer);
    player::register_component_maker("UnityEngine.Grid", make_grid, clone_grid);
    player::register_component_maker("UnityEngine.Tilemaps.Tilemap", make_tilemap, clone_tilemap);
    player::register_component_maker("UnityEngine.Tilemaps.TilemapRenderer", make_tilemap_renderer,
                                     clone_tilemap_renderer);
    return true;
}();

}  // namespace

}  // namespace radical::render
