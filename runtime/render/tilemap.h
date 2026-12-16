// Grid, Tilemap and TilemapRenderer: Unity's 2D tilemaps, loaded from their serialized state (the tiles a
// RuleTile, AnimatedTile or any other TileBase produced in the editor are stored resolved: sprite, color, matrix,
// flags and animation frames per cell) and drawn through the same transient sprite path as SpriteRenderer.
//
// Drawing: the renderer groups the cells into chunks of chunkSize cells. A chunk outside the camera's view is
// skipped before anything is built. A visible chunk's vertices are built in the tilemap's local space, in the
// renderer's sort order, split into runs of one texture, and kept until one of its cells changes (each edit marks
// only its own chunk) or, for a chunk drawn on screen, one of its animated tiles shows another frame. Chunks not
// drawn for maxFrameAge frames give their geometry back once more than maxChunkCount are built. A grid, anchor,
// orientation, color, chunk size or sort order change rebuilds everything. In Chunk mode the renderer is one item
// of its camera's sorted 2D list (sorting layer, order, distance); in Individual mode every visible tile is its own
// item, as a SpriteRenderer would be, emitted in sort order so tiles at the same depth keep it, and consecutive
// tiles of one renderer are drawn together.
#pragma once

#include <cstdint>
#include <vector>

#include "core/object.h"
#include "render/matrix.h"
#include "render/sprite.h"

namespace radical::render {

struct Vector3Int {
    int32_t x = 0, y = 0, z = 0;
};

// GridLayout.CellLayout and CellSwizzle.
enum class CellLayout : int32_t { Rectangle = 0, Hexagon = 1, Isometric = 2, IsometricZAsY = 3 };

class Grid final : public Behaviour {
public:
    Grid() : Behaviour(ClassID::Grid, DeferRegister{}) { register_object(); }
    ~Grid() override { begin_destroy(); }

    Vector3 cell_size{1, 1, 0};
    Vector3 cell_gap{0, 0, 0};
    int32_t cell_layout = 0;
    int32_t cell_swizzle = 0;
};

// The cell geometry a Tilemap or Grid uses (GridLayout): the Grid's, or Unity's defaults without one.
struct GridGeometry {
    Vector3 cell_size{1, 1, 0};
    Vector3 cell_gap{0, 0, 0};
    int32_t layout = 0;
    int32_t swizzle = 0;

    bool operator==(const GridGeometry& o) const;
    Vector3 cell_to_local_interpolated(const Vector3& cell) const;
    Vector3 local_to_cell_interpolated(const Vector3& local) const;
    Vector3Int local_to_cell(const Vector3& local) const;
};
Vector3 grid_swizzle(int32_t swizzle, const Vector3& v);
Vector3 grid_inverse_swizzle(int32_t swizzle, const Vector3& v);

class Tilemap final : public Behaviour {
public:
    Tilemap() : Behaviour(ClassID::Tilemap, DeferRegister{}) { register_object(); }
    ~Tilemap() override { begin_destroy(); }

    // One cell. Indices point into the tables below (Unity's own layout: the tables are shared by the cells).
    struct Tile {
        Vector3Int pos;
        uint32_t sprite = 0;  // into sprites; kNone for no sprite
        uint32_t matrix = 0;
        uint32_t color = 0;
        uint32_t asset = kNone;  // into assets
        uint32_t object_to_instantiate = kNone;
        uint32_t flags = 0;
        uint32_t anim = kNone;  // into anims
        float anim_time_shift = 0;  // seconds SetAnimationTime/SetAnimationFrame moved this cell's animation clock
    };
    struct Anim {
        std::vector<Sprite*> sprites;
        float speed = 1;
        float time_offset = 0;
        uint32_t flags = 0;  // TileAnimationFlags: LoopOnce 1, PauseAnimation 2, UpdatePhysics 4, UnscaledTime 8
    };
    static constexpr uint32_t kNone = 0xffffffffu;

    // Flat open-addressed cell key -> tiles index table (linear probing, backward-shift erase).
    // Uses kNone as the empty-slot sentinel so a whole tilemap's index is one contiguous allocation.
    struct CellIndex {
        struct Slot {
            uint64_t key = 0;
            uint32_t value = kNone;
        };
        std::vector<Slot> slots;
        size_t used = 0;

        static size_t hash(uint64_t k) {
            k ^= k >> 33;
            k *= 0xff51afd7ed558ccdull;
            k ^= k >> 33;
            k *= 0xc4ceb9fe1a85ec53ull;
            k ^= k >> 33;
            return size_t(k);
        }
        size_t mask() const { return slots.size() - 1; }
        bool empty() const { return used == 0; }
        size_t size() const { return used; }
        void clear() {
            slots.clear();
            used = 0;
        }
        void rehash(size_t cap) {
            std::vector<Slot> grown(cap);
            std::vector<Slot> old;
            old.swap(slots);
            slots.swap(grown);
            const size_t m = mask();
            for (const Slot& s : old) {
                if (s.value == kNone) continue;
                size_t i = hash(s.key) & m;
                while (slots[i].value != kNone) i = (i + 1) & m;
                slots[i] = s;
            }
        }
        void reserve(size_t count) {
            if (count == 0) return;
            const size_t need = (count * 10 + 6) / 7;  // load factor <= 0.7
            size_t cap = 16;
            while (cap < need) cap <<= 1;
            if (cap > slots.size()) rehash(cap);
        }
        uint32_t find(uint64_t k) const {
            if (slots.empty()) return kNone;
            const size_t m = mask();
            for (size_t i = hash(k) & m; slots[i].value != kNone; i = (i + 1) & m) {
                if (slots[i].key == k) return slots[i].value;
            }
            return kNone;
        }
        void insert_or_assign(uint64_t k, uint32_t v) {
            if (slots.empty() || (used + 1) * 10 > slots.size() * 7)
                rehash(slots.empty() ? 16 : slots.size() * 2);
            const size_t m = mask();
            size_t i = hash(k) & m;
            while (slots[i].value != kNone) {
                if (slots[i].key == k) {
                    slots[i].value = v;
                    return;
                }
                i = (i + 1) & m;
            }
            slots[i] = Slot{k, v};
            used++;
        }
        bool erase(uint64_t k) {
            if (slots.empty()) return false;
            const size_t m = mask();
            size_t i = hash(k) & m;
            while (slots[i].value != kNone && slots[i].key != k) i = (i + 1) & m;
            if (slots[i].value == kNone) return false;
            for (size_t j = (i + 1) & m; slots[j].value != kNone; j = (j + 1) & m) {
                const size_t home = hash(slots[j].key) & m;
                if (((j - home) & m) >= ((j - i) & m)) {
                    slots[i] = slots[j];
                    i = j;
                }
            }
            slots[i] = Slot{};
            used--;
            return true;
        }
    };

    std::vector<Tile> tiles;
    CellIndex index;  // cell key -> tiles index
    std::vector<Sprite*> sprites;
    std::vector<Matrix4> matrices;
    std::vector<Color> colors;
    // Tile assets and objects to instantiate by instance id: a runtime TileBase can be destroyed while cells
    // still name it, and then resolves to null.
    std::vector<int32_t> assets;
    std::vector<int32_t> objects_to_instantiate;
    std::vector<Anim> anims;

    float animation_frame_rate = 1;
    Color color{1, 1, 1, 1};
    Vector3Int origin;
    Vector3Int size;
    Vector3 tile_anchor{0.5f, 0.5f, 0};
    int32_t orientation = 0;
    Matrix4 orientation_matrix = Matrix4::identity();

    // Bumped by every change that alters what the tilemap draws. The cells changed since the renderer last looked
    // are in `dirty` (it rebuilds their chunks only); `all_dirty` asks for everything.
    uint64_t version = 1;
    std::vector<Vector3Int> dirty;
    bool all_dirty = true;

    // What a tile asset resolves a cell to (TileBase.GetTileData and GetTileAnimationData).
    struct CellData {
        Sprite* sprite = nullptr;
        Color color{1, 1, 1, 1};
        Matrix4 matrix = Matrix4::identity();
        uint32_t flags = 0;          // TileFlags
        bool animated = false;
        Anim anim;
    };

    static uint64_t key(const Vector3Int& p);
    const Tile* find(const Vector3Int& p) const;
    Tile* find(const Vector3Int& p);
    // Adds the cell if missing (no sprite, identity matrix, white).
    Tile& cell(const Vector3Int& p);
    void remove(const Vector3Int& p);
    // Gives a cell a new tile asset and everything it shows, replacing what the cell showed before (sprite,
    // animation and its clock, color, matrix and flags).
    void set_cell(const Vector3Int& p, Object* asset, const CellData& d);
    void clear();
    void touch_cell(const Vector3Int& p);
    void touch_all();
    // The tile asset of a cell, or null (none, or destroyed since).
    Object* asset_of(const Tile& t) const;
    uint32_t add_asset(Object* asset);
    uint32_t add_matrix(const Matrix4& m);
    uint32_t add_color(const Color& c);
    uint32_t add_sprite(Sprite* s);

    GridGeometry geometry() const;
    Grid* layout_grid() const;
    // The cell's center in the tilemap's local space, as Tilemap.GetCellCenterLocal:
    // CellToLocalInterpolated(cell) + CellToLocalInterpolated(tileAnchor).
    Vector3 cell_center_local(const Vector3Int& p) const;
    // The sprite a cell shows now (its animation frame at the current time, else its sprite).
    Sprite* current_sprite(const Tile& t) const;
    int32_t current_frame(const Tile& t) const;
    int32_t current_frame_for_anim(uint32_t anim_idx, float time_shift) const;
    // A cell's animation clock in seconds (GetAnimationTime), and setting it (SetAnimationTime; SetAnimationFrame
    // sets it to the start of that frame). Playback continues from there.
    double animation_time(const Tile& t) const;
    void set_animation_time(Tile& t, double seconds);
    void set_animation_frame(Tile& t, int32_t frame);
    // Drops the cells outside origin/size (ResizeBounds).
    void resize_bounds();
    // Bounds of the drawn sprites in local space (Tilemap.localBounds); false when it draws nothing.
    bool local_bounds(Vector3& center, Vector3& extents) const;
    // Recomputes origin and size from the cells (CompressBounds).
    void compress_bounds();
};

class TilemapRenderer final : public Renderer {
public:
    TilemapRenderer() : Renderer(ClassID::TilemapRenderer, DeferRegister{}) { register_object(); }
    ~TilemapRenderer() override;
    void on_retire() override;

    Vector3Int chunk_size{32, 32, 32};
    Vector3 chunk_culling_bounds{0, 0, 0};
    int32_t max_chunk_count = 16;
    int32_t max_frame_age = 16;
    int32_t sort_order = 0;  // 0 BottomLeft, 1 BottomRight, 2 TopLeft, 3 TopRight
    int32_t mode = 0;        // 0 Chunk, 1 Individual, 2 SRPBatch (drawn as Chunk)
    int32_t detect_chunk_culling_bounds = 0;

    Tilemap* tilemap() const;
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;

    // Cached geometry (tilemap.cpp).
    struct Cache;
    Cache* cache = nullptr;
};

// The tilemap items one camera draws, for its sorted 2D list (render_camera_scene_components).
struct TilemapItem {
    TilemapRenderer* renderer = nullptr;
    uint32_t tile = Tilemap::kNone;  // Individual mode: the tile (index, valid for this pass); kNone: Chunk mode
    Vector3 world_pos{0, 0, 0};      // for the distance sort
    int32_t queue = 3000;
};
// Brings a renderer's chunks up to date for one view (`local_to_clip` maps the tilemap's local space to clip space)
// at `frame`: applies the tilemap's edits, gives back long-unused geometry, finds the chunks in view and, with
// `build`, (re)builds those that need it. Returns how many chunks are in view.
size_t tilemap_prepare_view(TilemapRenderer* r, const Matrix4& local_to_clip, int frame, bool build);
struct TilemapCacheStats {
    size_t chunks = 0;               // chunks with cells
    size_t built = 0;                // chunks holding geometry
    size_t visible = 0;              // chunks in view at the last prepare
    uint64_t builds = 0;             // chunk geometry builds and animation updates, all time
    uint64_t static_uploads = 0;     // static VB/IB GPU creations, all time
    uint64_t anim_uploads = 0;       // animated VB GPU uploads (write_buffer or create_buffer), all time
    uint64_t anim_rebuilds = 0;      // animated-layer-only rebuilds (static layer untouched), all time
    size_t anim_snapshots = 0;       // cached animation-layer GPU snapshots across chunks
    size_t anim_snapshot_bytes = 0;  // GPU bytes held by cached animation-layer snapshots
};
TilemapCacheStats tilemap_cache_stats(const TilemapRenderer* r);
// Test controls for the animated-chunk snapshot cache (-1 = env default, 0 = off, 1 = on; budget 0 = default).
void set_tilemap_anim_cache_for_test(int state);
void set_tilemap_anim_cache_budget_for_test(size_t max_bytes);
struct TilemapMemoryStats {
    size_t renderers = 0;
    size_t prewarmed_renderers = 0;
    size_t built_chunks = 0;
    size_t gpu_chunks = 0;
    size_t static_gpu_bytes = 0;
    size_t anim_gpu_bytes = 0;
    size_t cpu_staging_bytes = 0;
};
TilemapMemoryStats tilemap_memory_stats();
// Prebuilds all chunks of one renderer (Chunk mode) within `byte_budget` (GPU + CPU staging) and resolves/uploads all
// tile and animation-frame textures. Renderers over budget keep lazy upload and maxFrameAge eviction.
void prewarm_tilemap(TilemapRenderer* r, size_t byte_budget = size_t(16) << 20);
// Prewarms every live enabled/active scene TilemapRenderer within the scene chunk byte budget (called at scene load).
void prewarm_scene_tilemaps();
// The cells of the chunks in view at the last prepare, in draw order (chunks, then cells, by the sort order).
void tilemap_visible_cells(const TilemapRenderer* r, std::vector<Vector3Int>& out);

// Chunk-mode renderers and, for Individual mode, the tiles of the chunks in view, appended in draw order.
void collect_tilemap_items(Camera* cam, std::vector<TilemapItem>& out);
// Fast path: uses pre-filtered active TilemapRenderers and the camera's precomputed view-projection matrix.
void collect_tilemap_items(Camera* cam, const Matrix4& vp_mat, const std::vector<Renderer*>& active_renderers,
                           std::vector<TilemapItem>& out);
// Draws one Chunk-mode renderer, or (Individual mode) the given tiles of one renderer, for `cam`.
void draw_tilemap(Camera* cam, TilemapRenderer* r, const uint32_t* tiles, size_t tile_count);

void forget_sprite_in_tilemaps(const Sprite* s);
// The same for several sprites at once (`sorted`: ascending pointers), with one sweep of the tilemaps.
void forget_sprites_in_tilemaps(const std::vector<const Sprite*>& sorted);
// Marks tilemaps referencing `s` (static or animated) dirty and drops their renderers' cached chunk
// geometry and animated snapshots so modified sprite geometry takes effect on the next frame.
void invalidate_sprite_in_tilemaps(const Sprite* s);
// Drops every renderer's cached geometry (a texture or sprite it may point at is going away).
void invalidate_tilemap_geometry();

}  // namespace radical::render

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(render::Grid, ClassID::Grid);
RADICAL_OBJECT_CAST_CLASS_ID(render::Tilemap, ClassID::Tilemap);
RADICAL_OBJECT_CAST_CLASS_ID(render::TilemapRenderer, ClassID::TilemapRenderer);
}  // namespace radical
