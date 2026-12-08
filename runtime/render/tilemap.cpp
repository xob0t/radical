// Grid, Tilemap and TilemapRenderer (tilemap.h): serialized loaders, cell geometry, and chunked drawing.
#include "render/tilemap.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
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

bool GridGeometry::operator==(const GridGeometry& o) const {
    return cell_size.x == o.cell_size.x && cell_size.y == o.cell_size.y && cell_size.z == o.cell_size.z &&
           cell_gap.x == o.cell_gap.x && cell_gap.y == o.cell_gap.y && cell_gap.z == o.cell_gap.z && layout == o.layout &&
           swizzle == o.swizzle;
}

// The layouts work in the unswizzled frame and the result is swizzled, as Unity does: a Flat Top hexagon grid is the
// Point Top layout with the YXZ swizzle (cell (3, 4) lands 4 rows across and 3 up, and its cell size is given
// transposed). Point Top hexagons: odd rows (by the row's parity, negative rows included) shift half a cell right
// and rows are 3/4 of a cell apart; a hexagon cell's position is its center.
Vector3 GridGeometry::cell_to_local_interpolated(const Vector3& c) const {
    const Vector3 s{cell_size.x + cell_gap.x, cell_size.y + cell_gap.y, cell_size.z + cell_gap.z};
    Vector3 l{0, 0, 0};
    switch (CellLayout(layout)) {
        case CellLayout::Hexagon: {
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
    if (layout != int32_t(CellLayout::Hexagon))
        return {int32_t(std::floor(c.x)), int32_t(std::floor(c.y)), int32_t(std::floor(c.z))};
    // Hexagons: the cell whose center is nearest, measured in the unswizzled layout frame. The rows above and below
    // and the neighbors in each row cover every point the rounded guess can miss along the zigzag edges.
    const Vector3 l = grid_inverse_swizzle(swizzle, local);
    GridGeometry flat = *this;
    flat.swizzle = 0;
    const int32_t gx = int32_t(std::floor(c.x + 0.5f)), gy = int32_t(std::floor(c.y + 0.5f));
    const int32_t gz = int32_t(std::floor(c.z + 0.5f));
    Vector3Int best{gx, gy, gz};
    float best_d = 1e30f;
    for (int32_t dy = -1; dy <= 1; dy++) {
        for (int32_t dx = -1; dx <= 1; dx++) {
            const Vector3Int cand{gx + dx, gy + dy, gz};
            const Vector3 p = flat.cell_to_local_interpolated({float(cand.x), float(cand.y), float(cand.z)});
            const float d = (p.x - l.x) * (p.x - l.x) + (p.y - l.y) * (p.y - l.y);
            if (d < best_d) {
                best_d = d;
                best = cand;
            }
        }
    }
    return best;
}

// --- Tilemap ------------------------------------------------------------------------------------------------------

uint64_t Tilemap::key(const Vector3Int& p) {
    // 24 bits per axis covers every cell a tilemap can address in practice; z keeps 16.
    return (uint64_t(uint32_t(p.x) & 0xffffffu)) | (uint64_t(uint32_t(p.y) & 0xffffffu) << 24) |
           (uint64_t(uint32_t(p.z) & 0xffffu) << 48);
}

const Tilemap::Tile* Tilemap::find(const Vector3Int& p) const {
    const uint32_t idx = index.find(key(p));
    return idx == kNone ? nullptr : &tiles[idx];
}

Tilemap::Tile* Tilemap::find(const Vector3Int& p) {
    const uint32_t idx = index.find(key(p));
    return idx == kNone ? nullptr : &tiles[idx];
}

void Tilemap::touch_cell(const Vector3Int& p) {
    version++;
    if (all_dirty) return;
    // A burst of edits bigger than a rebuild is worth: rebuild everything instead.
    if (dirty.size() >= 4096) {
        all_dirty = true;
        dirty.clear();
        return;
    }
    dirty.push_back(p);
}

void Tilemap::touch_all() {
    version++;
    all_dirty = true;
    dirty.clear();
}

Tilemap::Tile& Tilemap::cell(const Vector3Int& p) {
    const uint64_t k = key(p);
    const uint32_t idx = index.find(k);
    if (idx != kNone) return tiles[idx];
    Tile t;
    t.pos = p;
    t.sprite = kNone;
    t.matrix = add_matrix(Matrix4::identity());
    t.color = add_color({1, 1, 1, 1});
    index.insert_or_assign(k, uint32_t(tiles.size()));
    tiles.push_back(t);
    touch_cell(p);
    return tiles.back();
}

void Tilemap::remove(const Vector3Int& p) {
    const uint64_t k = key(p);
    const uint32_t i = index.find(k);
    if (i == kNone) return;
    index.erase(k);
    if (i + 1 != tiles.size()) {
        tiles[i] = tiles.back();
        index.insert_or_assign(key(tiles[i].pos), i);
    }
    tiles.pop_back();
    touch_cell(p);
}

void Tilemap::set_cell(const Vector3Int& p, Object* asset, const CellData& d) {
    Tile& t = cell(p);
    t.asset = add_asset(asset);
    t.sprite = add_sprite(d.sprite);
    t.color = add_color(d.color);
    t.matrix = add_matrix(d.matrix);
    t.flags = d.flags;
    t.anim_time_shift = 0;
    t.anim = kNone;
    if (d.animated && !d.anim.sprites.empty()) {
        for (size_t i = 0; i < anims.size() && t.anim == kNone; i++) {
            const Anim& a = anims[i];
            if (a.sprites == d.anim.sprites && a.speed == d.anim.speed && a.time_offset == d.anim.time_offset &&
                a.flags == d.anim.flags)
                t.anim = uint32_t(i);
        }
        if (t.anim == kNone) {
            anims.push_back(d.anim);
            t.anim = uint32_t(anims.size() - 1);
        }
    }
    touch_cell(p);
}

void Tilemap::clear() {
    tiles.clear();
    index.clear();
    touch_all();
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

uint32_t Tilemap::add_asset(Object* asset) {
    if (!asset) return kNone;
    for (size_t i = 0; i < assets.size(); i++)
        if (assets[i] == asset->instance_id) return uint32_t(i);
    assets.push_back(asset->instance_id);
    return uint32_t(assets.size() - 1);
}

Object* Tilemap::asset_of(const Tile& t) const {
    if (t.asset >= assets.size() || assets[t.asset] == 0) return nullptr;
    Object* o = find_object(assets[t.asset]);
    return o && !o->is_destroyed() ? o : nullptr;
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

namespace {

Vector3 add(const Vector3& a, const Vector3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

Vector3 cell_center(const GridGeometry& g, const Vector3& anchor_local, const Vector3Int& p) {
    return add(g.cell_to_local_interpolated({float(p.x), float(p.y), float(p.z)}), anchor_local);
}

}  // namespace

Vector3 Tilemap::cell_center_local(const Vector3Int& p) const {
    const GridGeometry g = geometry();
    return cell_center(g, g.cell_to_local_interpolated(tile_anchor), p);
}

double Tilemap::animation_time(const Tile& t) const {
    if (t.anim >= anims.size()) return 0;
    const Anim& a = anims[t.anim];
    const player::State& st = player::state;
    // A paused animation holds the time it was set to (from its start time and SetAnimationTime).
    const double now = (a.flags & 2u) ? 0.0 : ((a.flags & 8u) ? st.unscaled_time : st.time);
    return now + double(a.time_offset) + double(t.anim_time_shift);
}

void Tilemap::set_animation_time(Tile& t, double seconds) {
    if (t.anim >= anims.size()) return;
    t.anim_time_shift = 0;
    t.anim_time_shift = float(seconds - animation_time(t));
    touch_cell(t.pos);
}

void Tilemap::set_animation_frame(Tile& t, int32_t frame) {
    if (t.anim >= anims.size()) return;
    const Anim& a = anims[t.anim];
    const double fps = double(a.speed) * double(animation_frame_rate);
    if (fps <= 0.0) return;
    // A hair into the frame, so the floor in current_frame lands on it.
    set_animation_time(t, (double(std::max(0, frame)) + 1e-3) / fps);
}

int32_t Tilemap::current_frame(const Tile& t) const {
    if (t.anim >= anims.size()) return -1;
    const Anim& a = anims[t.anim];
    const int32_t n = int32_t(a.sprites.size());
    if (n <= 0) return -1;
    const double fps = double(a.speed) * double(animation_frame_rate);
    if (fps <= 0.0) return 0;
    const int64_t f = int64_t(std::floor(animation_time(t) * fps));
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
    const GridGeometry g = geometry();
    const Vector3 anchor = g.cell_to_local_interpolated(tile_anchor);
    for (const Tile& t : tiles) {
        Sprite* sp = current_sprite(t);
        if (!sp || sp->is_destroyed()) continue;
        const Vector3 c = cell_center(g, anchor, t.pos);
        const Matrix4 m = orientation_matrix * (t.matrix < matrices.size() ? matrices[t.matrix] : Matrix4::identity());
        for (int i = 0; i < 4; i++) {
            const Vector3 corner{sp->bounds_center.x + ((i & 1) ? 1 : -1) * sp->bounds_extents.x,
                                 sp->bounds_center.y + ((i & 2) ? 1 : -1) * sp->bounds_extents.y, 0};
            const Vector3 p = add(m.point(corner), c);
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

void Tilemap::resize_bounds() {
    std::vector<Vector3Int> outside;
    for (const Tile& t : tiles)
        if (t.pos.x < origin.x || t.pos.y < origin.y || t.pos.z < origin.z || t.pos.x >= origin.x + size.x ||
            t.pos.y >= origin.y + size.y || t.pos.z >= origin.z + size.z)
            outside.push_back(t.pos);
    for (const Vector3Int& p : outside) remove(p);
}

// --- TilemapRenderer cache ----------------------------------------------------------------------------------------

struct TileVertex {
    float x, y, z, u, v;
};
struct TileVertexCol {
    float x, y, z, u, v;
    float r, g, b, a;
};

struct TilemapRenderer::Cache {
    struct Run {
        Texture2D* texture = nullptr;
        Texture2D* alpha = nullptr;
        const Sprite* sprite = nullptr;  // for its secondary textures
        uint32_t first_vertex = 0, vertex_count = 0;
        uint32_t first_index = 0, index_count = 0;
    };
    struct AnimSlot {
        Vector3Int pos;
        uint32_t tile_idx = 0;
        int32_t frame = -1;
        uint32_t first_vert = 0;
        bool patchable = false;  // true only when built from a standard quad without secondary textures
        Texture2D* tex = nullptr;
        Texture2D* alpha = nullptr;
    };
    struct Chunk {
        Vector3Int key;
        std::vector<Vector3Int> cells;   // in draw order once `sorted`
        bool sorted = true;
        bool dirty = true;               // the geometry is missing or stale
        std::vector<AnimSlot> anim_slots;  // animated cells and their vertex spans (set by a build)
        std::vector<uint8_t> vb_bytes;     // packed TileVertex (all_white) or TileVertexCol
        std::vector<uint16_t> idx;
        std::vector<Run> runs;
        std::unique_ptr<gfx::Buffer> vb;
        std::unique_ptr<gfx::Buffer> ib;
        uint32_t vert_count = 0;
        bool all_white = true;
        bool has_anim = false;
        bool bucketed = false;             // true when texture bucketing reordered cells off strict cell order
        float rel_min_x = 0.0f, rel_max_x = 0.0f;  // cell-relative XY bounds that proved non-overlap for `bucketed`
        float rel_min_y = 0.0f, rel_max_y = 0.0f;
        bool gpu_dirty = true;
        bool ib_dirty = true;
        bool built = false;
        bool empty = true;
        Vector3 lo{0, 0, 0}, hi{0, 0, 0};  // the built geometry's bounds (local)
        int last_used = -1;                // the frame it was last in view
    };
    const Tilemap* tilemap = nullptr;
    uint64_t version = 0;
    // What the geometry was built with: any change rebuilds everything.
    GridGeometry geometry;
    Vector3 anchor{0, 0, 0};
    Matrix4 orientation = Matrix4::identity();
    bool orientation_identity = true;
    Color color{1, 1, 1, 1};
    Vector3Int chunk_size;
    int32_t sort_order = -1;
    float margin = 0;  // the farthest a sprite reaches from its cell center, for bounds before building
    size_t margin_tables = 0;  // the sprite, animation and matrix table sizes `margin` was computed from
    std::unordered_map<uint64_t, uint32_t> by_key;  // chunk key -> chunks index
    std::vector<Chunk> chunks;
    std::vector<uint32_t> order;  // chunks in draw order
    bool order_dirty = false;
    int evicted_frame = -1000;
    size_t built_count = 0;
    uint64_t builds = 0;  // chunk geometry builds, all time (tests and stats)
    std::vector<uint32_t> visible;  // the last prepare_view's chunks in view, in draw order
    int last_view_frame = -1;
    Matrix4 last_view_l2c = Matrix4::identity();
    bool last_view_valid = false;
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

using Cache = TilemapRenderer::Cache;

// Orders cells as the renderer's SortOrder draws them: the named corner first (z, then rows, then columns).
bool cell_before(int32_t sort_order, const Vector3Int& a, const Vector3Int& b) {
    if (a.z != b.z) return a.z < b.z;
    const bool top = sort_order == 2 || sort_order == 3;
    const bool right = sort_order == 1 || sort_order == 3;
    if (a.y != b.y) return top ? a.y > b.y : a.y < b.y;
    if (a.x != b.x) return right ? a.x > b.x : a.x < b.x;
    return false;
}

bool draws(const Tilemap::Tile& t) { return t.sprite != Tilemap::kNone || t.anim != Tilemap::kNone; }

Vector3Int chunk_key(const Vector3Int& p, const Vector3Int& cs) {
    return {floor_div(p.x, cs.x), floor_div(p.y, cs.y), floor_div(p.z, cs.z)};
}

float sprite_reach(const Sprite* sp) {
    if (!sp || sp->is_destroyed()) return 0;
    return std::sqrt((std::fabs(sp->bounds_center.x) + sp->bounds_extents.x) *
                         (std::fabs(sp->bounds_center.x) + sp->bounds_extents.x) +
                     (std::fabs(sp->bounds_center.y) + sp->bounds_extents.y) *
                         (std::fabs(sp->bounds_center.y) + sp->bounds_extents.y));
}

// The farthest any sprite of the tilemap can reach from its cell center, through the largest scale of the tile
// matrices and the orientation: bounds of chunks not built yet are their cell centers grown by this.
float tilemap_margin(const Tilemap& tm) {
    float reach = 0;
    for (const Sprite* sp : tm.sprites) reach = std::max(reach, sprite_reach(sp));
    for (const Tilemap::Anim& a : tm.anims)
        for (const Sprite* sp : a.sprites) reach = std::max(reach, sprite_reach(sp));
    auto max_scale = [](const Matrix4& m) {
        float s = 0;
        for (int c = 0; c < 3; c++)
            s = std::max(s, std::sqrt(m.at(0, c) * m.at(0, c) + m.at(1, c) * m.at(1, c) + m.at(2, c) * m.at(2, c)));
        return s;
    };
    float scale = 1, shift = 0;  // the largest scale and translation of the tile matrices
    for (const Matrix4& m : tm.matrices) {
        scale = std::max(scale, max_scale(m));
        shift = std::max(shift, std::sqrt(m.at(0, 3) * m.at(0, 3) + m.at(1, 3) * m.at(1, 3) + m.at(2, 3) * m.at(2, 3)));
    }
    return (reach * scale + shift) * std::max(1.0f, max_scale(tm.orientation_matrix)) + 1e-3f;
}

// Appends a tile's sprite geometry (in the tilemap's local space) and extends the last run or starts one.
void append_tile(const Tilemap& tm, const Vector3& center, const Tilemap::Tile& t, Sprite* sp,
                 std::vector<Vector3>& pos, std::vector<Vector2>& uv, std::vector<Color>& col,
                 std::vector<uint16_t>& idx, std::vector<Cache::Run>& runs, Vector3& lo, Vector3& hi, bool& empty) {
    if (!sp || sp->is_destroyed() || sp->positions.empty() || sp->indices.empty()) return;
    const size_t vn = sp->positions.size();
    Texture2D* tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
    Texture2D* alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
    // A run's indices are 16-bit, relative to its first vertex.
    if (runs.empty() || runs.back().texture != tex || runs.back().alpha != alpha ||
        (!sp->secondary_textures.empty() && runs.back().sprite != sp) || runs.back().vertex_count + vn > 0xffffu) {
        Cache::Run r;
        r.texture = tex;
        r.alpha = alpha;
        r.sprite = sp;
        r.first_vertex = uint32_t(pos.size());
        r.first_index = uint32_t(idx.size());
        runs.push_back(r);
    }
    Cache::Run& run = runs.back();
    const uint32_t base = run.vertex_count;
    const Matrix4 m =
        tm.orientation_matrix * (t.matrix < tm.matrices.size() ? tm.matrices[t.matrix] : Matrix4::identity());
    const Color color = mul(t.color < tm.colors.size() ? tm.colors[t.color] : Color{1, 1, 1, 1}, tm.color);
    for (size_t i = 0; i < vn; i++) {
        const Vector3 p = add(m.point(sp->positions[i]), center);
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

void free_geometry(Cache& c, Cache::Chunk& ch) {
    if (ch.built) c.built_count--;
    ch.built = false;
    ch.dirty = true;
    ch.gpu_dirty = true;
    ch.ib_dirty = true;
    ch.has_anim = false;
    ch.bucketed = false;
    ch.rel_min_x = ch.rel_max_x = ch.rel_min_y = ch.rel_max_y = 0.0f;
    ch.vert_count = 0;
    ch.vb.reset();
    ch.ib.reset();
    std::vector<Cache::AnimSlot>().swap(ch.anim_slots);
    std::vector<uint8_t>().swap(ch.vb_bytes);
    std::vector<uint16_t>().swap(ch.idx);
    std::vector<Cache::Run>().swap(ch.runs);
}

inline bool is_identity_matrix(const Matrix4& m) {
    return m.m[0] == 1.0f && m.m[1] == 0.0f && m.m[2] == 0.0f && m.m[3] == 0.0f &&
           m.m[4] == 0.0f && m.m[5] == 1.0f && m.m[6] == 0.0f && m.m[7] == 0.0f &&
           m.m[8] == 0.0f && m.m[9] == 0.0f && m.m[10] == 1.0f && m.m[11] == 0.0f &&
           m.m[12] == 0.0f && m.m[13] == 0.0f && m.m[14] == 0.0f && m.m[15] == 1.0f;
}

inline bool is_standard_quad(const Sprite* sp) {
    return sp->positions.size() == 4 && sp->indices.size() == 6 &&
           sp->indices[0] == 0 && sp->indices[1] == 1 && sp->indices[2] == 2 &&
           sp->indices[3] == 0 && sp->indices[4] == 2 && sp->indices[5] == 3;
}

inline void tile_rel_xy_bounds(const Sprite* sp, bool identity_mat, const Matrix4& mat,
                               float& lx, float& hx, float& ly, float& hy) {
    if (identity_mat) {
        lx = sp->bounds_center.x - sp->bounds_extents.x;
        hx = sp->bounds_center.x + sp->bounds_extents.x;
        ly = sp->bounds_center.y - sp->bounds_extents.y;
        hy = sp->bounds_center.y + sp->bounds_extents.y;
    } else {
        const Vector3 p0 = mat.point(sp->positions[0]);
        lx = hx = p0.x;
        ly = hy = p0.y;
        for (size_t i = 1; i < sp->positions.size(); i++) {
            const Vector3 tp = mat.point(sp->positions[i]);
            lx = std::min(lx, tp.x);
            hx = std::max(hx, tp.x);
            ly = std::min(ly, tp.y);
            hy = std::max(hy, tp.y);
        }
    }
}

inline const Tilemap::Tile* resolve_anim_tile(const Tilemap& tm, Cache::AnimSlot& s) {
    if (s.tile_idx < tm.tiles.size()) {
        const Tilemap::Tile& t = tm.tiles[s.tile_idx];
        if (t.pos.x == s.pos.x && t.pos.y == s.pos.y && t.pos.z == s.pos.z) return &t;
    }
    const uint32_t idx = tm.index.find(Tilemap::key(s.pos));
    if (idx == Tilemap::kNone) return nullptr;
    s.tile_idx = idx;
    return &tm.tiles[s.tile_idx];
}

void build_chunk(Cache& c, const Tilemap& tm, Cache::Chunk& ch) {
    ch.vb_bytes.clear();
    ch.idx.clear();
    ch.runs.clear();
    ch.anim_slots.clear();
    ch.vert_count = 0;
    ch.empty = true;
    ch.all_white = true;
    ch.bucketed = false;
    ch.rel_min_x = ch.rel_max_x = ch.rel_min_y = ch.rel_max_y = 0.0f;

    struct Resolved {
        uint32_t tile_idx;
        const Tilemap::Tile* tile;
        Sprite* sprite;
        Texture2D* tex;
        Texture2D* alpha;
        const Sprite* sec_key;
        int32_t anim_frame;
        Color color;
        bool identity_mat;
        Matrix4 mat;
    };
    static std::vector<Resolved> resolved;
    resolved.clear();
    resolved.reserve(ch.cells.size());

    bool same_z = true;
    int32_t first_z = 0;
    bool have_rel = false;
    float rel_min_x = 0, rel_max_x = 0, rel_min_y = 0, rel_max_y = 0;
    size_t total_verts = 0, total_indices = 0;
    bool all_white = true;

    for (uint32_t k = 0; k < ch.cells.size(); k++) {
        const uint32_t tile_idx = tm.index.find(Tilemap::key(ch.cells[k]));
        if (tile_idx == Tilemap::kNone) continue;
        const Tilemap::Tile& t = tm.tiles[tile_idx];
        const int32_t af = (t.anim != Tilemap::kNone) ? tm.current_frame(t) : -1;
        Sprite* sp = (af >= 0) ? tm.anims[t.anim].sprites[size_t(af)]
                               : (t.sprite < tm.sprites.size() ? tm.sprites[t.sprite] : nullptr);
        if (!sp || sp->is_destroyed() || sp->positions.empty() || sp->indices.empty()) {
            if (t.anim != Tilemap::kNone) {
                Cache::AnimSlot slot;
                slot.pos = t.pos;
                slot.tile_idx = tile_idx;
                slot.frame = af;
                slot.patchable = false;
                ch.anim_slots.push_back(slot);
            }
            continue;
        }

        if (resolved.empty()) first_z = t.pos.z;
        else if (t.pos.z != first_z) same_z = false;

        Resolved r;
        r.tile_idx = tile_idx;
        r.tile = &t;
        r.sprite = sp;
        r.tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
        r.alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
        r.sec_key = sp->secondary_textures.empty() ? nullptr : sp;
        r.anim_frame = af;
        r.color = mul(t.color < tm.colors.size() ? tm.colors[t.color] : Color{1, 1, 1, 1}, tm.color);
        if (r.color.r != 1.0f || r.color.g != 1.0f || r.color.b != 1.0f || r.color.a != 1.0f) all_white = false;

        const bool tm_id = (t.matrix >= tm.matrices.size()) || is_identity_matrix(tm.matrices[t.matrix]);
        r.identity_mat = c.orientation_identity && tm_id;
        if (!r.identity_mat) {
            if (c.orientation_identity) r.mat = tm.matrices[t.matrix];
            else if (tm_id) r.mat = c.orientation;
            else r.mat = c.orientation * tm.matrices[t.matrix];
        }

        // Track local relative XY reach around cell center to prove non-overlap for texture bucketing.
        float lx, hx, ly, hy;
        tile_rel_xy_bounds(sp, r.identity_mat, r.mat, lx, hx, ly, hy);
        if (!have_rel) {
            rel_min_x = lx; rel_max_x = hx; rel_min_y = ly; rel_max_y = hy;
            have_rel = true;
        } else {
            rel_min_x = std::min(rel_min_x, lx); rel_max_x = std::max(rel_max_x, hx);
            rel_min_y = std::min(rel_min_y, ly); rel_max_y = std::max(rel_max_y, hy);
        }
        total_verts += sp->positions.size();
        total_indices += sp->indices.size();
        resolved.push_back(r);
    }

    if (!resolved.empty()) {
        // Group non-overlapping planar tiles by (texture, alpha, secondary) so alternating textures in a chunk
        // collapse into one draw call per unique texture without changing any pixel.
        const bool rect_xyz = (c.geometry.layout == 0 && c.geometry.swizzle == 0);
        const float dx = c.geometry.cell_size.x + c.geometry.cell_gap.x;
        const float dy = c.geometry.cell_size.y + c.geometry.cell_gap.y;
        constexpr float kRelTol = 8.0f * std::numeric_limits<float>::epsilon();
        const float tol_x = kRelTol * std::max({dx, std::fabs(rel_min_x), std::fabs(rel_max_x)});
        const float tol_y = kRelTol * std::max({dy, std::fabs(rel_min_y), std::fabs(rel_max_y)});
        const bool can_bucket = draw_batching_enabled() && rect_xyz && same_z && have_rel && dx > 0.0f && dy > 0.0f &&
                                (rel_max_x - rel_min_x <= dx + tol_x) && (rel_max_y - rel_min_y <= dy + tol_y);

        static std::vector<uint32_t> emit_order;
        emit_order.clear();
        emit_order.reserve(resolved.size());
        if (can_bucket) {
            struct Bucket {
                Texture2D* tex;
                Texture2D* alpha;
                const Sprite* sec_key;
                std::vector<uint32_t> items;
            };
            static std::vector<Bucket> buckets;
            for (Bucket& b : buckets) b.items.clear();
            size_t bcount = 0;
            for (uint32_t ri = 0; ri < resolved.size(); ri++) {
                const Resolved& r = resolved[ri];
                size_t bi = 0;
                for (; bi < bcount; bi++) {
                    if (buckets[bi].tex == r.tex && buckets[bi].alpha == r.alpha && buckets[bi].sec_key == r.sec_key)
                        break;
                }
                if (bi == bcount) {
                    if (bcount == buckets.size()) buckets.emplace_back();
                    buckets[bi].tex = r.tex;
                    buckets[bi].alpha = r.alpha;
                    buckets[bi].sec_key = r.sec_key;
                    buckets[bi].items.clear();
                    bcount++;
                }
                buckets[bi].items.push_back(ri);
            }
            bool reordered = false;
            for (size_t bi = 0; bi < bcount; bi++) {
                for (uint32_t ri : buckets[bi].items) {
                    if (ri != emit_order.size()) reordered = true;
                    emit_order.push_back(ri);
                }
            }
            ch.bucketed = reordered;
            if (reordered) {
                ch.rel_min_x = rel_min_x;
                ch.rel_max_x = rel_max_x;
                ch.rel_min_y = rel_min_y;
                ch.rel_max_y = rel_max_y;
            }
        } else {
            for (uint32_t ri = 0; ri < resolved.size(); ri++) emit_order.push_back(ri);
        }

        ch.all_white = all_white;
        const size_t vstride = all_white ? sizeof(TileVertex) : sizeof(TileVertexCol);
        ch.vb_bytes.resize(total_verts * vstride);
        ch.idx.reserve(total_indices);
        uint8_t* vout = ch.vb_bytes.data();
        uint32_t vcursor = 0;

        for (uint32_t ri : emit_order) {
            const Resolved& r = resolved[ri];
            const Tilemap::Tile& t = *r.tile;
            const Sprite* sp = r.sprite;
            const size_t vn = sp->positions.size();
            const size_t in = sp->indices.size();
            if (ch.runs.empty() || ch.runs.back().texture != r.tex || ch.runs.back().alpha != r.alpha ||
                (r.sec_key && ch.runs.back().sprite != sp) || ch.runs.back().vertex_count + vn > 0xffffu) {
                Cache::Run run;
                run.texture = r.tex;
                run.alpha = r.alpha;
                run.sprite = sp;
                run.first_vertex = vcursor;
                run.first_index = uint32_t(ch.idx.size());
                ch.runs.push_back(run);
            }
            Cache::Run& run = ch.runs.back();
            const uint32_t base = run.vertex_count;
            const uint32_t first_vert = vcursor;
            const Vector3 center = cell_center(c.geometry, c.anchor, t.pos);
            const size_t uvn = sp->uvs.size();
            for (size_t i = 0; i < vn; i++) {
                const Vector3 p = r.identity_mat ? add(sp->positions[i], center) : add(r.mat.point(sp->positions[i]), center);
                const Vector2 uv = i < uvn ? sp->uvs[i] : Vector2{0, 0};
                if (all_white) {
                    TileVertex tv{p.x, p.y, p.z, uv.x, uv.y};
                    std::memcpy(vout, &tv, sizeof tv);
                    vout += sizeof tv;
                } else {
                    TileVertexCol tv{p.x, p.y, p.z, uv.x, uv.y, r.color.r, r.color.g, r.color.b, r.color.a};
                    std::memcpy(vout, &tv, sizeof tv);
                    vout += sizeof tv;
                }
                if (ch.empty) {
                    ch.lo = ch.hi = p;
                    ch.empty = false;
                } else {
                    ch.lo = {std::min(ch.lo.x, p.x), std::min(ch.lo.y, p.y), std::min(ch.lo.z, p.z)};
                    ch.hi = {std::max(ch.hi.x, p.x), std::max(ch.hi.y, p.y), std::max(ch.hi.z, p.z)};
                }
            }
            vcursor += uint32_t(vn);
            const uint16_t base16 = uint16_t(base);
            for (size_t i = 0; i < in; i++) ch.idx.push_back(uint16_t(base16 + sp->indices[i]));
            run.vertex_count += uint32_t(vn);
            run.index_count += uint32_t(in);

            if (t.anim != Tilemap::kNone) {
                Cache::AnimSlot slot;
                slot.pos = t.pos;
                slot.tile_idx = r.tile_idx;
                slot.frame = r.anim_frame;
                slot.first_vert = first_vert;
                slot.patchable = is_standard_quad(sp) && sp->secondary_textures.empty();
                slot.tex = r.tex;
                slot.alpha = r.alpha;
                ch.anim_slots.push_back(slot);
            }
        }
        ch.vert_count = vcursor;
    }

    ch.has_anim = !ch.anim_slots.empty();
    ch.gpu_dirty = true;
    ch.ib_dirty = true;
    if (!ch.built) c.built_count++;
    ch.built = true;
    ch.dirty = false;
    c.builds++;
}

enum class AnimUpdate { Unchanged, Patched, NeedsRebuild };

// Checks animated tiles in a built chunk and, when frames changed on compatible quads, patches their vertices
// in place instead of rebuilding the whole chunk.
AnimUpdate update_animated_chunk(Cache& c, const Tilemap& tm, Cache::Chunk& ch) {
    if (ch.anim_slots.empty()) return AnimUpdate::Unchanged;
    bool any_changed = false;
    for (Cache::AnimSlot& s : ch.anim_slots) {
        const Tilemap::Tile* t = resolve_anim_tile(tm, s);
        if (!t || t->anim == Tilemap::kNone) return AnimUpdate::NeedsRebuild;
        const int32_t f = tm.current_frame(*t);
        if (f == s.frame) continue;
        any_changed = true;
        Sprite* sp = (f >= 0 && t->anim < tm.anims.size()) ? tm.anims[t->anim].sprites[size_t(f)] : nullptr;
        if (!s.patchable || !sp || sp->is_destroyed() || !is_standard_quad(sp) || !sp->secondary_textures.empty())
            return AnimUpdate::NeedsRebuild;
        Texture2D* tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
        Texture2D* alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
        if (tex != s.tex || alpha != s.alpha) return AnimUpdate::NeedsRebuild;
        if (ch.bucketed) {
            const bool tm_id = (t->matrix >= tm.matrices.size()) || is_identity_matrix(tm.matrices[t->matrix]);
            const bool id_mat = c.orientation_identity && tm_id;
            Matrix4 mat;
            if (!id_mat) {
                if (c.orientation_identity) mat = tm.matrices[t->matrix];
                else if (tm_id) mat = c.orientation;
                else mat = c.orientation * tm.matrices[t->matrix];
            }
            float lx, hx, ly, hy;
            tile_rel_xy_bounds(sp, id_mat, mat, lx, hx, ly, hy);
            if (lx < ch.rel_min_x || hx > ch.rel_max_x || ly < ch.rel_min_y || hy > ch.rel_max_y)
                return AnimUpdate::NeedsRebuild;
        }
    }
    if (!any_changed) return AnimUpdate::Unchanged;

    const size_t vstride = ch.all_white ? sizeof(TileVertex) : sizeof(TileVertexCol);
    if (ch.vb_bytes.size() < size_t(ch.vert_count) * vstride) return AnimUpdate::NeedsRebuild;

    for (Cache::AnimSlot& s : ch.anim_slots) {
        const Tilemap::Tile* t = resolve_anim_tile(tm, s);
        if (!t) return AnimUpdate::NeedsRebuild;
        const int32_t f = tm.current_frame(*t);
        if (f == s.frame) continue;
        Sprite* sp = tm.anims[t->anim].sprites[size_t(f)];
        const Vector3 center = cell_center(c.geometry, c.anchor, t->pos);
        const bool tm_id = (t->matrix >= tm.matrices.size()) || is_identity_matrix(tm.matrices[t->matrix]);
        const bool id_mat = c.orientation_identity && tm_id;
        Matrix4 mat;
        if (!id_mat) {
            if (c.orientation_identity) mat = tm.matrices[t->matrix];
            else if (tm_id) mat = c.orientation;
            else mat = c.orientation * tm.matrices[t->matrix];
        }
        uint8_t* dst = ch.vb_bytes.data() + size_t(s.first_vert) * vstride;
        const size_t uvn = sp->uvs.size();
        for (size_t i = 0; i < 4; i++, dst += vstride) {
            const Vector3 p = id_mat ? add(sp->positions[i], center) : add(mat.point(sp->positions[i]), center);
            const Vector2 uv = i < uvn ? sp->uvs[i] : Vector2{0, 0};
            const float head[5] = {p.x, p.y, p.z, uv.x, uv.y};
            std::memcpy(dst, head, sizeof head);
            ch.lo = {std::min(ch.lo.x, p.x), std::min(ch.lo.y, p.y), std::min(ch.lo.z, p.z)};
            ch.hi = {std::max(ch.hi.x, p.x), std::max(ch.hi.y, p.y), std::max(ch.hi.z, p.z)};
        }
        s.frame = f;
    }
    ch.gpu_dirty = true;
    c.builds++;
    return AnimUpdate::Patched;
}

Cache::Chunk& chunk_for(Cache& c, const Vector3Int& key) {
    auto [it, inserted] = c.by_key.emplace(Tilemap::key(key), uint32_t(c.chunks.size()));
    if (inserted) {
        c.chunks.emplace_back();
        c.chunks.back().key = key;
        c.order.push_back(it->second);
        c.order_dirty = true;
    }
    return c.chunks[it->second];
}

// Brings the chunk lists up to date with the tilemap: everything when what the geometry depends on changed, else
// only the chunks of the cells edited since the last look. Once a frame.
void refresh_structure(TilemapRenderer* r, Tilemap& tm, int frame) {
    if (!r->cache) r->cache = new Cache();
    Cache& c = *r->cache;
    const GridGeometry g = tm.geometry();
    const Vector3 anchor = g.cell_to_local_interpolated(tm.tile_anchor);
    const Vector3Int cs{std::max(1, r->chunk_size.x), std::max(1, r->chunk_size.y), std::max(1, r->chunk_size.z)};
    const bool same_inputs = c.tilemap == &tm && c.geometry == g && c.anchor.x == anchor.x && c.anchor.y == anchor.y &&
                             c.anchor.z == anchor.z && same_matrix(c.orientation, tm.orientation_matrix) &&
                             c.color.r == tm.color.r && c.color.g == tm.color.g && c.color.b == tm.color.b &&
                             c.color.a == tm.color.a && c.chunk_size.x == cs.x && c.chunk_size.y == cs.y &&
                             c.chunk_size.z == cs.z && c.sort_order == r->sort_order;
    if (same_inputs && c.version == tm.version) return;
    if (!same_inputs || tm.all_dirty) {
        for (Cache::Chunk& ch : c.chunks) free_geometry(c, ch);
        c.chunks.clear();
        c.order.clear();
        c.by_key.clear();
        c.built_count = 0;
        c.tilemap = &tm;
        c.geometry = g;
        c.anchor = anchor;
        c.orientation = tm.orientation_matrix;
        c.orientation_identity = is_identity_matrix(tm.orientation_matrix);
        c.color = tm.color;
        c.chunk_size = cs;
        c.sort_order = r->sort_order;
        for (const Tilemap::Tile& t : tm.tiles) {
            if (!draws(t)) continue;
            Cache::Chunk& ch = chunk_for(c, chunk_key(t.pos, cs));
            ch.cells.push_back(t.pos);
            ch.sorted = false;
        }
        c.margin = tilemap_margin(tm);
        c.margin_tables = tm.sprites.size() + tm.anims.size() + tm.matrices.size();
        tm.all_dirty = false;
        tm.dirty.clear();
    } else if (c.version != tm.version) {
        for (const Vector3Int& p : tm.dirty) {
            const Tilemap::Tile* t = tm.find(p);
            const bool want = t && draws(*t);
            auto it = c.by_key.find(Tilemap::key(chunk_key(p, cs)));
            if (!want && it == c.by_key.end()) continue;
            Cache::Chunk& ch = chunk_for(c, chunk_key(p, cs));
            auto at = std::find_if(ch.cells.begin(), ch.cells.end(),
                                   [&](const Vector3Int& q) { return q.x == p.x && q.y == p.y && q.z == p.z; });
            if (want && at == ch.cells.end()) {
                ch.cells.push_back(p);
                ch.sorted = false;
            } else if (!want && at != ch.cells.end()) {
                ch.cells.erase(at);
            }
            ch.dirty = true;
        }
        tm.dirty.clear();
    }
    const size_t tables = tm.sprites.size() + tm.anims.size() + tm.matrices.size();
    if (tables != c.margin_tables) {  // edits may have brought new sprites or matrices
        c.margin = std::max(c.margin, tilemap_margin(tm));
        c.margin_tables = tables;
    }
    c.version = tm.version;
    c.last_view_valid = false;
    const int32_t so = c.sort_order;
    for (Cache::Chunk& ch : c.chunks) {
        if (ch.sorted) continue;
        std::sort(ch.cells.begin(), ch.cells.end(), [so](const Vector3Int& a, const Vector3Int& b) {
            return cell_before(so, a, b);
        });
        ch.sorted = true;
    }
    if (c.order_dirty) {
        std::sort(c.order.begin(), c.order.end(),
                  [&](uint32_t a, uint32_t b) { return cell_before(so, c.chunks[a].key, c.chunks[b].key); });
        c.order_dirty = false;
    }
}

// A chunk's local bounds: its geometry's, or (not built, or stale) its cell centers grown by the sprites' reach.
bool chunk_bounds(const Cache& c, const Cache::Chunk& ch, Vector3& lo, Vector3& hi) {
    if (ch.cells.empty()) return false;
    if (ch.built && !ch.dirty && !(ch.empty && ch.has_anim)) {
        if (ch.empty) return false;
        lo = ch.lo;
        hi = ch.hi;
        return true;
    }
    bool any = false;
    for (const Vector3Int& p : ch.cells) {
        const Vector3 q = cell_center(c.geometry, c.anchor, p);
        if (!any) {
            lo = hi = q;
            any = true;
        } else {
            lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
            hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
        }
    }
    lo = {lo.x - c.margin, lo.y - c.margin, lo.z - c.margin};
    hi = {hi.x + c.margin, hi.y + c.margin, hi.z + c.margin};
    return true;
}

// Whether a local-space box is inside the view (clip space), conservatively.
bool box_visible(const Matrix4& local_to_clip, const Vector3& lo, const Vector3& hi) {
    float mn[2] = {1e30f, 1e30f}, mx[2] = {-1e30f, -1e30f};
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

// Gives back the geometry of chunks out of view for more than maxFrameAge frames, least recently used first, while
// more than maxChunkCount chunks are built. Once a frame.
void evict(TilemapRenderer* r, int frame) {
    Cache& c = *r->cache;
    if (c.evicted_frame == frame) return;
    c.evicted_frame = frame;
    const size_t cap = size_t(std::max(0, r->max_chunk_count));
    if (c.built_count <= cap) return;
    std::vector<uint32_t> old;
    for (uint32_t i = 0; i < c.chunks.size(); i++)
        if (c.chunks[i].built && frame - c.chunks[i].last_used > std::max(0, r->max_frame_age)) old.push_back(i);
    std::sort(old.begin(), old.end(), [&](uint32_t a, uint32_t b) { return c.chunks[a].last_used < c.chunks[b].last_used; });
    for (uint32_t i : old) {
        if (c.built_count <= cap) break;
        free_geometry(c, c.chunks[i]);
    }
}

Material* tilemap_material(const TilemapRenderer* r) {
    Material* mat = r->active_material(0);
    if (!mat) mat = default_sprite_material();
    if (!mat || mat->is_destroyed() || !mat->shader || mat->shader->is_destroyed() || !mat->shader->data)
        return nullptr;
    return mat;
}

void fill_run_overrides(const TilemapRenderer* r, const Cache::Run& run, PropertySheet& overrides) {
    const PropertySheet* pb = r->property_block_if_any();
    if (pb) {
        overrides = *pb;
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
        return;
    }
    overrides.clear();
    overrides.set_texture(prop_main_tex(),
                          run.texture ? static_cast<Texture*>(run.texture) : static_cast<Texture*>(white_texture()));
    if (run.alpha) {
        overrides.set_texture(prop_alpha_tex(), run.alpha);
        overrides.set_float(prop_enable_ext_alpha(), 1.0f);
    } else {
        overrides.set_float(prop_enable_ext_alpha(), 0.0f);
    }
    if (run.sprite) {
        for (const Sprite::SecondaryTexture& st : run.sprite->secondary_textures) {
            if (st.name.empty() || !st.texture || st.texture->is_destroyed()) continue;
            overrides.set_texture(property_id(st.name), st.texture);
        }
    }
    const float one[4] = {1, 1, 1, 1};
    overrides.set_vector(prop_renderer_color(), one);
    overrides.set_vector(prop_flip(), one);
}

void submit_run(const TilemapRenderer* r, Material* mat, const Matrix4& world, const Vector3* pos, const Vector2* uv,
                const Color* col, const uint16_t* idx, const Cache::Run& run) {
    if (run.index_count == 0 || run.vertex_count == 0) return;
    static PropertySheet overrides;
    fill_run_overrides(r, run, overrides);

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

bool upload_chunk_gpu(Cache::Chunk& ch) {
    if (!ch.gpu_dirty && ch.vb && ch.ib) return true;
    gfx::Device* dev = device();
    if (!dev || ch.vb_bytes.empty() || ch.idx.empty()) return false;
    if (!ch.ib_dirty && ch.vb && ch.ib && ch.vb->usage == gfx::BufferUsage::Dynamic &&
        ch.vb->size >= ch.vb_bytes.size()) {
        // Use write_buffer (persistent across frames) rather than update_buffer (single-frame transient on GXM).
        if (dev->write_buffer(ch.vb.get(), 0, ch.vb_bytes.data(), ch.vb_bytes.size())) {
            ch.gpu_dirty = false;
            return true;
        }
    }
    const gfx::BufferUsage vusage = ch.has_anim ? gfx::BufferUsage::Dynamic : gfx::BufferUsage::Static;
    ch.vb = dev->create_buffer(gfx::BufferKind::Vertex, ch.vb_bytes.size(), ch.vb_bytes.data(), vusage);
    ch.ib = dev->create_buffer(gfx::BufferKind::Index, ch.idx.size() * sizeof(uint16_t), ch.idx.data(),
                               gfx::BufferUsage::Static);
    if (!ch.vb || !ch.ib) {
        ch.vb.reset();
        ch.ib.reset();
        return false;
    }
    ch.gpu_dirty = false;
    ch.ib_dirty = false;
    // Static chunks live in GPU buffers until edited or evicted; drop the CPU staging copies to save RAM.
    if (!ch.has_anim) {
        std::vector<uint8_t>().swap(ch.vb_bytes);
        std::vector<uint16_t>().swap(ch.idx);
    }
    return true;
}

void submit_chunk_run(const TilemapRenderer* r, Material* mat, const Matrix4& world, const Cache::Chunk& ch,
                      const Cache::Run& run) {
    if (run.index_count == 0 || run.vertex_count == 0 || !ch.vb || !ch.ib) return;
    static PropertySheet overrides;
    fill_run_overrides(r, run, overrides);

    const uint32_t stride = uint32_t(ch.all_white ? sizeof(TileVertex) : sizeof(TileVertexCol));
    gfx::VertexAttrib attribs[3];
    attribs[0] = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    attribs[1] = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12};
    int attrib_count = 2;
    if (!ch.all_white) {
        attribs[2] = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 20};
        attrib_count = 3;
    }
    gfx::DrawCall call;
    call.streams[0] = {ch.vb.get(), stride, uint32_t(size_t(run.first_vertex) * stride)};
    call.stream_count = 1;
    call.attribs = attribs;
    call.attrib_count = attrib_count;
    call.index_buffer = ch.ib.get();
    call.index32 = false;
    call.first_index = run.first_index;
    call.index_count = run.index_count;
    call.topology = gfx::Topology::Triangles;
    submit_draw_call(mat, &overrides, nullptr, world, true, call);
}

bool renderer_drawable(const TilemapRenderer* r, uint32_t mask) {
    if (!r || r->is_destroyed() || !r->enabled || r->force_rendering_off) return false;
    if (!r->game_object || r->game_object->is_destroyed() || r->game_object->persistent_asset) return false;
    if (!((mask >> (r->game_object->layer & 31)) & 1u)) return false;
    return player::active_in_hierarchy(r->game_object);
}

Matrix4 renderer_world(const TilemapRenderer* r) {
    Transform* t = r->game_object ? r->game_object->transform() : nullptr;
    return t ? transform_local_to_world(t) : Matrix4::identity();
}

Matrix4 local_to_clip_for(Camera* cam, const Matrix4& world) {
    return camera_projection(cam) * camera_world_to_camera(cam) * world;
}

}  // namespace

size_t tilemap_prepare_view(TilemapRenderer* r, const Matrix4& local_to_clip, int frame, bool build) {
    Tilemap* tm = r ? r->tilemap() : nullptr;
    if (!tm) return 0;
    refresh_structure(r, *tm, frame);
    evict(r, frame);
    Cache& c = *r->cache;
    auto prepare_chunk = [&](Cache::Chunk& ch) -> bool {
        if (!ch.built || ch.dirty) {
            build_chunk(c, *tm, ch);
        } else if (update_animated_chunk(c, *tm, ch) == AnimUpdate::NeedsRebuild) {
            build_chunk(c, *tm, ch);
        }
        return !ch.empty;
    };
    if (c.last_view_valid && c.last_view_frame == frame && same_matrix(c.last_view_l2c, local_to_clip)) {
        if (build) {
            size_t out = 0;
            for (size_t k = 0; k < c.visible.size(); k++) {
                const uint32_t i = c.visible[k];
                Cache::Chunk& ch = c.chunks[i];
                if (!prepare_chunk(ch)) continue;
                ch.last_used = frame;
                c.visible[out++] = i;
            }
            c.visible.resize(out);
        }
        return c.visible.size();
    }
    c.visible.clear();
    for (uint32_t i : c.order) {
        Cache::Chunk& ch = c.chunks[i];
        Vector3 lo, hi;
        if (!chunk_bounds(c, ch, lo, hi) || !box_visible(local_to_clip, lo, hi)) continue;
        // Only chunks in view are (re)built, and an animated chunk only while it's in view.
        if (build && !prepare_chunk(ch)) continue;
        ch.last_used = frame;
        c.visible.push_back(i);
    }
    c.last_view_frame = frame;
    c.last_view_l2c = local_to_clip;
    c.last_view_valid = true;
    return c.visible.size();
}

TilemapCacheStats tilemap_cache_stats(const TilemapRenderer* r) {
    TilemapCacheStats s;
    if (!r || !r->cache) return s;
    s.chunks = r->cache->chunks.size();
    s.built = r->cache->built_count;
    s.builds = r->cache->builds;
    s.visible = r->cache->visible.size();
    return s;
}

void tilemap_visible_cells(const TilemapRenderer* r, std::vector<Vector3Int>& out) {
    out.clear();
    if (!r || !r->cache) return;
    for (uint32_t ci : r->cache->visible)
        out.insert(out.end(), r->cache->chunks[ci].cells.begin(), r->cache->chunks[ci].cells.end());
}

namespace {

void append_tilemap_items(Camera* cam, const Matrix4* vp_mat, TilemapRenderer* r, std::vector<TilemapItem>& out) {
    if (!renderer_drawable(r, cam->culling_mask)) return;
    Tilemap* tm = r->tilemap();
    if (!tm || tm->tiles.empty()) return;
    Material* mat = r->active_material(0);
    if (!mat) mat = default_sprite_material();
    const int32_t q = mat ? mat->queue() : 3000;
    const Matrix4 world = renderer_world(r);
    const Matrix4 l2c = vp_mat ? ((*vp_mat) * world) : local_to_clip_for(cam, world);
    // Culled here: only renderers (and, Individual mode, tiles) with chunks in view become items.
    if (tilemap_prepare_view(r, l2c, frame_number(), false) == 0) return;
    const Cache& c = *r->cache;
    if (r->mode == 1) {
        // Individual: the tiles of the chunks in view, emitted in sort order; the 2D sort is stable, so tiles at
        // the same depth keep it.
        static std::vector<Vector3Int> cells;
        tilemap_visible_cells(r, cells);
        out.reserve(out.size() + cells.size());
        for (const Vector3Int& p : cells) {
            const uint32_t tile_idx = tm->index.find(Tilemap::key(p));
            if (tile_idx == Tilemap::kNone) continue;
            TilemapItem item;
            item.renderer = r;
            item.tile = tile_idx;
            item.world_pos = world.point(cell_center(c.geometry, c.anchor, p));
            item.queue = q;
            out.push_back(item);
        }
    } else {
        Vector3 lo{0, 0, 0}, hi{0, 0, 0};
        bool any = false;
        for (uint32_t ci : c.visible) {
            Vector3 a, b;
            if (!chunk_bounds(c, c.chunks[ci], a, b)) continue;
            if (!any) {
                lo = a;
                hi = b;
                any = true;
            } else {
                lo = {std::min(lo.x, a.x), std::min(lo.y, a.y), std::min(lo.z, a.z)};
                hi = {std::max(hi.x, b.x), std::max(hi.y, b.y), std::max(hi.z, b.z)};
            }
        }
        TilemapItem item;
        item.renderer = r;
        item.world_pos = world.point({(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f});
        item.queue = q;
        out.push_back(item);
    }
}

}  // namespace

void collect_tilemap_items(Camera* cam, std::vector<TilemapItem>& out) {
    static ClassCache<TilemapRenderer> cache(ClassID::TilemapRenderer);
    const auto cached_renderers = cache.get();
    if (cached_renderers->empty() || !cam) return;
    for (TilemapRenderer* r : *cached_renderers) append_tilemap_items(cam, nullptr, r, out);
}

void collect_tilemap_items(Camera* cam, const Matrix4& vp_mat, const std::vector<Renderer*>& active_renderers,
                           std::vector<TilemapItem>& out) {
    if (active_renderers.empty() || !cam) return;
    for (Renderer* base : active_renderers) {
        append_tilemap_items(cam, &vp_mat, static_cast<TilemapRenderer*>(base), out);
    }
}

void draw_tilemap(Camera* cam, TilemapRenderer* r, const uint32_t* tiles, size_t tile_count) {
    if (!r || r->is_destroyed()) return;
    Tilemap* tm = r->tilemap();
    if (!tm) return;
    Material* mat = tilemap_material(r);
    if (!mat) return;
    const Matrix4 world = renderer_world(r);

    if (tiles) {  // Individual mode: build the given tiles now (they are adjacent in the sorted list)
        static std::vector<Vector3> pos;
        static std::vector<Vector2> uv;
        static std::vector<Color> col;
        static std::vector<uint16_t> idx;
        static std::vector<Cache::Run> runs;
        pos.clear();
        uv.clear();
        col.clear();
        idx.clear();
        runs.clear();
        Vector3 lo, hi;
        bool empty = true;
        const GridGeometry g = tm->geometry();
        const Vector3 anchor = g.cell_to_local_interpolated(tm->tile_anchor);
        for (size_t i = 0; i < tile_count; i++) {
            if (tiles[i] >= tm->tiles.size()) continue;
            const Tilemap::Tile& tile = tm->tiles[tiles[i]];
            append_tile(*tm, cell_center(g, anchor, tile.pos), tile, tm->current_sprite(tile), pos, uv, col, idx, runs,
                        lo, hi, empty);
        }
        for (const auto& run : runs) submit_run(r, mat, world, pos.data(), uv.data(), col.data(), idx.data(), run);
        return;
    }

    const Matrix4 local_to_clip = cam && !cam->is_destroyed() ? local_to_clip_for(cam, world) : Matrix4::identity();
    tilemap_prepare_view(r, local_to_clip, frame_number(), true);
    Cache& c = *r->cache;
    for (uint32_t i : c.visible) {
        Cache::Chunk& ch = c.chunks[i];
        if (!upload_chunk_gpu(ch)) continue;
        for (const auto& run : ch.runs) submit_chunk_run(r, mat, world, ch, run);
    }
}

void invalidate_tilemap_geometry() {
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (r->cache) {
            for (Cache::Chunk& ch : r->cache->chunks) free_geometry(*r->cache, ch);
            r->cache->version = 0;
            r->cache->tilemap = nullptr;  // the next look rebuilds the chunk lists too
            r->cache->last_view_valid = false;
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
        if (hit) tm->touch_all();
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
    {"x", ser::FieldKind::I32, RADICAL_SER_OFF(Int3, x)},
    {"y", ser::FieldKind::I32, RADICAL_SER_OFF(Int3, y)},
    {"z", ser::FieldKind::I32, RADICAL_SER_OFF(Int3, z)},
};
const ser::FieldTable kInt3Table = {"int3_storage", kInt3Fields, 3};

struct GridData {
    u::PPtr game_object;
    bool enabled = true;
    u::Vector3 cell_size{1, 1, 0}, cell_gap;
    int32_t layout = 0, swizzle = 0;
};
const ser::Field kGridFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, RADICAL_SER_OFF(GridData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, RADICAL_SER_OFF(GridData, enabled), nullptr, nullptr, true},
    {"m_CellSize", ser::FieldKind::Struct, RADICAL_SER_OFF(GridData, cell_size), &u::Vector3::kFields, nullptr, true},
    {"m_CellGap", ser::FieldKind::Struct, RADICAL_SER_OFF(GridData, cell_gap), &u::Vector3::kFields, nullptr, true},
    {"m_CellLayout", ser::FieldKind::I32, RADICAL_SER_OFF(GridData, layout), nullptr, nullptr, true},
    {"m_CellSwizzle", ser::FieldKind::I32, RADICAL_SER_OFF(GridData, swizzle), nullptr, nullptr, true},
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
    {"first", ser::FieldKind::Struct, RADICAL_SER_OFF(TileRaw, pos), &kInt3Table},
    {"second.m_TileIndex", ser::FieldKind::U32, RADICAL_SER_OFF(TileRaw, tile_index), nullptr, nullptr, true},
    {"second.m_TileSpriteIndex", ser::FieldKind::U32, RADICAL_SER_OFF(TileRaw, sprite_index), nullptr, nullptr, true},
    {"second.m_TileMatrixIndex", ser::FieldKind::U32, RADICAL_SER_OFF(TileRaw, matrix_index), nullptr, nullptr, true},
    {"second.m_TileColorIndex", ser::FieldKind::U32, RADICAL_SER_OFF(TileRaw, color_index), nullptr, nullptr, true},
    {"second.m_TileObjectToInstantiateIndex", ser::FieldKind::U32, RADICAL_SER_OFF(TileRaw, object_index), nullptr, nullptr, true},
    {"second.m_AllTileFlags", ser::FieldKind::U32, RADICAL_SER_OFF(TileRaw, flags), nullptr, nullptr, true},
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
    {"first", ser::FieldKind::Struct, RADICAL_SER_OFF(AnimRaw, pos), &kInt3Table},
    {"second.m_AnimatedSprites", ser::FieldKind::Array, RADICAL_SER_OFF(AnimRaw, sprites), nullptr, &kPPtrVec, true},
    {"second.m_AnimationSpeed", ser::FieldKind::F32, RADICAL_SER_OFF(AnimRaw, speed), nullptr, nullptr, true},
    {"second.m_AnimationTimeOffset", ser::FieldKind::F32, RADICAL_SER_OFF(AnimRaw, offset), nullptr, nullptr, true},
    {"second.m_Flags", ser::FieldKind::U32, RADICAL_SER_OFF(AnimRaw, flags), nullptr, nullptr, true},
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
    {"m_RefCount", ser::FieldKind::U32, RADICAL_SER_OFF(PPtrRef, ref_count), nullptr, nullptr, true},
    {"m_Data", ser::FieldKind::Struct, RADICAL_SER_OFF(PPtrRef, data), &u::PPtr::kFields},
};
const ser::FieldTable kPPtrRefTable = {"TileSpriteRef", kPPtrRefFields, 2};
const ser::ArrayOps kPPtrRefVec = {&kPPtrRefTable, ser::vec_resize<std::vector<PPtrRef>>,
                                   ser::vec_at<std::vector<PPtrRef>>};

struct MatrixRef {
    uint32_t ref_count = 0;
    Matrix4 m = Matrix4::identity();
};
#define MAT_FIELD(r, c) {"m_Data.e" #r #c, ser::FieldKind::F32, uint32_t(RADICAL_SER_OFF(MatrixRef, m) + ((c) * 4 + (r)) * sizeof(float))}
const ser::Field kMatrixRefFields[] = {
    {"m_RefCount", ser::FieldKind::U32, RADICAL_SER_OFF(MatrixRef, ref_count), nullptr, nullptr, true},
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
    {"m_RefCount", ser::FieldKind::U32, RADICAL_SER_OFF(ColorRef, ref_count), nullptr, nullptr, true},
    {"m_Data", ser::FieldKind::Struct, RADICAL_SER_OFF(ColorRef, c), &u::Color::kFields},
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
     uint32_t(RADICAL_SER_OFF(TilemapData, orientation_matrix) + RADICAL_SER_OFF(MatrixRef, m) + ((c) * 4 + (r)) * sizeof(float)), nullptr,   \
     nullptr, true}
const ser::Field kTilemapFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, RADICAL_SER_OFF(TilemapData, enabled), nullptr, nullptr, true},
    {"m_Tiles", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, tiles), nullptr, &kTileRawVec, true},
    {"m_AnimatedTiles", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, anims), nullptr, &kAnimRawVec, true},
    {"m_TileAssetArray", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, assets), nullptr, &kPPtrRefVec, true},
    {"m_TileSpriteArray", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, sprites), nullptr, &kPPtrRefVec, true},
    {"m_TileMatrixArray", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, matrices), nullptr, &kMatrixRefVec, true},
    {"m_TileColorArray", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, colors), nullptr, &kColorRefVec, true},
    {"m_TileObjectToInstantiateArray", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapData, objects), nullptr, &kPPtrRefVec, true},
    {"m_AnimationFrameRate", ser::FieldKind::F32, RADICAL_SER_OFF(TilemapData, frame_rate), nullptr, nullptr, true},
    {"m_Color", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapData, color), &u::Color::kFields, nullptr, true},
    {"m_Origin", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapData, origin), &kInt3Table, nullptr, true},
    {"m_Size", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapData, size), &kInt3Table, nullptr, true},
    {"m_TileAnchor", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapData, anchor), &u::Vector3::kFields, nullptr, true},
    {"m_TileOrientation", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapData, orientation), nullptr, nullptr, true},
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
    tm->assets.reserve(d.assets.size());
    for (const PPtrRef& r : d.assets) {
        Object* o = load_ref(r);
        tm->assets.push_back(o ? o->instance_id : 0);
    }
    tm->objects_to_instantiate.reserve(d.objects.size());
    for (const PPtrRef& r : d.objects) {
        Object* o = load_ref(r);
        tm->objects_to_instantiate.push_back(o ? o->instance_id : 0);
    }
    tm->matrices.reserve(std::max<size_t>(1, d.matrices.size()));
    for (const MatrixRef& r : d.matrices) tm->matrices.push_back(r.m);
    tm->colors.reserve(std::max<size_t>(1, d.colors.size()));
    for (const ColorRef& r : d.colors) tm->colors.push_back({r.c.r, r.c.g, r.c.b, r.c.a});
    if (tm->matrices.empty()) tm->matrices.push_back(Matrix4::identity());
    if (tm->colors.empty()) tm->colors.push_back({1, 1, 1, 1});

    auto idx_or_none = [](uint32_t i, size_t n) { return (i == 0xffffu || i == 0xffffffffu || i >= n) ? Tilemap::kNone : i; };
    tm->tiles.reserve(d.tiles.size());
    tm->index.reserve(d.tiles.size());
    for (const TileRaw& r : d.tiles) {
        Tilemap::Tile t;
        t.pos = {r.pos.x, r.pos.y, r.pos.z};
        t.sprite = idx_or_none(r.sprite_index, tm->sprites.size());
        t.matrix = r.matrix_index < tm->matrices.size() ? r.matrix_index : 0;
        t.color = r.color_index < tm->colors.size() ? r.color_index : 0;
        t.asset = idx_or_none(r.tile_index, tm->assets.size());
        t.object_to_instantiate = idx_or_none(r.object_index, tm->objects_to_instantiate.size());
        t.flags = r.flags;
        tm->index.insert_or_assign(Tilemap::key(t.pos), uint32_t(tm->tiles.size()));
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
    {"m_GameObject", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapRendererData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, RADICAL_SER_OFF(TilemapRendererData, enabled), nullptr, nullptr, true},
    {"m_CastShadows", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, cast_shadows), nullptr, nullptr, true},
    {"m_ReceiveShadows", ser::FieldKind::Bool, RADICAL_SER_OFF(TilemapRendererData, receive_shadows), nullptr, nullptr, true},
    {"m_RenderingLayerMask", ser::FieldKind::U32, RADICAL_SER_OFF(TilemapRendererData, rendering_layer_mask), nullptr, nullptr, true},
    {"m_RendererPriority", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, renderer_priority), nullptr, nullptr, true},
    {"m_Materials", ser::FieldKind::Array, RADICAL_SER_OFF(TilemapRendererData, materials), nullptr, &kPPtrVec, true},
    {"m_SortingLayerID", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, sorting_layer_id), nullptr, nullptr, true},
    {"m_SortingOrder", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, sorting_order), nullptr, nullptr, true},
    {"m_MaskInteraction", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, mask_interaction), nullptr, nullptr, true},
    {"m_ChunkSize", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapRendererData, chunk_size), &kInt3Table, nullptr, true},
    {"m_ChunkCullingBounds", ser::FieldKind::Struct, RADICAL_SER_OFF(TilemapRendererData, chunk_culling_bounds),
     &u::Vector3::kFields, nullptr, true},
    {"m_MaxChunkCount", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, max_chunk_count), nullptr, nullptr, true},
    {"m_MaxFrameAge", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, max_frame_age), nullptr, nullptr, true},
    {"m_SortOrder", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, sort_order), nullptr, nullptr, true},
    {"m_Mode", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, mode), nullptr, nullptr, true},
    {"m_DetectChunkCullingBounds", ser::FieldKind::I32, RADICAL_SER_OFF(TilemapRendererData, detect), nullptr, nullptr, true},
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
    for (const u::PPtr& p : d.materials) r->push_shared_material(dynamic_cast<Material*>(assets::load(h.file, p)));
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
    if (Material* def = default_sprite_material()) r->push_shared_material(def);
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
