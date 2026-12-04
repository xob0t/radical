// Grid, Tilemap and TilemapRenderer: Unity's 2D tilemaps, loaded from their serialized state (the tiles a
// RuleTile, AnimatedTile or any other TileBase produced in the editor are stored resolved: sprite, color, matrix,
// flags and animation frames per cell) and drawn through the same transient sprite path as SpriteRenderer.
//
// Drawing: a TilemapRenderer in Chunk mode is one item of its camera's sorted 2D list (sorting layer, order,
// distance), whose tiles are grouped into chunks of chunkSize cells. Each chunk's vertices are built once in the
// tilemap's local space, in the renderer's sort order, and split into runs of one texture; they are rebuilt
// only when the tilemap changes or one of the chunk's animated tiles shows another frame. Chunks outside an
// orthographic camera's view are skipped. In Individual mode every tile is its own sorted item, as a
// SpriteRenderer would be, and consecutive tiles of one renderer are drawn together.
#pragma once

#include <cstdint>
#include <unordered_map>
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
        uint32_t asset = kNone;
        uint32_t object_to_instantiate = kNone;
        uint32_t flags = 0;
        uint32_t anim = kNone;  // into anims
        int32_t anim_frame_override = -1;  // SetAnimationFrame
    };
    struct Anim {
        std::vector<Sprite*> sprites;
        float speed = 1;
        float time_offset = 0;
        uint32_t flags = 0;  // TileAnimationFlags: LoopOnce 1, PauseAnimation 2, UpdatePhysics 4, UnscaledTime 8
    };
    static constexpr uint32_t kNone = 0xffffffffu;

    std::vector<Tile> tiles;
    std::unordered_map<uint64_t, uint32_t> index;  // cell key -> tiles index
    std::vector<Sprite*> sprites;
    std::vector<Matrix4> matrices;
    std::vector<Color> colors;
    std::vector<Object*> assets;
    std::vector<Object*> objects_to_instantiate;
    std::vector<Anim> anims;

    float animation_frame_rate = 1;
    Color color{1, 1, 1, 1};
    Vector3Int origin;
    Vector3Int size;
    Vector3 tile_anchor{0.5f, 0.5f, 0};
    int32_t orientation = 0;
    Matrix4 orientation_matrix = Matrix4::identity();

    // Bumped by every change that alters what the tilemap draws (renderers rebuild their chunks).
    uint64_t version = 1;

    static uint64_t key(const Vector3Int& p);
    const Tile* find(const Vector3Int& p) const;
    Tile* find(const Vector3Int& p);
    // Adds the cell if missing (no sprite, identity matrix, white).
    Tile& cell(const Vector3Int& p);
    void remove(const Vector3Int& p);
    void clear();
    void touch() { version++; }
    uint32_t add_matrix(const Matrix4& m);
    uint32_t add_color(const Color& c);
    uint32_t add_sprite(Sprite* s);

    GridGeometry geometry() const;
    Grid* layout_grid() const;
    // The cell's center in the tilemap's local space (CellToLocalInterpolated(cell + tileAnchor)).
    Vector3 cell_center_local(const Vector3Int& p) const;
    // The sprite a cell shows now (its animation frame at the current time, else its sprite).
    Sprite* current_sprite(const Tile& t) const;
    int32_t current_frame(const Tile& t) const;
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
    uint32_t tile = Tilemap::kNone;  // Individual mode: the tile; kNone: the whole renderer (Chunk mode)
    Vector3 world_pos{0, 0, 0};      // for the distance sort
    int32_t queue = 3000;
};
void collect_tilemap_items(Camera* cam, std::vector<TilemapItem>& out);
// Draws one Chunk-mode renderer, or (Individual mode) the given tiles of one renderer, for `cam`.
void draw_tilemap(Camera* cam, TilemapRenderer* r, const uint32_t* tiles, size_t tile_count);

void forget_sprite_in_tilemaps(const Sprite* s);
// Drops every renderer's cached geometry (a texture or sprite it may point at is going away).
void invalidate_tilemap_geometry();

}  // namespace radical::render
