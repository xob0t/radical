// Grid, Tilemap and TilemapRenderer (tilemap.h): serialized loaders, cell geometry, and chunked drawing.
#include "render/tilemap.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/class_cache.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/platform.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::render {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

using detail::prop_alpha_tex;
using detail::prop_enable_ext_alpha;
using detail::prop_flip;
using detail::prop_main_tex;
using detail::prop_renderer_color;

int32_t floor_div(int32_t a, int32_t b) {
    if (b <= 0) return 0;
    int32_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

Color mul(const Color& a, const Color& b) { return {a.r * b.r, a.g * b.g, a.b * b.b, a.a * b.a}; }

constexpr size_t kMaxSnapshotAnims = 32;
constexpr size_t kMaxSnapshotsPerChunk = 32;
constexpr size_t kDefaultSnapshotGpuBudget = 6 * 1024 * 1024;  // 6 MiB across all tilemap renderers

int g_tilemap_anim_cache_override = -1;  // -1 = env (default on), 0 = off, 1 = on
size_t g_tilemap_anim_cache_budget_override = 0;
uint64_t g_snapshot_use_seq = 0;
size_t g_snapshot_gpu_bytes = 0;

bool tilemap_anim_cache_enabled() {
    if (g_tilemap_anim_cache_override >= 0) return g_tilemap_anim_cache_override != 0;
    static const bool enabled = env_switch("RADICAL_TILEMAP_ANIM_CACHE", true);
    return enabled;
}

size_t snapshot_gpu_budget() {
    return g_tilemap_anim_cache_budget_override ? g_tilemap_anim_cache_budget_override : kDefaultSnapshotGpuBudget;
}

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
        if (matrices[i].bit_equals(m)) return uint32_t(i);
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

int32_t Tilemap::current_frame_for_anim(uint32_t anim_idx, float time_shift) const {
    if (anim_idx >= anims.size()) return -1;
    const Anim& a = anims[anim_idx];
    const int32_t n = int32_t(a.sprites.size());
    if (n <= 0) return -1;
    const double fps = double(a.speed) * double(animation_frame_rate);
    if (fps <= 0.0) return 0;
    const player::State& st = player::state;
    const double now = (a.flags & 2u) ? 0.0 : ((a.flags & 8u) ? st.unscaled_time : st.time);
    const double tsec = now + double(a.time_offset) + double(time_shift);
    const int64_t f = int64_t(std::floor(tsec * fps));
    if (a.flags & 1u) return int32_t(std::clamp<int64_t>(f, 0, n - 1));  // LoopOnce
    const int64_t m = f % n;
    return int32_t(m < 0 ? m + n : m);
}

int32_t Tilemap::current_frame(const Tile& t) const {
    return current_frame_for_anim(t.anim, t.anim_time_shift);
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
        uint16_t unique_slot = 0xffffu;  // index into Chunk::unique_anims when !has_shifted_anim
        bool patchable = false;          // true when built from a standard quad (secondary textures must match on patch)
        Texture2D* tex = nullptr;
        Texture2D* alpha = nullptr;
        const Sprite* sec_sprite = nullptr;  // non-null when the slot's sprite carries live secondary textures
    };
    struct ChunkAnimRef {
        uint32_t anim_idx = Tilemap::kNone;
        int32_t frame = -1;
    };
    struct AnimSnapshot {
        std::vector<int32_t> frames;  // 1:1 with Chunk::unique_anims
        std::vector<Run> runs;
        std::shared_ptr<gfx::Buffer> vb;
        std::shared_ptr<gfx::Buffer> ib;
        uint32_t vert_count = 0;
        bool all_white = true;
        bool empty = true;
        Vector3 lo{0, 0, 0}, hi{0, 0, 0};
        uint64_t last_use_seq = 0;
    };
    struct Chunk {
        Vector3Int key;
        std::vector<Vector3Int> cells;      // in draw order once `sorted`
        std::vector<Vector3Int> anim_cells; // animated cells only, in draw order (set by build_chunk)
        bool sorted = true;
        bool dirty = true;                  // the geometry is missing or stale
        // Static layer: built & uploaded once (BufferUsage::Static), untouched on animation ticks.
        // Holds all tiles when !has_anim, or static-only tiles when split == true.
        std::vector<uint8_t> static_vb_bytes;
        std::vector<uint16_t> static_idx;
        std::vector<Run> static_runs;
        std::unique_ptr<gfx::Buffer> static_vb;
        std::unique_ptr<gfx::Buffer> static_ib;
        uint32_t static_vert_count = 0;
        bool static_all_white = true;
        bool static_gpu_dirty = true;
        bool static_empty = true;
        Vector3 static_lo{0, 0, 0}, static_hi{0, 0, 0};
        // Animated layer: holds animated-only tiles when split == true, or all tiles in strict cell order
        // when has_anim && !split (overlapping tiles fallback).
        std::vector<AnimSlot> anim_slots;
        std::vector<ChunkAnimRef> unique_anims;  // deduplicated tm.anims used by this chunk
        bool has_shifted_anim = false;           // true when any animated tile has anim_time_shift != 0
        std::vector<AnimSnapshot> anim_snapshots;
        int active_snapshot = -1;        // index into anim_snapshots when drawing from a cached snapshot
        size_t snapshot_gpu_bytes = 0;   // deduplicated GPU bytes accounted in g_snapshot_gpu_bytes
        std::vector<uint8_t> anim_vb_bytes;
        std::vector<uint16_t> anim_idx;
        std::vector<Run> anim_runs;
        std::shared_ptr<gfx::Buffer> anim_vb;
        std::shared_ptr<gfx::Buffer> anim_ib;
        uint32_t anim_vert_count = 0;
        bool anim_all_white = true;
        bool anim_gpu_dirty = true;
        bool anim_ib_dirty = true;
        bool anim_empty = true;
        bool anim_staging_empty = true;
        Vector3 anim_lo{0, 0, 0}, anim_hi{0, 0, 0};
        Vector3 anim_staging_lo{0, 0, 0}, anim_staging_hi{0, 0, 0};
        bool has_anim = false;
        bool split = false;                 // true when static and animated tiles are in separate VBs
        bool bucketed = false;              // true when texture bucketing or split reordered cells off strict order
        bool has_static_rel = false;
        float static_rel_min_x = 0.0f, static_rel_max_x = 0.0f;
        float static_rel_min_y = 0.0f, static_rel_max_y = 0.0f;
        float rel_min_x = 0.0f, rel_max_x = 0.0f;  // cell-relative XY bounds that proved non-overlap
        float rel_min_y = 0.0f, rel_max_y = 0.0f;
        bool built = false;
        bool empty = true;
        Vector3 lo{0, 0, 0}, hi{0, 0, 0};  // combined built geometry bounds (local)
        mutable Vector3 cell_lo{0, 0, 0}, cell_hi{0, 0, 0};  // cached cell-center bounds (local)
        mutable bool cell_bounds_valid = false;
        int last_used = -1;                // the frame it was last in view
    };
    ~Cache() {
        for (Chunk& ch : chunks) {
            g_snapshot_gpu_bytes -= ch.snapshot_gpu_bytes;
            ch.snapshot_gpu_bytes = 0;
            ch.anim_snapshots.clear();
        }
    }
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
    bool prewarmed = false;       // true once prewarm_tilemap built all chunks; disables max_frame_age eviction
    int evicted_frame = -1000;
    size_t built_count = 0;
    uint64_t builds = 0;          // chunk geometry builds and animation updates, all time (tests and stats)
    uint64_t static_uploads = 0;
    uint64_t anim_uploads = 0;
    uint64_t anim_rebuilds = 0;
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

bool has_live_secondary_textures(const Sprite* sp) {
    if (!sp || sp->is_destroyed() || sp->secondary_textures.empty()) return false;
    for (const Sprite::SecondaryTexture& st : sp->secondary_textures) {
        if (!st.name.empty() && st.texture && !st.texture->is_destroyed()) return true;
    }
    return false;
}

bool same_secondary_textures(const Sprite* a, const Sprite* b) {
    if (a == b) return true;
    const bool a_live = has_live_secondary_textures(a);
    const bool b_live = has_live_secondary_textures(b);
    if (!a_live && !b_live) return true;
    if (a_live != b_live) return false;
    size_t ia = 0, ib = 0;
    const auto& va = a->secondary_textures;
    const auto& vb = b->secondary_textures;
    while (true) {
        while (ia < va.size() && (va[ia].name.empty() || !va[ia].texture || va[ia].texture->is_destroyed())) ia++;
        while (ib < vb.size() && (vb[ib].name.empty() || !vb[ib].texture || vb[ib].texture->is_destroyed())) ib++;
        if (ia == va.size() && ib == vb.size()) return true;
        if (ia == va.size() || ib == vb.size()) return false;
        if (va[ia].texture != vb[ib].texture || va[ia].name != vb[ib].name) return false;
        ia++;
        ib++;
    }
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
        !same_secondary_textures(runs.back().sprite, sp) || runs.back().vertex_count + vn > 0xffffu) {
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

void update_chunk_snapshot_bytes(Cache::Chunk& ch) {
    g_snapshot_gpu_bytes -= ch.snapshot_gpu_bytes;
    size_t total = 0;
    for (size_t i = 0; i < ch.anim_snapshots.size(); i++) {
        const auto& s = ch.anim_snapshots[i];
        if (s.vb) {
            bool dup = false;
            for (size_t j = 0; j < i; j++)
                if (ch.anim_snapshots[j].vb.get() == s.vb.get()) {
                    dup = true;
                    break;
                }
            if (!dup) total += s.vb->size;
        }
        if (s.ib) {
            bool dup = false;
            for (size_t j = 0; j < i; j++)
                if (ch.anim_snapshots[j].ib.get() == s.ib.get()) {
                    dup = true;
                    break;
                }
            if (!dup) total += s.ib->size;
        }
    }
    ch.snapshot_gpu_bytes = total;
    g_snapshot_gpu_bytes += total;
}

void clear_chunk_snapshots(Cache::Chunk& ch) {
    g_snapshot_gpu_bytes -= ch.snapshot_gpu_bytes;
    ch.snapshot_gpu_bytes = 0;
    ch.active_snapshot = -1;
    std::vector<Cache::AnimSnapshot>().swap(ch.anim_snapshots);
}

void erase_chunk_snapshot(Cache::Chunk& ch, size_t idx) {
    if (idx >= ch.anim_snapshots.size()) return;
    ch.anim_snapshots.erase(ch.anim_snapshots.begin() + ptrdiff_t(idx));
    if (ch.active_snapshot == int(idx)) {
        ch.active_snapshot = -1;
    } else if (ch.active_snapshot > int(idx)) {
        ch.active_snapshot--;
    }
    update_chunk_snapshot_bytes(ch);
}

bool snapshot_eligible(const Cache::Chunk& ch) {
    return tilemap_anim_cache_enabled() && ch.has_anim && !ch.has_shifted_anim && !ch.unique_anims.empty() &&
           ch.unique_anims.size() <= kMaxSnapshotAnims;
}

bool evict_oldest_inactive_snapshot() {
    Cache::Chunk* best_ch = nullptr;
    size_t best_idx = SIZE_MAX;
    uint64_t best_seq = UINT64_MAX;
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (!r || !r->cache) continue;
        for (Cache::Chunk& ch : r->cache->chunks) {
            for (size_t i = 0; i < ch.anim_snapshots.size(); i++) {
                if (int(i) == ch.active_snapshot) continue;
                if (ch.anim_snapshots[i].last_use_seq < best_seq) {
                    best_seq = ch.anim_snapshots[i].last_use_seq;
                    best_ch = &ch;
                    best_idx = i;
                }
            }
        }
    }
    if (!best_ch) return false;
    erase_chunk_snapshot(*best_ch, best_idx);
    return true;
}

size_t snapshot_additional_bytes(const Cache::Chunk& ch, const gfx::Buffer* vb, const gfx::Buffer* ib) {
    size_t add = 0;
    if (vb) {
        bool shared = false;
        for (const auto& s : ch.anim_snapshots)
            if (s.vb.get() == vb) {
                shared = true;
                break;
            }
        if (!shared) add += vb->size;
    }
    if (ib) {
        bool shared = false;
        for (const auto& s : ch.anim_snapshots)
            if (s.ib.get() == ib) {
                shared = true;
                break;
            }
        if (!shared) add += ib->size;
    }
    return add;
}

void store_active_snapshot(Cache::Chunk& ch) {
    if (!snapshot_eligible(ch)) return;
    if (!ch.anim_staging_empty && (!ch.anim_vb || !ch.anim_ib)) return;
    std::vector<int32_t> frames(ch.unique_anims.size());
    for (size_t i = 0; i < ch.unique_anims.size(); i++) frames[i] = ch.unique_anims[i].frame;

    for (size_t i = 0; i < ch.anim_snapshots.size(); i++) {
        if (ch.anim_snapshots[i].frames == frames) {
            auto& s = ch.anim_snapshots[i];
            s.runs = ch.anim_runs;
            s.vb = ch.anim_staging_empty ? nullptr : ch.anim_vb;
            s.ib = ch.anim_staging_empty ? nullptr : ch.anim_ib;
            s.vert_count = ch.anim_vert_count;
            s.all_white = ch.anim_all_white;
            s.empty = ch.anim_staging_empty;
            s.lo = ch.anim_staging_lo;
            s.hi = ch.anim_staging_hi;
            s.last_use_seq = ++g_snapshot_use_seq;
            ch.active_snapshot = int(i);
            update_chunk_snapshot_bytes(ch);
            return;
        }
    }

    while (ch.anim_snapshots.size() >= kMaxSnapshotsPerChunk) {
        size_t oldest = SIZE_MAX;
        uint64_t best_seq = UINT64_MAX;
        for (size_t i = 0; i < ch.anim_snapshots.size(); i++) {
            if (int(i) == ch.active_snapshot) continue;
            if (ch.anim_snapshots[i].last_use_seq < best_seq) {
                best_seq = ch.anim_snapshots[i].last_use_seq;
                oldest = i;
            }
        }
        if (oldest == SIZE_MAX) break;
        erase_chunk_snapshot(ch, oldest);
    }

    const size_t budget = snapshot_gpu_budget();
    const gfx::Buffer* vb_ptr = ch.anim_staging_empty ? nullptr : ch.anim_vb.get();
    const gfx::Buffer* ib_ptr = ch.anim_staging_empty ? nullptr : ch.anim_ib.get();
    while (g_snapshot_gpu_bytes + snapshot_additional_bytes(ch, vb_ptr, ib_ptr) > budget) {
        if (!evict_oldest_inactive_snapshot()) break;
    }
    if (g_snapshot_gpu_bytes + snapshot_additional_bytes(ch, vb_ptr, ib_ptr) > budget) return;

    Cache::AnimSnapshot snap;
    snap.frames = std::move(frames);
    snap.runs = ch.anim_runs;
    snap.vb = ch.anim_staging_empty ? nullptr : ch.anim_vb;
    snap.ib = ch.anim_staging_empty ? nullptr : ch.anim_ib;
    snap.vert_count = ch.anim_vert_count;
    snap.all_white = ch.anim_all_white;
    snap.empty = ch.anim_staging_empty;
    snap.lo = ch.anim_staging_lo;
    snap.hi = ch.anim_staging_hi;
    snap.last_use_seq = ++g_snapshot_use_seq;
    ch.anim_snapshots.push_back(std::move(snap));
    ch.active_snapshot = int(ch.anim_snapshots.size() - 1);
    update_chunk_snapshot_bytes(ch);
}

void free_geometry(Cache& c, Cache::Chunk& ch) {
    if (ch.built) c.built_count--;
    clear_chunk_snapshots(ch);
    ch.built = false;
    ch.dirty = true;
    ch.static_gpu_dirty = true;
    ch.static_empty = true;
    ch.static_vert_count = 0;
    ch.static_vb.reset();
    ch.static_ib.reset();
    ch.anim_gpu_dirty = true;
    ch.anim_ib_dirty = true;
    ch.anim_empty = true;
    ch.anim_staging_empty = true;
    ch.anim_vert_count = 0;
    ch.anim_vb.reset();
    ch.anim_ib.reset();
    ch.has_anim = false;
    ch.has_shifted_anim = false;
    ch.split = false;
    ch.bucketed = false;
    ch.has_static_rel = false;
    ch.static_rel_min_x = ch.static_rel_max_x = ch.static_rel_min_y = ch.static_rel_max_y = 0.0f;
    ch.rel_min_x = ch.rel_max_x = ch.rel_min_y = ch.rel_max_y = 0.0f;
    ch.empty = true;
    std::vector<Vector3Int>().swap(ch.anim_cells);
    std::vector<Cache::AnimSlot>().swap(ch.anim_slots);
    std::vector<Cache::ChunkAnimRef>().swap(ch.unique_anims);
    std::vector<uint8_t>().swap(ch.static_vb_bytes);
    std::vector<uint16_t>().swap(ch.static_idx);
    std::vector<Cache::Run>().swap(ch.static_runs);
    std::vector<uint8_t>().swap(ch.anim_vb_bytes);
    std::vector<uint16_t>().swap(ch.anim_idx);
    std::vector<Cache::Run>().swap(ch.anim_runs);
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

struct ResolvedTile {
    uint32_t tile_idx;
    const Tilemap::Tile* tile;
    Sprite* sprite;
    Texture2D* tex;
    Texture2D* alpha;
    const Sprite* sec_key;
    int32_t anim_frame;
    uint16_t unique_slot;
    Color color;
    bool identity_mat;
    Matrix4 mat;
};

// Emits a layer's vertices, indices, runs (and optionally animated slots) from `items`, optionally bucketing
// non-overlapping tiles by (tex, alpha, secondary) so alternating textures collapse into one draw per texture.
bool emit_tile_layer(const Cache& c, const std::vector<ResolvedTile>& items, bool bucket,
                     std::vector<uint8_t>& vb_bytes, std::vector<uint16_t>& idx, std::vector<Cache::Run>& runs,
                     uint32_t& vert_count, bool& all_white, Vector3& lo, Vector3& hi, bool& empty,
                     std::vector<Cache::AnimSlot>* anim_slots_out) {
    vb_bytes.clear();
    idx.clear();
    runs.clear();
    vert_count = 0;
    all_white = true;
    empty = true;
    if (items.empty()) return false;

    size_t total_verts = 0, total_indices = 0;
    for (const ResolvedTile& r : items) {
        if (r.color.r != 1.0f || r.color.g != 1.0f || r.color.b != 1.0f || r.color.a != 1.0f) all_white = false;
        total_verts += r.sprite->positions.size();
        total_indices += r.sprite->indices.size();
    }

    static std::vector<uint32_t> emit_order;
    emit_order.clear();
    emit_order.reserve(items.size());
    bool reordered = false;
    if (bucket) {
        struct Bucket {
            Texture2D* tex;
            Texture2D* alpha;
            const Sprite* sec_key;
            std::vector<uint32_t> indices;
        };
        static std::vector<Bucket> buckets;
        for (Bucket& b : buckets) b.indices.clear();
        size_t bcount = 0;
        for (uint32_t ri = 0; ri < items.size(); ri++) {
            const ResolvedTile& r = items[ri];
            size_t bi = 0;
            for (; bi < bcount; bi++) {
                if (buckets[bi].tex == r.tex && buckets[bi].alpha == r.alpha &&
                    same_secondary_textures(buckets[bi].sec_key, r.sec_key))
                    break;
            }
            if (bi == bcount) {
                if (bcount == buckets.size()) buckets.emplace_back();
                buckets[bi].tex = r.tex;
                buckets[bi].alpha = r.alpha;
                buckets[bi].sec_key = r.sec_key;
                buckets[bi].indices.clear();
                bcount++;
            }
            buckets[bi].indices.push_back(ri);
        }
        for (size_t bi = 0; bi < bcount; bi++) {
            for (uint32_t ri : buckets[bi].indices) {
                if (ri != emit_order.size()) reordered = true;
                emit_order.push_back(ri);
            }
        }
    } else {
        for (uint32_t ri = 0; ri < items.size(); ri++) emit_order.push_back(ri);
    }

    const size_t vstride = all_white ? sizeof(TileVertex) : sizeof(TileVertexCol);
    vb_bytes.resize(total_verts * vstride);
    idx.reserve(total_indices);
    uint8_t* vout = vb_bytes.data();
    uint32_t vcursor = 0;

    for (uint32_t ri : emit_order) {
        const ResolvedTile& r = items[ri];
        const Tilemap::Tile& t = *r.tile;
        const Sprite* sp = r.sprite;
        const size_t vn = sp->positions.size();
        const size_t in = sp->indices.size();
        if (runs.empty() || runs.back().texture != r.tex || runs.back().alpha != r.alpha ||
            !same_secondary_textures(runs.back().sprite, sp) || runs.back().vertex_count + vn > 0xffffu) {
            Cache::Run run;
            run.texture = r.tex;
            run.alpha = r.alpha;
            run.sprite = sp;
            run.first_vertex = vcursor;
            run.first_index = uint32_t(idx.size());
            runs.push_back(run);
        }
        Cache::Run& run = runs.back();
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
            if (empty) {
                lo = hi = p;
                empty = false;
            } else {
                lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
                hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
            }
        }
        vcursor += uint32_t(vn);
        const uint16_t base16 = uint16_t(base);
        for (size_t i = 0; i < in; i++) idx.push_back(uint16_t(base16 + sp->indices[i]));
        run.vertex_count += uint32_t(vn);
        run.index_count += uint32_t(in);

        if (anim_slots_out && t.anim != Tilemap::kNone) {
            Cache::AnimSlot slot;
            slot.pos = t.pos;
            slot.tile_idx = r.tile_idx;
            slot.frame = r.anim_frame;
            slot.first_vert = first_vert;
            slot.unique_slot = r.unique_slot;
            slot.patchable = is_standard_quad(sp);
            slot.tex = r.tex;
            slot.alpha = r.alpha;
            slot.sec_sprite = r.sec_key;
            anim_slots_out->push_back(slot);
        }
    }
    vert_count = vcursor;
    return reordered;
}

void combine_chunk_bounds(Cache::Chunk& ch) {
    if (!ch.static_empty && !ch.anim_empty) {
        ch.empty = false;
        ch.lo = {std::min(ch.static_lo.x, ch.anim_lo.x), std::min(ch.static_lo.y, ch.anim_lo.y),
                 std::min(ch.static_lo.z, ch.anim_lo.z)};
        ch.hi = {std::max(ch.static_hi.x, ch.anim_hi.x), std::max(ch.static_hi.y, ch.anim_hi.y),
                 std::max(ch.static_hi.z, ch.anim_hi.z)};
    } else if (!ch.static_empty) {
        ch.empty = false;
        ch.lo = ch.static_lo;
        ch.hi = ch.static_hi;
    } else if (!ch.anim_empty) {
        ch.empty = false;
        ch.lo = ch.anim_lo;
        ch.hi = ch.anim_hi;
    } else {
        ch.empty = true;
        ch.lo = ch.hi = {0, 0, 0};
    }
}

uint16_t register_chunk_unique_anim(const Tilemap& tm, Cache::Chunk& ch, uint32_t anim_idx, int32_t& out_frame) {
    for (size_t i = 0; i < ch.unique_anims.size(); i++) {
        if (ch.unique_anims[i].anim_idx == anim_idx) {
            out_frame = ch.unique_anims[i].frame;
            return uint16_t(i);
        }
    }
    out_frame = tm.current_frame_for_anim(anim_idx, 0.0f);
    const uint16_t slot = uint16_t(ch.unique_anims.size());
    ch.unique_anims.push_back({anim_idx, out_frame});
    return slot;
}

bool cell_non_overlapping(const Cache& c, float rel_min_x, float rel_max_x, float rel_min_y, float rel_max_y) {
    const float dx = c.geometry.cell_size.x + c.geometry.cell_gap.x;
    const float dy = c.geometry.cell_size.y + c.geometry.cell_gap.y;
    if (dx <= 0.0f || dy <= 0.0f) return false;
    constexpr float kRelTol = 8.0f * std::numeric_limits<float>::epsilon();
    const float tol_x = kRelTol * std::max({dx, std::fabs(rel_min_x), std::fabs(rel_max_x)});
    const float tol_y = kRelTol * std::max({dy, std::fabs(rel_min_y), std::fabs(rel_max_y)});
    return (rel_max_x - rel_min_x <= dx + tol_x) && (rel_max_y - rel_min_y <= dy + tol_y);
}

void build_chunk(Cache& c, const Tilemap& tm, Cache::Chunk& ch) {
    const bool prev_built = ch.built;
    const bool prev_split = ch.split;
    ch.anim_cells.clear();
    ch.anim_slots.clear();
    ch.unique_anims.clear();
    ch.has_shifted_anim = false;
    ch.active_snapshot = -1;
    ch.static_vb_bytes.clear();
    ch.static_idx.clear();
    ch.static_runs.clear();
    ch.static_vert_count = 0;
    ch.static_all_white = true;
    ch.static_empty = true;
    ch.anim_vb_bytes.clear();
    ch.anim_idx.clear();
    ch.anim_runs.clear();
    ch.anim_vert_count = 0;
    ch.anim_all_white = true;
    ch.anim_empty = true;
    ch.empty = true;
    ch.split = false;
    ch.bucketed = false;
    ch.has_static_rel = false;
    ch.static_rel_min_x = ch.static_rel_max_x = ch.static_rel_min_y = ch.static_rel_max_y = 0.0f;
    ch.rel_min_x = ch.rel_max_x = ch.rel_min_y = ch.rel_max_y = 0.0f;

    static std::vector<ResolvedTile> resolved;
    static std::vector<ResolvedTile> static_resolved;
    static std::vector<ResolvedTile> anim_resolved;
    static std::vector<Cache::AnimSlot> null_anim_slots;
    resolved.clear();
    static_resolved.clear();
    anim_resolved.clear();
    null_anim_slots.clear();
    resolved.reserve(ch.cells.size());

    bool same_z = true;
    int32_t first_z = 0;
    bool have_rel = false;
    float rel_min_x = 0, rel_max_x = 0, rel_min_y = 0, rel_max_y = 0;
    bool have_static_rel = false;
    float s_min_x = 0, s_max_x = 0, s_min_y = 0, s_max_y = 0;
    bool has_anim = false;

    for (uint32_t k = 0; k < ch.cells.size(); k++) {
        const uint32_t tile_idx = tm.index.find(Tilemap::key(ch.cells[k]));
        if (tile_idx == Tilemap::kNone) continue;
        const Tilemap::Tile& t = tm.tiles[tile_idx];
        const bool is_anim = t.anim != Tilemap::kNone;
        int32_t af = -1;
        uint16_t uslot = 0xffffu;
        if (is_anim) {
            has_anim = true;
            ch.anim_cells.push_back(t.pos);
            if (t.anim_time_shift != 0.0f) {
                ch.has_shifted_anim = true;
                af = tm.current_frame(t);
            } else {
                uslot = register_chunk_unique_anim(tm, ch, t.anim, af);
            }
        }
        Sprite* sp = (af >= 0) ? tm.anims[t.anim].sprites[size_t(af)]
                               : (t.sprite < tm.sprites.size() ? tm.sprites[t.sprite] : nullptr);
        if (!sp || sp->is_destroyed() || sp->positions.empty() || sp->indices.empty()) {
            if (is_anim) {
                Cache::AnimSlot slot;
                slot.pos = t.pos;
                slot.tile_idx = tile_idx;
                slot.frame = af;
                slot.unique_slot = uslot;
                slot.patchable = false;
                null_anim_slots.push_back(slot);
            }
            continue;
        }

        if (resolved.empty()) first_z = t.pos.z;
        else if (t.pos.z != first_z) same_z = false;

        ResolvedTile r;
        r.tile_idx = tile_idx;
        r.tile = &t;
        r.sprite = sp;
        r.tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
        r.alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
        r.sec_key = has_live_secondary_textures(sp) ? sp : nullptr;
        r.anim_frame = af;
        r.unique_slot = uslot;
        r.color = mul(t.color < tm.colors.size() ? tm.colors[t.color] : Color{1, 1, 1, 1}, tm.color);

        const bool tm_id = (t.matrix >= tm.matrices.size()) || tm.matrices[t.matrix].is_identity();
        r.identity_mat = c.orientation_identity && tm_id;
        if (!r.identity_mat) {
            if (c.orientation_identity) r.mat = tm.matrices[t.matrix];
            else if (tm_id) r.mat = c.orientation;
            else r.mat = c.orientation * tm.matrices[t.matrix];
        }

        float lx, hx, ly, hy;
        tile_rel_xy_bounds(sp, r.identity_mat, r.mat, lx, hx, ly, hy);
        if (!have_rel) {
            rel_min_x = lx; rel_max_x = hx; rel_min_y = ly; rel_max_y = hy;
            have_rel = true;
        } else {
            rel_min_x = std::min(rel_min_x, lx); rel_max_x = std::max(rel_max_x, hx);
            rel_min_y = std::min(rel_min_y, ly); rel_max_y = std::max(rel_max_y, hy);
        }
        if (!is_anim) {
            if (!have_static_rel) {
                s_min_x = lx; s_max_x = hx; s_min_y = ly; s_max_y = hy;
                have_static_rel = true;
            } else {
                s_min_x = std::min(s_min_x, lx); s_max_x = std::max(s_max_x, hx);
                s_min_y = std::min(s_min_y, ly); s_max_y = std::max(s_max_y, hy);
            }
        }
        resolved.push_back(r);
    }

    const bool rect_xyz = (c.geometry.layout == 0 && c.geometry.swizzle == 0);
    const bool non_overlapping = rect_xyz && same_z && (!have_rel || cell_non_overlapping(c, rel_min_x, rel_max_x, rel_min_y, rel_max_y));
    const bool can_bucket = draw_batching_enabled() && non_overlapping;

    if (!has_anim) {
        // Purely static chunk: emit everything into the Static VB/IB.
        ch.anim_vb.reset();
        ch.anim_ib.reset();
        ch.anim_gpu_dirty = false;
        ch.anim_ib_dirty = false;
        if (!resolved.empty()) {
            ch.bucketed = emit_tile_layer(c, resolved, can_bucket, ch.static_vb_bytes, ch.static_idx, ch.static_runs,
                                          ch.static_vert_count, ch.static_all_white, ch.static_lo, ch.static_hi,
                                          ch.static_empty, nullptr);
        }
        ch.static_gpu_dirty = !ch.static_empty;
        if (ch.static_empty) {
            ch.static_vb.reset();
            ch.static_ib.reset();
        }
    } else if (can_bucket) {
        for (const ResolvedTile& r : resolved) {
            if (r.tile->anim == Tilemap::kNone) static_resolved.push_back(r);
            else anim_resolved.push_back(r);
        }
        // Only split into separate Static + Dynamic VBs when static tiles are actually present; a chunk with only
        // animated tiles already lives wholly in anim_vb and only needs overlap checks if bucketing reordered it.
        const bool do_split = !static_resolved.empty();
        ch.split = do_split;
        ch.has_static_rel = have_static_rel;
        ch.static_rel_min_x = s_min_x;
        ch.static_rel_max_x = s_max_x;
        ch.static_rel_min_y = s_min_y;
        ch.static_rel_max_y = s_max_y;
        ch.rel_min_x = rel_min_x;
        ch.rel_max_x = rel_max_x;
        ch.rel_min_y = rel_min_y;
        ch.rel_max_y = rel_max_y;

        if (do_split) {
            emit_tile_layer(c, static_resolved, true, ch.static_vb_bytes, ch.static_idx, ch.static_runs,
                            ch.static_vert_count, ch.static_all_white, ch.static_lo, ch.static_hi, ch.static_empty,
                            nullptr);
        }
        ch.static_gpu_dirty = !ch.static_empty;
        if (ch.static_empty) {
            ch.static_vb.reset();
            ch.static_ib.reset();
        }

        bool anim_reordered = false;
        if (!anim_resolved.empty()) {
            anim_reordered = emit_tile_layer(c, anim_resolved, true, ch.anim_vb_bytes, ch.anim_idx, ch.anim_runs,
                                             ch.anim_vert_count, ch.anim_all_white, ch.anim_lo, ch.anim_hi,
                                             ch.anim_empty, &ch.anim_slots);
        }
        ch.bucketed = do_split || anim_reordered;
        for (const Cache::AnimSlot& ns : null_anim_slots) ch.anim_slots.push_back(ns);
        ch.anim_gpu_dirty = !ch.anim_empty;
        ch.anim_ib_dirty = true;
        if (ch.anim_empty) {
            ch.anim_vb.reset();
            ch.anim_ib.reset();
        }
    } else {
        // Overlapping tiles, non-rectangular/swizzled layout, mixed Z, or batching disabled: emit all tiles in
        // strict cell order into the animated layer so pixel draw order is preserved identically.
        ch.static_vb.reset();
        ch.static_ib.reset();
        ch.static_gpu_dirty = false;
        if (!resolved.empty()) {
            emit_tile_layer(c, resolved, false, ch.anim_vb_bytes, ch.anim_idx, ch.anim_runs, ch.anim_vert_count,
                            ch.anim_all_white, ch.anim_lo, ch.anim_hi, ch.anim_empty, &ch.anim_slots);
        }
        for (const Cache::AnimSlot& ns : null_anim_slots) ch.anim_slots.push_back(ns);
        ch.anim_gpu_dirty = !ch.anim_empty;
        ch.anim_ib_dirty = true;
        if (ch.anim_empty) {
            ch.anim_vb.reset();
            ch.anim_ib.reset();
        }
    }

    if (prev_built && ch.split != prev_split) clear_chunk_snapshots(ch);
    ch.anim_staging_lo = ch.anim_lo;
    ch.anim_staging_hi = ch.anim_hi;
    ch.anim_staging_empty = ch.anim_empty;
    combine_chunk_bounds(ch);
    ch.has_anim = has_anim;
    if (!ch.built) c.built_count++;
    ch.built = true;
    ch.dirty = false;
    c.builds++;
}

// Rebuilds ONLY the animated layer of a split chunk (e.g., when animated frames change textures or mesh topology)
// without touching the static VB/IB at all.
void rebuild_anim_layer(Cache& c, const Tilemap& tm, Cache::Chunk& ch) {
    static std::vector<uint16_t> prev_idx;
    prev_idx.swap(ch.anim_idx);
    ch.anim_vb_bytes.clear();
    ch.anim_idx.clear();
    ch.anim_runs.clear();
    ch.anim_slots.clear();
    ch.unique_anims.clear();
    ch.has_shifted_anim = false;
    ch.active_snapshot = -1;
    ch.anim_vert_count = 0;
    ch.anim_all_white = true;
    ch.anim_empty = true;

    static std::vector<ResolvedTile> anim_resolved;
    static std::vector<Cache::AnimSlot> null_anim_slots;
    anim_resolved.clear();
    null_anim_slots.clear();
    anim_resolved.reserve(ch.anim_cells.size());

    bool have_rel = ch.has_static_rel;
    float rel_min_x = ch.static_rel_min_x, rel_max_x = ch.static_rel_max_x;
    float rel_min_y = ch.static_rel_min_y, rel_max_y = ch.static_rel_max_y;

    for (const Vector3Int& pos : ch.anim_cells) {
        const uint32_t tile_idx = tm.index.find(Tilemap::key(pos));
        if (tile_idx == Tilemap::kNone) continue;
        const Tilemap::Tile& t = tm.tiles[tile_idx];
        if (t.anim == Tilemap::kNone) continue;
        int32_t af = -1;
        uint16_t uslot = 0xffffu;
        if (t.anim_time_shift != 0.0f) {
            ch.has_shifted_anim = true;
            af = tm.current_frame(t);
        } else {
            uslot = register_chunk_unique_anim(tm, ch, t.anim, af);
        }
        Sprite* sp = (af >= 0 && t.anim < tm.anims.size()) ? tm.anims[t.anim].sprites[size_t(af)] : nullptr;
        if (!sp || sp->is_destroyed() || sp->positions.empty() || sp->indices.empty()) {
            Cache::AnimSlot slot;
            slot.pos = t.pos;
            slot.tile_idx = tile_idx;
            slot.frame = af;
            slot.unique_slot = uslot;
            slot.patchable = false;
            null_anim_slots.push_back(slot);
            continue;
        }
        ResolvedTile r;
        r.tile_idx = tile_idx;
        r.tile = &t;
        r.sprite = sp;
        r.tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
        r.alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
        r.sec_key = has_live_secondary_textures(sp) ? sp : nullptr;
        r.anim_frame = af;
        r.unique_slot = uslot;
        r.color = mul(t.color < tm.colors.size() ? tm.colors[t.color] : Color{1, 1, 1, 1}, tm.color);
        const bool tm_id = (t.matrix >= tm.matrices.size()) || tm.matrices[t.matrix].is_identity();
        r.identity_mat = c.orientation_identity && tm_id;
        if (!r.identity_mat) {
            if (c.orientation_identity) r.mat = tm.matrices[t.matrix];
            else if (tm_id) r.mat = c.orientation;
            else r.mat = c.orientation * tm.matrices[t.matrix];
        }
        float lx, hx, ly, hy;
        tile_rel_xy_bounds(sp, r.identity_mat, r.mat, lx, hx, ly, hy);
        if (!have_rel) {
            rel_min_x = lx; rel_max_x = hx; rel_min_y = ly; rel_max_y = hy;
            have_rel = true;
        } else {
            rel_min_x = std::min(rel_min_x, lx); rel_max_x = std::max(rel_max_x, hx);
            rel_min_y = std::min(rel_min_y, ly); rel_max_y = std::max(rel_max_y, hy);
        }
        anim_resolved.push_back(r);
    }

    ch.rel_min_x = rel_min_x;
    ch.rel_max_x = rel_max_x;
    ch.rel_min_y = rel_min_y;
    ch.rel_max_y = rel_max_y;

    if (!anim_resolved.empty()) {
        emit_tile_layer(c, anim_resolved, true, ch.anim_vb_bytes, ch.anim_idx, ch.anim_runs, ch.anim_vert_count,
                        ch.anim_all_white, ch.anim_lo, ch.anim_hi, ch.anim_empty, &ch.anim_slots);
    }
    for (const Cache::AnimSlot& ns : null_anim_slots) ch.anim_slots.push_back(ns);

    if (ch.anim_empty) {
        ch.anim_vb.reset();
        ch.anim_ib.reset();
        ch.anim_gpu_dirty = false;
        ch.anim_ib_dirty = true;
    } else {
        const bool same_ib = ch.anim_ib && ch.anim_idx == prev_idx;
        ch.anim_ib_dirty = !same_ib;
        ch.anim_gpu_dirty = true;
    }
    ch.anim_staging_lo = ch.anim_lo;
    ch.anim_staging_hi = ch.anim_hi;
    ch.anim_staging_empty = ch.anim_empty;
    combine_chunk_bounds(ch);
    c.builds++;
    c.anim_rebuilds++;
}

enum class AnimUpdate { Unchanged, Patched, RebuildAnim, NeedsRebuild };

// Checks animated tiles in a built chunk:
// - Fast O(unique_anims) exit when no cell carries a custom time shift and no animation changed frame.
// - O(1) GPU snapshot cache hit when the chunk's animation frame tuple was already built & uploaded.
// - Patches only the animated VB in place when frames change on compatible quads with the same texture.
// - Rebuilds only the animated layer (RebuildAnim) on a split chunk when textures/meshes change while
//   remaining non-overlapping, leaving the static VB/IB untouched.
// - Falls back to NeedsRebuild only if an animated frame grows enough to overlap neighboring cells.
AnimUpdate update_animated_chunk(Cache& c, const Tilemap& tm, Cache::Chunk& ch) {
    if (ch.anim_slots.empty()) return AnimUpdate::Unchanged;

    const bool use_fast_anim = !ch.has_shifted_anim && !ch.unique_anims.empty();
    static std::vector<int32_t> cur_frames;
    if (use_fast_anim) {
        const size_t n = ch.unique_anims.size();
        cur_frames.resize(n);
        bool any_u_changed = false;
        for (size_t i = 0; i < n; i++) {
            const int32_t f = tm.current_frame_for_anim(ch.unique_anims[i].anim_idx, 0.0f);
            cur_frames[i] = f;
            if (f != ch.unique_anims[i].frame) any_u_changed = true;
        }
        if (!any_u_changed) return AnimUpdate::Unchanged;

        // Check cached animated-layer GPU snapshots before touching CPU vertices or uploading buffers.
        if (tilemap_anim_cache_enabled()) {
            for (size_t i = 0; i < ch.anim_snapshots.size(); i++) {
                Cache::AnimSnapshot& snap = ch.anim_snapshots[i];
                if (snap.frames == cur_frames) {
                    snap.last_use_seq = ++g_snapshot_use_seq;
                    ch.active_snapshot = int(i);
                    ch.anim_lo = snap.lo;
                    ch.anim_hi = snap.hi;
                    ch.anim_empty = snap.empty;
                    combine_chunk_bounds(ch);
                    for (size_t u = 0; u < n; u++) ch.unique_anims[u].frame = cur_frames[u];
                    return AnimUpdate::Unchanged;
                }
            }
        }
    }

    const bool was_snapshot = (ch.active_snapshot >= 0);
    ch.active_snapshot = -1;

    auto slot_frame = [&](const Cache::AnimSlot& s, const Tilemap::Tile& t) -> int32_t {
        if (use_fast_anim && s.unique_slot < cur_frames.size()) return cur_frames[s.unique_slot];
        return tm.current_frame(t);
    };

    bool any_changed = false;
    bool needs_anim_rebuild = false;
    bool have_rel = ch.has_static_rel;
    float rel_min_x = ch.static_rel_min_x, rel_max_x = ch.static_rel_max_x;
    float rel_min_y = ch.static_rel_min_y, rel_max_y = ch.static_rel_max_y;

    for (Cache::AnimSlot& s : ch.anim_slots) {
        const Tilemap::Tile* t = resolve_anim_tile(tm, s);
        if (!t || t->anim == Tilemap::kNone) return AnimUpdate::NeedsRebuild;
        const int32_t f = slot_frame(s, *t);
        const bool changed = (f != s.frame);
        if (changed) any_changed = true;

        Sprite* sp = (f >= 0 && t->anim < tm.anims.size()) ? tm.anims[t->anim].sprites[size_t(f)] : nullptr;
        const bool valid_sp = sp && !sp->is_destroyed() && !sp->positions.empty() && !sp->indices.empty();

        if ((ch.split || ch.bucketed) && valid_sp) {
            const bool tm_id = (t->matrix >= tm.matrices.size()) || tm.matrices[t->matrix].is_identity();
            const bool id_mat = c.orientation_identity && tm_id;
            Matrix4 mat;
            if (!id_mat) {
                if (c.orientation_identity) mat = tm.matrices[t->matrix];
                else if (tm_id) mat = c.orientation;
                else mat = c.orientation * tm.matrices[t->matrix];
            }
            float lx, hx, ly, hy;
            tile_rel_xy_bounds(sp, id_mat, mat, lx, hx, ly, hy);
            if (!have_rel) {
                rel_min_x = lx; rel_max_x = hx; rel_min_y = ly; rel_max_y = hy;
                have_rel = true;
            } else {
                rel_min_x = std::min(rel_min_x, lx); rel_max_x = std::max(rel_max_x, hx);
                rel_min_y = std::min(rel_min_y, ly); rel_max_y = std::max(rel_max_y, hy);
            }
            if (!cell_non_overlapping(c, rel_min_x, rel_max_x, rel_min_y, rel_max_y))
                return AnimUpdate::NeedsRebuild;
        }

        if (!changed) continue;
        if (!valid_sp || !s.patchable || !is_standard_quad(sp) || !same_secondary_textures(s.sec_sprite, sp)) {
            if (ch.split) {
                needs_anim_rebuild = true;
                continue;
            }
            return AnimUpdate::NeedsRebuild;
        }
        Texture2D* tex = (sp->texture && !sp->texture->is_destroyed()) ? sp->texture : nullptr;
        Texture2D* alpha = (sp->alpha_texture && !sp->alpha_texture->is_destroyed()) ? sp->alpha_texture : nullptr;
        if (tex != s.tex || alpha != s.alpha) {
            if (ch.split) {
                needs_anim_rebuild = true;
                continue;
            }
            return AnimUpdate::NeedsRebuild;
        }
    }
    if (!any_changed) {
        if (was_snapshot) {
            ch.anim_lo = ch.anim_staging_lo;
            ch.anim_hi = ch.anim_staging_hi;
            ch.anim_empty = ch.anim_staging_empty;
            combine_chunk_bounds(ch);
            if (use_fast_anim) {
                for (size_t u = 0; u < ch.unique_anims.size(); u++) ch.unique_anims[u].frame = cur_frames[u];
                if (device()) store_active_snapshot(ch);
            }
        }
        return AnimUpdate::Unchanged;
    }
    if (needs_anim_rebuild) return AnimUpdate::RebuildAnim;

    const size_t vstride = ch.anim_all_white ? sizeof(TileVertex) : sizeof(TileVertexCol);
    if (ch.anim_vb_bytes.size() < size_t(ch.anim_vert_count) * vstride)
        return ch.split ? AnimUpdate::RebuildAnim : AnimUpdate::NeedsRebuild;

    ch.anim_lo = ch.anim_staging_lo;
    ch.anim_hi = ch.anim_staging_hi;
    ch.anim_empty = ch.anim_staging_empty;

    for (Cache::AnimSlot& s : ch.anim_slots) {
        const Tilemap::Tile* t = resolve_anim_tile(tm, s);
        if (!t) return AnimUpdate::NeedsRebuild;
        const int32_t f = slot_frame(s, *t);
        if (f == s.frame) continue;
        Sprite* sp = tm.anims[t->anim].sprites[size_t(f)];
        const Vector3 center = cell_center(c.geometry, c.anchor, t->pos);
        const bool tm_id = (t->matrix >= tm.matrices.size()) || tm.matrices[t->matrix].is_identity();
        const bool id_mat = c.orientation_identity && tm_id;
        Matrix4 mat;
        if (!id_mat) {
            if (c.orientation_identity) mat = tm.matrices[t->matrix];
            else if (tm_id) mat = c.orientation;
            else mat = c.orientation * tm.matrices[t->matrix];
        }
        uint8_t* dst = ch.anim_vb_bytes.data() + size_t(s.first_vert) * vstride;
        const size_t uvn = sp->uvs.size();
        for (size_t i = 0; i < 4; i++, dst += vstride) {
            const Vector3 p = id_mat ? add(sp->positions[i], center) : add(mat.point(sp->positions[i]), center);
            const Vector2 uv = i < uvn ? sp->uvs[i] : Vector2{0, 0};
            const float head[5] = {p.x, p.y, p.z, uv.x, uv.y};
            std::memcpy(dst, head, sizeof head);
            if (ch.anim_empty) {
                ch.anim_lo = ch.anim_hi = p;
                ch.anim_empty = false;
            } else {
                ch.anim_lo = {std::min(ch.anim_lo.x, p.x), std::min(ch.anim_lo.y, p.y), std::min(ch.anim_lo.z, p.z)};
                ch.anim_hi = {std::max(ch.anim_hi.x, p.x), std::max(ch.anim_hi.y, p.y), std::max(ch.anim_hi.z, p.z)};
            }
        }
        s.frame = f;
    }
    if (ch.split && have_rel) {
        ch.rel_min_x = rel_min_x;
        ch.rel_max_x = rel_max_x;
        ch.rel_min_y = rel_min_y;
        ch.rel_max_y = rel_max_y;
    }
    ch.anim_staging_lo = ch.anim_lo;
    ch.anim_staging_hi = ch.anim_hi;
    ch.anim_staging_empty = ch.anim_empty;
    combine_chunk_bounds(ch);
    if (use_fast_anim) {
        for (size_t u = 0; u < ch.unique_anims.size(); u++) ch.unique_anims[u].frame = cur_frames[u];
    }
    ch.anim_gpu_dirty = true;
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
                             c.anchor.z == anchor.z && c.orientation.bit_equals(tm.orientation_matrix) &&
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
        c.orientation_identity = tm.orientation_matrix.is_identity();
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
                ch.cell_bounds_valid = false;
            } else if (!want && at != ch.cells.end()) {
                ch.cells.erase(at);
                ch.cell_bounds_valid = false;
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

// A chunk's local bounds: its geometry's, or (not built, stale, or animated) its cell centers grown by the sprites'
// all-frames reach so animated tiles whose later frames are wider than frame 0 are not culled prematurely.
bool chunk_bounds(const Cache& c, const Cache::Chunk& ch, Vector3& lo, Vector3& hi) {
    if (ch.cells.empty()) return false;
    if (ch.built && !ch.dirty && !ch.has_anim) {
        if (ch.empty) return false;
        lo = ch.lo;
        hi = ch.hi;
        return true;
    }
    if (!ch.cell_bounds_valid) {
        bool any = false;
        Vector3 clo{0, 0, 0}, chi{0, 0, 0};
        for (const Vector3Int& p : ch.cells) {
            const Vector3 q = cell_center(c.geometry, c.anchor, p);
            if (!any) {
                clo = chi = q;
                any = true;
            } else {
                clo = {std::min(clo.x, q.x), std::min(clo.y, q.y), std::min(clo.z, q.z)};
                chi = {std::max(chi.x, q.x), std::max(chi.y, q.y), std::max(chi.z, q.z)};
            }
        }
        ch.cell_lo = clo;
        ch.cell_hi = chi;
        ch.cell_bounds_valid = true;
    }
    lo = {ch.cell_lo.x - c.margin, ch.cell_lo.y - c.margin, ch.cell_lo.z - c.margin};
    hi = {ch.cell_hi.x + c.margin, ch.cell_hi.y + c.margin, ch.cell_hi.z + c.margin};
    return true;
}

// Gribb-Hartmann 6-plane frustum extracted once from an OpenGL-style local-to-clip matrix ([-w, w]).
// Tests local-space AABBs via p-vertex dot products with zero divisions and conservative NaN handling.
struct TilemapFrustum {
    struct Plane {
        float a, b, c, d;
    };
    Plane planes[6];
    bool valid = false;

    static TilemapFrustum from_local_to_clip(const Matrix4& m) {
        TilemapFrustum f;
        const float r0[4] = {m.at(0, 0), m.at(0, 1), m.at(0, 2), m.at(0, 3)};
        const float r1[4] = {m.at(1, 0), m.at(1, 1), m.at(1, 2), m.at(1, 3)};
        const float r2[4] = {m.at(2, 0), m.at(2, 1), m.at(2, 2), m.at(2, 3)};
        const float r3[4] = {m.at(3, 0), m.at(3, 1), m.at(3, 2), m.at(3, 3)};
        // Left, Right, Bottom, Top, Near, Far (X/Y first: 2D tilemaps reject mainly on X/Y).
        f.planes[0] = {r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]};
        f.planes[1] = {r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]};
        f.planes[2] = {r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]};
        f.planes[3] = {r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]};
        f.planes[4] = {r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]};
        f.planes[5] = {r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]};
        f.valid = true;
        for (const Plane& p : f.planes) {
            if (!std::isfinite(p.a) || !std::isfinite(p.b) || !std::isfinite(p.c) || !std::isfinite(p.d)) {
                f.valid = false;
                break;
            }
        }
        return f;
    }

    bool box_visible(const Vector3& lo, const Vector3& hi) const {
        if (!valid) return true;
        for (const Plane& p : planes) {
            const float px = (p.a >= 0.0f) ? hi.x : lo.x;
            const float py = (p.b >= 0.0f) ? hi.y : lo.y;
            const float pz = (p.c >= 0.0f) ? hi.z : lo.z;
            if (p.a * px + p.b * py + p.c * pz + p.d < 0.0f) return false;
        }
        return true;
    }
};

// Total GPU + CPU staging byte budget for tilemap chunk prewarm and residency.
constexpr size_t kPrewarmChunkByteBudget = size_t(16) << 20;

size_t chunk_resident_bytes(const Cache::Chunk& ch) {
    const size_t gpu_bytes = ch.static_vb_bytes.size() + ch.static_idx.size() * sizeof(uint16_t) +
                             ch.anim_vb_bytes.size() + ch.anim_idx.size() * sizeof(uint16_t);
    return gpu_bytes * 2 + ch.snapshot_gpu_bytes;  // GPU buffer + CPU staging copy + cached anim snapshots
}

// Gives back the geometry of chunks out of view for more than maxFrameAge frames, least recently used first, while
// more than maxChunkCount chunks are built. Once a frame.
void evict(TilemapRenderer* r, int frame) {
    Cache& c = *r->cache;
    if (c.evicted_frame == frame) return;
    c.evicted_frame = frame;
    if (c.prewarmed) {
        size_t resident = 0;
        for (const Cache::Chunk& ch : c.chunks)
            if (ch.built) resident += chunk_resident_bytes(ch);
        if (resident <= kPrewarmChunkByteBudget) return;
        c.prewarmed = false;
    }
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

bool upload_chunk_gpu(Cache& c, Cache::Chunk& ch) {
    gfx::Device* dev = device();
    if (!dev) return false;
    bool ok = false;
    if (!ch.static_empty) {
        if (ch.static_gpu_dirty || !ch.static_vb || !ch.static_ib) {
            if (!ch.static_vb_bytes.empty() && !ch.static_idx.empty()) {
                ch.static_vb = dev->create_buffer(gfx::BufferKind::Vertex, ch.static_vb_bytes.size(),
                                                  ch.static_vb_bytes.data(), gfx::BufferUsage::Static);
                ch.static_ib = dev->create_buffer(gfx::BufferKind::Index, ch.static_idx.size() * sizeof(uint16_t),
                                                  ch.static_idx.data(), gfx::BufferUsage::Static);
                if (ch.static_vb && ch.static_ib) {
                    ch.static_gpu_dirty = false;
                    c.static_uploads++;
                    // Static layer lives in GPU buffers until edited or evicted; drop CPU staging copies to save RAM.
                    std::vector<uint8_t>().swap(ch.static_vb_bytes);
                    std::vector<uint16_t>().swap(ch.static_idx);
                } else {
                    ch.static_vb.reset();
                    ch.static_ib.reset();
                }
            }
        }
        if (ch.static_vb && ch.static_ib) ok = true;
    }
    if (tilemap_anim_cache_enabled() && ch.active_snapshot >= 0) {
        const Cache::AnimSnapshot& snap = ch.anim_snapshots[size_t(ch.active_snapshot)];
        if (!snap.empty && snap.vb && snap.ib) ok = true;
    } else if (!ch.anim_empty) {
        if (ch.anim_gpu_dirty || !ch.anim_vb || !ch.anim_ib) {
            if (!ch.anim_vb_bytes.empty() && !ch.anim_idx.empty()) {
                const size_t ib_bytes = ch.anim_idx.size() * sizeof(uint16_t);
                const size_t need_bytes = ch.anim_vb_bytes.size() + ((ch.anim_ib_dirty || !ch.anim_ib) ? ib_bytes : 0);
                if (snapshot_eligible(ch) && need_bytes <= snapshot_gpu_budget()) {
                    std::shared_ptr<gfx::Buffer> new_vb = dev->create_buffer(
                        gfx::BufferKind::Vertex, ch.anim_vb_bytes.size(), ch.anim_vb_bytes.data(),
                        gfx::BufferUsage::Static);
                    std::shared_ptr<gfx::Buffer> new_ib =
                        (!ch.anim_ib_dirty && ch.anim_ib)
                            ? ch.anim_ib
                            : std::shared_ptr<gfx::Buffer>(dev->create_buffer(
                                  gfx::BufferKind::Index, ib_bytes, ch.anim_idx.data(), gfx::BufferUsage::Static));
                    if (new_vb && new_ib) {
                        ch.anim_vb = std::move(new_vb);
                        ch.anim_ib = std::move(new_ib);
                        ch.anim_gpu_dirty = false;
                        ch.anim_ib_dirty = false;
                        c.anim_uploads++;
                        store_active_snapshot(ch);
                    }
                } else {
                    bool uploaded = false;
                    if (!ch.anim_ib_dirty && ch.anim_vb && ch.anim_ib &&
                        ch.anim_vb->usage == gfx::BufferUsage::Dynamic &&
                        ch.anim_vb->size >= ch.anim_vb_bytes.size() && ch.anim_vb.use_count() == 1) {
                        // Use write_buffer (persistent across frames) rather than update_buffer (single-frame transient on GXM).
                        if (dev->write_buffer(ch.anim_vb.get(), 0, ch.anim_vb_bytes.data(), ch.anim_vb_bytes.size())) {
                            ch.anim_gpu_dirty = false;
                            c.anim_uploads++;
                            uploaded = true;
                        }
                    }
                    if (!uploaded) {
                        ch.anim_vb = dev->create_buffer(gfx::BufferKind::Vertex, ch.anim_vb_bytes.size(),
                                                        ch.anim_vb_bytes.data(), gfx::BufferUsage::Dynamic);
                        if (ch.anim_ib_dirty || !ch.anim_ib) {
                            ch.anim_ib = dev->create_buffer(gfx::BufferKind::Index, ib_bytes, ch.anim_idx.data(),
                                                            gfx::BufferUsage::Static);
                        }
                        if (ch.anim_vb && ch.anim_ib) {
                            ch.anim_gpu_dirty = false;
                            ch.anim_ib_dirty = false;
                            c.anim_uploads++;
                        } else {
                            ch.anim_vb.reset();
                            ch.anim_ib.reset();
                        }
                    }
                }
            }
        }
        if (ch.anim_vb && ch.anim_ib) ok = true;
    }
    return ok;
}

void submit_chunk_run(const TilemapRenderer* r, Material* mat, const Matrix4& world, gfx::Buffer* vb, gfx::Buffer* ib,
                      bool all_white, const Cache::Run& run) {
    if (run.index_count == 0 || run.vertex_count == 0 || !vb || !ib) return;

    const uint32_t stride = uint32_t(all_white ? sizeof(TileVertex) : sizeof(TileVertexCol));
    gfx::VertexAttrib attribs[3];
    attribs[0] = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    attribs[1] = {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12};
    int attrib_count = 2;
    if (!all_white) {
        attribs[2] = {gfx::Semantic::Color, 0, gfx::AttribFormat::Float32, 4, 0, 20};
        attrib_count = 3;
    }
    gfx::DrawCall call;
    call.streams[0] = {vb, stride, uint32_t(size_t(run.first_vertex) * stride)};
    call.stream_count = 1;
    call.attribs = attribs;
    call.attrib_count = attrib_count;
    call.index_buffer = ib;
    call.index32 = false;
    call.first_index = run.first_index;
    call.index_count = run.index_count;
    call.topology = gfx::Topology::Triangles;

    if (tilemap_anim_cache_enabled() && !r->property_block_if_any() && !run.alpha &&
        !has_live_secondary_textures(run.sprite)) {
        Texture* main_tex = run.texture ? static_cast<Texture*>(run.texture) : static_cast<Texture*>(white_texture());
        submit_plain_sprite_draw(mat, main_tex, world, call);
        return;
    }

    static PropertySheet overrides;
    fill_run_overrides(r, run, overrides);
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
            clear_chunk_snapshots(ch);
            build_chunk(c, *tm, ch);
            if (ch.anim_empty && ch.has_anim && device()) store_active_snapshot(ch);
        } else {
            const AnimUpdate au = update_animated_chunk(c, *tm, ch);
            if (au == AnimUpdate::RebuildAnim) {
                rebuild_anim_layer(c, *tm, ch);
                if (ch.anim_empty && ch.has_anim && device()) store_active_snapshot(ch);
            } else if (au == AnimUpdate::NeedsRebuild) {
                build_chunk(c, *tm, ch);
                if (ch.anim_empty && ch.has_anim && device()) store_active_snapshot(ch);
            }
        }
        return !ch.empty;
    };
    if (c.last_view_valid && c.last_view_frame == frame && c.last_view_l2c.bit_equals(local_to_clip)) {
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
    const TilemapFrustum frustum = TilemapFrustum::from_local_to_clip(local_to_clip);
    for (uint32_t i : c.order) {
        Cache::Chunk& ch = c.chunks[i];
        Vector3 lo, hi;
        if (!chunk_bounds(c, ch, lo, hi) || !frustum.box_visible(lo, hi)) continue;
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
    s.static_uploads = r->cache->static_uploads;
    s.anim_uploads = r->cache->anim_uploads;
    s.anim_rebuilds = r->cache->anim_rebuilds;
    for (const Cache::Chunk& ch : r->cache->chunks) {
        s.anim_snapshots += ch.anim_snapshots.size();
        s.anim_snapshot_bytes += ch.snapshot_gpu_bytes;
    }
    return s;
}

void set_tilemap_anim_cache_for_test(int state) { g_tilemap_anim_cache_override = state; }
void set_tilemap_anim_cache_budget_for_test(size_t max_bytes) { g_tilemap_anim_cache_budget_override = max_bytes; }

TilemapMemoryStats tilemap_memory_stats() {
    TilemapMemoryStats ms;
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (!r || r->is_destroyed() || !r->cache) continue;
        ms.renderers++;
        if (r->cache->prewarmed) ms.prewarmed_renderers++;
        for (const Cache::Chunk& ch : r->cache->chunks) {
            if (ch.built) ms.built_chunks++;
            if (ch.static_vb || ch.static_ib || ch.anim_vb || ch.anim_ib || ch.snapshot_gpu_bytes > 0) ms.gpu_chunks++;
            if (ch.static_vb) ms.static_gpu_bytes += ch.static_vb->size;
            if (ch.static_ib) ms.static_gpu_bytes += ch.static_ib->size;
            if (ch.anim_vb) ms.anim_gpu_bytes += ch.anim_vb->size;
            if (ch.anim_ib) ms.anim_gpu_bytes += ch.anim_ib->size;
            ms.anim_gpu_bytes += ch.snapshot_gpu_bytes;
            ms.cpu_staging_bytes += ch.static_vb_bytes.size() + ch.static_idx.size() * sizeof(uint16_t) +
                                    ch.anim_vb_bytes.size() + ch.anim_idx.size() * sizeof(uint16_t);
        }
    }
    return ms;
}

namespace {

void prewarm_sprite_textures(const Sprite* sp, std::unordered_set<Texture2D*>& seen, size_t& uploaded) {
    if (!sp || sp->is_destroyed()) return;
    gfx::Device* dev = device();
    if (!dev) return;
    ensure_prewarm_reclaim_installed();
    auto warm_tex = [&](Texture2D* tex) {
        if (!tex || tex->is_destroyed() || tex->pack_source >= 0) return;
        if (!seen.insert(tex).second) return;
        if (tex->dirty || (tex->source && !tex->source_loaded)) {
            int w = 0, h = 0;
            tex->sampled_size(w, h);
            gfx::TextureDesc est_desc;
            est_desc.width = std::max(1, w);
            est_desc.height = std::max(1, h);
            est_desc.format = tex->stored_width > 0 ? tex->pixel_format : fmt::to_device(tex->graphics_format);
            if (est_desc.format == gfx::Format::Unknown) est_desc.format = gfx::Format::RGBA8;
            const size_t est_bytes = (w > 0 && h > 0) ? dev->texture_memory_for(est_desc) : 0;
            if (!dev->can_prewarm_textures(est_bytes, false)) return;
            const bool had_tex = (tex->tex != nullptr) && !tex->dirty;
            const auto prev_origin = tex->upload_origin;
            if (!had_tex) tex->upload_origin = Texture2D::UploadOrigin::TilemapPrewarm;
            if (tex->prewarm_gpu() && !had_tex) {
                uploaded++;
            } else if (!had_tex) {
                tex->upload_origin = prev_origin;
            }
        }
    };
    warm_tex(sp->texture);
    warm_tex(sp->alpha_texture);
    for (const Sprite::SecondaryTexture& st : sp->secondary_textures) warm_tex(st.texture);
}

void prewarm_one_tilemap(TilemapRenderer* r, int frame, size_t byte_budget, size_t& bytes_used,
                         std::unordered_set<Texture2D*>& seen_tex, size_t& renderers_warmed, size_t& chunks_built,
                         size_t& anim_chunks, size_t& split_chunks, size_t& static_verts, size_t& anim_verts,
                         size_t& tex_uploaded) {
    if (!r || r->is_destroyed() || !r->enabled) return;
    if (!r->game_object || r->game_object->is_destroyed() || r->game_object->persistent_asset ||
        !r->game_object->active_in_hierarchy())
        return;
    Tilemap* tm = r->tilemap();
    if (!tm || tm->tiles.empty()) return;

    // Resolve and upload all static and animated-frame sprite textures up front.
    if (device()) {
        for (const Sprite* sp : tm->sprites) prewarm_sprite_textures(sp, seen_tex, tex_uploaded);
        for (const Tilemap::Anim& a : tm->anims) {
            for (const Sprite* sp : a.sprites) prewarm_sprite_textures(sp, seen_tex, tex_uploaded);
        }
    }

    if (r->mode == 1) return;  // Individual mode has no chunk VBs

    // Estimate worst-case GPU + CPU staging bytes for quad tiles; if over budget, keep lazy upload + eviction.
    const size_t est_bytes = tm->tiles.size() * (4 * sizeof(TileVertexCol) + 6 * sizeof(uint16_t)) * 2;
    if (bytes_used >= byte_budget || est_bytes > byte_budget - bytes_used) {
        if (r->cache) r->cache->prewarmed = false;
        return;
    }

    refresh_structure(r, *tm, frame);
    Cache& c = *r->cache;
    bool touched = false;
    bool over_budget = false;
    size_t renderer_bytes = 0;
    for (Cache::Chunk& ch : c.chunks) {
        if (!ch.built || ch.dirty) {
            build_chunk(c, *tm, ch);
            chunks_built++;
            if (ch.has_anim) anim_chunks++;
            if (ch.split) split_chunks++;
            static_verts += ch.static_vert_count;
            anim_verts += ch.anim_vert_count;
            touched = true;
        }
        renderer_bytes += chunk_resident_bytes(ch);
        if (bytes_used + renderer_bytes > byte_budget) {
            over_budget = true;
            break;
        }
        if (!ch.empty && device()) {
            const bool need_static = !ch.static_empty && (ch.static_gpu_dirty || !ch.static_vb || !ch.static_ib);
            const bool need_anim = !ch.anim_empty && (ch.anim_gpu_dirty || !ch.anim_vb || !ch.anim_ib);
            if (need_static || need_anim) {
                upload_chunk_gpu(c, ch);
                touched = true;
            }
        }
        ch.last_used = frame;
    }
    bytes_used += renderer_bytes;
    c.prewarmed = !over_budget;
    if (touched) renderers_warmed++;
}

}  // namespace

void prewarm_tilemap(TilemapRenderer* r, size_t byte_budget) {
    std::unordered_set<Texture2D*> seen;
    size_t bytes_used = 0, rw = 0, cb = 0, ac = 0, sc = 0, sv = 0, av = 0, tu = 0;
    prewarm_one_tilemap(r, frame_number(), byte_budget, bytes_used, seen, rw, cb, ac, sc, sv, av, tu);
}

void prewarm_scene_tilemaps() {
    const double t0 = platform::now();
    const int frame = frame_number();
    std::unordered_set<Texture2D*> seen;
    size_t bytes_used = 0, renderers_warmed = 0, chunks_built = 0, anim_chunks = 0, split_chunks = 0;
    size_t static_verts = 0, anim_verts = 0, tex_uploaded = 0;
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        prewarm_one_tilemap(static_cast<TilemapRenderer*>(o), frame, kPrewarmChunkByteBudget, bytes_used, seen,
                            renderers_warmed, chunks_built, anim_chunks, split_chunks, static_verts, anim_verts,
                            tex_uploaded);
    }
    if (renderers_warmed > 0 || tex_uploaded > 0) {
        RLOG("tilemap",
             "prewarm: %zu renderer(s), %zu chunk(s) built (%zu animated, %zu split; %zu static + %zu anim verts), "
             "%zu texture(s) uploaded in %.1f ms",
             renderers_warmed, chunks_built, anim_chunks, split_chunks, static_verts, anim_verts, tex_uploaded,
             (platform::now() - t0) * 1000.0);
    }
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
    if (!mat || !material_has_drawable_pass(mat, true)) return;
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
    const bool use_cache = tilemap_anim_cache_enabled();
    for (uint32_t i : c.visible) {
        Cache::Chunk& ch = c.chunks[i];
        if (!upload_chunk_gpu(c, ch)) continue;
        for (const auto& run : ch.static_runs)
            submit_chunk_run(r, mat, world, ch.static_vb.get(), ch.static_ib.get(), ch.static_all_white, run);
        if (use_cache && ch.active_snapshot >= 0) {
            const Cache::AnimSnapshot& snap = ch.anim_snapshots[size_t(ch.active_snapshot)];
            if (!snap.empty && snap.vb && snap.ib) {
                for (const auto& run : snap.runs)
                    submit_chunk_run(r, mat, world, snap.vb.get(), snap.ib.get(), snap.all_white, run);
            }
        } else {
            for (const auto& run : ch.anim_runs)
                submit_chunk_run(r, mat, world, ch.anim_vb.get(), ch.anim_ib.get(), ch.anim_all_white, run);
        }
    }
}

void invalidate_tilemap_geometry() {
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (r->cache) {
            for (Cache::Chunk& ch : r->cache->chunks) free_geometry(*r->cache, ch);
            r->cache->version = 0;
            r->cache->tilemap = nullptr;  // the next look rebuilds the chunk lists too
            r->cache->prewarmed = false;
            r->cache->last_view_valid = false;
        }
    }
}

void forget_sprites_in_tilemaps(const std::vector<const Sprite*>& sorted) {
    if (sorted.empty()) return;
    auto gone = [&sorted](const Sprite* sp) { return sp && std::binary_search(sorted.begin(), sorted.end(), sp); };
    for (Object* o : objects_of_class_raw(ClassID::Tilemap)) {
        auto* tm = static_cast<Tilemap*>(o);
        bool hit = false;
        for (Sprite*& sp : tm->sprites)
            if (gone(sp)) sp = nullptr, hit = true;
        for (auto& a : tm->anims)
            for (Sprite*& sp : a.sprites)
                if (gone(sp)) sp = nullptr, hit = true;
        if (hit) tm->touch_all();
    }
    // Chunk runs keep the sprite (for its secondary textures) and its textures: drop them all.
    invalidate_tilemap_geometry();
}

void invalidate_sprite_in_tilemaps(const Sprite* s) {
    if (!s) return;
    std::vector<const Tilemap*> affected;
    for (Object* o : objects_of_class_raw(ClassID::Tilemap)) {
        auto* tm = static_cast<Tilemap*>(o);
        bool hit = false;
        for (const Sprite* sp : tm->sprites) {
            if (sp == s) {
                hit = true;
                break;
            }
        }
        if (!hit) {
            for (const auto& a : tm->anims) {
                for (const Sprite* sp : a.sprites) {
                    if (sp == s) {
                        hit = true;
                        break;
                    }
                }
                if (hit) break;
            }
        }
        if (hit) {
            tm->touch_all();
            affected.push_back(tm);
        }
    }
    if (affected.empty()) return;
    for (Object* o : objects_of_class_raw(ClassID::TilemapRenderer)) {
        auto* r = static_cast<TilemapRenderer*>(o);
        if (!r->cache) continue;
        const Tilemap* cur = r->tilemap();
        const Tilemap* cached = r->cache->tilemap;
        const bool match =
            (cur && std::find(affected.begin(), affected.end(), cur) != affected.end()) ||
            (cached && std::find(affected.begin(), affected.end(), cached) != affected.end());
        if (match) {
            for (Cache::Chunk& ch : r->cache->chunks) free_geometry(*r->cache, ch);
            r->cache->version = 0;
            r->cache->tilemap = nullptr;
            r->cache->prewarmed = false;
            r->cache->last_view_valid = false;
        }
    }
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
    for (const PPtrRef& r : d.sprites) tm->sprites.push_back(fast_object_cast<Sprite>(load_ref(r)));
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
            for (const u::PPtr& p : a.sprites) an.sprites.push_back(fast_object_cast<Sprite>(assets::load(h.file, p)));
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
    for (const u::PPtr& p : d.materials) r->push_shared_material(fast_object_cast<Material>(assets::load(h.file, p)));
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
