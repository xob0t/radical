// Grid cell geometry, Tilemap cells, assets and animation, and the TilemapRenderer's chunk cache
// (render/tilemap.h).
#include <cmath>
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/tilemap.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
bool near3(const Vector3& a, const Vector3& b) { return near(a.x, b.x) && near(a.y, b.y) && near(a.z, b.z); }

Sprite* unit_sprite() {
    auto* sp = new Sprite();
    sp->rect = {0, 0, 16, 16};
    sp->pixels_per_unit = 16;
    sp->build_fallback_quad();
    return sp;
}

void test_rectangle_layout() {
    GridGeometry g;
    g.cell_size = {2, 1, 0};
    g.cell_gap = {0.5f, 0, 0};
    expect(near3(g.cell_to_local_interpolated({3, -2, 0}), {7.5f, -2, 0}), "rectangle: cell * (size + gap)");
    const Vector3Int c = g.local_to_cell({7.6f, -1.5f, 0});
    expect(c.x == 3 && c.y == -2 && c.z == 0, "rectangle: local_to_cell floors");
    const Vector3Int n = g.local_to_cell({-0.1f, -0.1f, 0});
    expect(n.x == -1 && n.y == -1, "rectangle: negative coordinates floor down");
    g.swizzle = 1;  // XZY
    expect(near3(g.cell_to_local_interpolated({1, 2, 0}), {2.5f, 0, 2}), "XZY swizzle moves y to z");
    expect(near3(g.local_to_cell_interpolated({2.5f, 0, 2}), {1, 2, 0}), "XZY swizzle round-trips");
}

void test_isometric_and_hexagon_layouts() {
    GridGeometry iso;
    iso.layout = int32_t(CellLayout::Isometric);
    iso.cell_size = {1, 0.5f, 1};
    expect(near3(iso.cell_to_local_interpolated({1, 0, 0}), {0.5f, 0.25f, 0}), "isometric: +x goes right and up");
    expect(near3(iso.cell_to_local_interpolated({0, 1, 0}), {-0.5f, 0.25f, 0}), "isometric: +y goes left and up");
    const Vector3 back = iso.local_to_cell_interpolated(iso.cell_to_local_interpolated({2.25f, -1.5f, 0}));
    expect(near3(back, {2.25f, -1.5f, 0}), "isometric: local_to_cell_interpolated inverts cell_to_local");
    const Vector3Int ic = iso.local_to_cell({0.1f, 0.3f, 0});
    expect(ic.x == 0 && ic.y == 0, "isometric: a point in the diamond above the origin is cell (0, 0)");

    GridGeometry hex;  // Point Top
    hex.layout = int32_t(CellLayout::Hexagon);
    expect(near3(hex.cell_to_local_interpolated({0, 1, 0}), {0.5f, 0.75f, 0}), "point top: odd rows shift half a cell");
    expect(near3(hex.cell_to_local_interpolated({0, -1, 0}), {0.5f, -0.75f, 0}), "point top: negative odd rows too");
    Vector3Int c = hex.local_to_cell({2.45f, 0.8f, 0});
    expect(c.x == 2 && c.y == 1, "point top: local_to_cell picks the nearest center");
    // Below the zigzag between rows 0 and 1: nearer (1, 0)'s center than (1, 1)'s, which rounding the row first misses.
    c = hex.local_to_cell({1.0f, 0.4f, 0});
    expect(c.x == 1 && c.y == 0, "point top: picking along the zigzag edge");
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++) {
            const Vector3 p = hex.cell_to_local_interpolated({float(x), float(y), 0});
            const Vector3Int q = hex.local_to_cell(p);
            expect(q.x == x && q.y == y, "point top: every center picks its own cell");
        }

    GridGeometry flat = hex;  // Flat Top: the Point Top layout with the YXZ swizzle
    flat.swizzle = 2;
    expect(near3(flat.cell_to_local_interpolated({0, 1, 0}), {0.75f, 0.5f, 0}),
           "flat top: +y moves 3/4 of a cell across, odd columns shift up half a cell");
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++) {
            const Vector3Int q = flat.local_to_cell(flat.cell_to_local_interpolated({float(x), float(y), 0}));
            expect(q.x == x && q.y == y, "flat top: every center picks its own cell");
        }
}

struct Scene {
    GameObject* go = nullptr;
    Tilemap* tm = nullptr;
    TilemapRenderer* r = nullptr;
    Sprite* sp = nullptr;
};

// A 16x16-cell tilemap of 1x1 sprites in 4x4-cell chunks.
Scene make_scene() {
    Scene s;
    s.go = new GameObject();
    s.go->add_component(new Transform());
    s.tm = new Tilemap();
    s.tm->matrices.push_back(Matrix4::identity());
    s.tm->colors.push_back({1, 1, 1, 1});
    s.go->add_component(s.tm);
    s.r = new TilemapRenderer();
    s.r->chunk_size = {4, 4, 1};
    s.go->add_component(s.r);
    s.sp = unit_sprite();
    s.tm->sprites.push_back(s.sp);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) s.tm->cell({x, y, 0}).sprite = 0;
    return s;
}

void free_scene(Scene& s) {
    retire_object(s.go);
    retire_object(s.sp);
}

// A view of [x0, x0 + 7.5] x [y0, y0 + 7.5] in the tilemap's local space: 2x2 chunks of 4x4 one-unit cells.
Matrix4 view(float x0, float y0) { return Matrix4::ortho(x0, x0 + 7.5f, y0, y0 + 7.5f, -10, 10); }

void test_chunk_cache() {
    Scene s = make_scene();
    size_t n = tilemap_prepare_view(s.r, view(0, 0), 1, true);
    TilemapCacheStats st = tilemap_cache_stats(s.r);
    expect(st.chunks == 16, "16 chunks of cells");
    expect(n == 4 && st.built == 4 && st.builds == 4, "only the 4 chunks in view are built");

    // One cell edit rebuilds only its own chunk.
    Tilemap::Tile* t = s.tm->find({1, 1, 0});
    t->color = s.tm->add_color({1, 0, 0, 1});
    s.tm->touch_cell({1, 1, 0});
    tilemap_prepare_view(s.r, view(0, 0), 2, true);
    expect(tilemap_cache_stats(s.r).builds == 5, "an edit in view rebuilds one chunk");

    // An edit out of view builds nothing until the chunk comes into view.
    s.tm->find({13, 13, 0})->color = s.tm->add_color({0, 1, 0, 1});
    s.tm->touch_cell({13, 13, 0});
    tilemap_prepare_view(s.r, view(0, 0), 3, true);
    expect(tilemap_cache_stats(s.r).builds == 5 && tilemap_cache_stats(s.r).built == 4, "an edit out of view builds nothing");

    // Removing and adding cells moves them between chunks without touching the others.
    s.tm->remove({2, 2, 0});
    s.tm->cell({20, 20, 0}).sprite = 0;
    tilemap_prepare_view(s.r, view(0, 0), 4, true);
    st = tilemap_cache_stats(s.r);
    expect(st.builds == 6 && st.chunks == 17, "a removed cell rebuilds its chunk; an added one makes a chunk");

    // Animated tiles: only chunks in view follow their frames.
    Sprite* other = unit_sprite();
    Tilemap::CellData d;
    d.sprite = s.sp;
    d.animated = true;
    d.anim.sprites = {s.sp, other};
    d.anim.speed = 1;
    s.tm->set_cell({13, 13, 0}, nullptr, d);  // out of view
    player::state.time = 0;
    tilemap_prepare_view(s.r, view(0, 0), 5, true);
    const uint64_t before = tilemap_cache_stats(s.r).builds;
    player::state.time = 1;  // the next frame of the animation
    tilemap_prepare_view(s.r, view(0, 0), 6, true);
    expect(tilemap_cache_stats(s.r).builds == before, "an animated chunk out of view isn't rebuilt");
    s.tm->set_cell({3, 3, 0}, nullptr, d);  // in view
    tilemap_prepare_view(s.r, view(0, 0), 7, true);
    const uint64_t b2 = tilemap_cache_stats(s.r).builds;
    player::state.time = 2;
    tilemap_prepare_view(s.r, view(0, 0), 8, true);
    expect(tilemap_cache_stats(s.r).builds == b2 + 1, "an animated chunk in view is rebuilt when its frame changes");
    tilemap_prepare_view(s.r, view(0, 0), 9, true);
    expect(tilemap_cache_stats(s.r).builds == b2 + 1, "and not again while the frame stays");
    player::state.time = 0;

    // maxChunkCount / maxFrameAge: chunks unused for longer than the age go once more than the count are built.
    s.r->max_chunk_count = 4;
    s.r->max_frame_age = 2;
    tilemap_prepare_view(s.r, view(8.5f, 8.5f), 10, true);
    expect(tilemap_cache_stats(s.r).built == 8, "a new view builds its chunks; the old ones are still young");
    tilemap_prepare_view(s.r, view(8.5f, 8.5f), 14, true);
    expect(tilemap_cache_stats(s.r).built == 4, "chunks unused past maxFrameAge go down to maxChunkCount");

    retire_object(other);
    free_scene(s);
}

void test_grid_changes_rebuild() {
    Scene s = make_scene();
    tilemap_prepare_view(s.r, view(0, 0), 1, true);
    const TilemapCacheStats a = tilemap_cache_stats(s.r);
    auto* grid = new Grid();
    grid->cell_size = {2, 2, 0};
    s.go->add_component(grid);  // the tilemap's layout grid (on its own object)
    tilemap_prepare_view(s.r, view(0, 0), 2, true);
    const TilemapCacheStats b = tilemap_cache_stats(s.r);
    expect(b.visible == 1 && b.builds == a.builds + 1, "a new cell size rebuilds: twice the cells, one chunk in view");
    grid->cell_gap = {1, 1, 0};
    tilemap_prepare_view(s.r, view(0, 0), 3, true);
    expect(tilemap_cache_stats(s.r).builds == b.builds + 1, "a cell gap change rebuilds");
    grid->cell_layout = int32_t(CellLayout::Isometric);
    tilemap_prepare_view(s.r, view(0, 0), 4, true);
    expect(tilemap_cache_stats(s.r).builds > b.builds + 1, "a layout change rebuilds");
    free_scene(s);
}

void test_individual_order() {
    Scene s = make_scene();
    s.r->mode = 1;
    s.r->sort_order = 3;  // TopRight
    tilemap_prepare_view(s.r, view(0, 0), 1, false);
    std::vector<Vector3Int> cells;
    tilemap_visible_cells(s.r, cells);
    expect(cells.size() == 64, "the 64 cells of the 4 chunks in view");
    expect(cells.size() >= 2 && cells[0].x == 7 && cells[0].y == 7 && cells[1].x == 6 && cells[1].y == 7,
           "TopRight: the top row first, right to left");
    s.r->sort_order = 0;  // BottomLeft
    tilemap_prepare_view(s.r, view(0, 0), 2, false);
    tilemap_visible_cells(s.r, cells);
    expect(!cells.empty() && cells[0].x == 0 && cells[0].y == 0 && cells[1].x == 1 && cells[1].y == 0,
           "BottomLeft: the bottom row first, left to right");
    free_scene(s);
}

void test_cells_assets_and_bounds() {
    auto* tm = new Tilemap();
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    const uint64_t v0 = tm->version;
    Tilemap::Tile& a = tm->cell({1, 2, 0});
    expect(tm->version != v0, "adding a cell bumps the version");
    expect(a.sprite == Tilemap::kNone, "a new cell has no sprite");
    tm->cell({-4, 5, 0});
    tm->cell({3, -1, 0});
    expect(tm->find({-4, 5, 0}) != nullptr && tm->find({0, 0, 0}) == nullptr, "find by position");
    expect(Tilemap::key({-1, 0, 0}) != Tilemap::key({0, -1, 0}), "keys of negative cells differ");
    tm->remove({1, 2, 0});
    expect(tm->tiles.size() == 2 && !tm->find({1, 2, 0}), "remove drops the cell");
    expect(tm->find({3, -1, 0}) && tm->find({3, -1, 0})->pos.x == 3, "remove keeps the index of the moved cell");
    tm->compress_bounds();
    expect(tm->origin.x == -4 && tm->origin.y == -1 && tm->size.x == 8 && tm->size.y == 7 && tm->size.z == 1,
           "compress_bounds covers every cell");

    // ResizeBounds applies the origin and size the caller set.
    tm->origin = {0, -1, 0};
    tm->size = {4, 1, 1};
    tm->resize_bounds();
    expect(tm->tiles.size() == 1 && tm->find({3, -1, 0}) && !tm->find({-4, 5, 0}), "resize_bounds drops cells outside");

    // A destroyed tile asset resolves to null, not a dangling pointer.
    auto* asset = new Texture2D();
    tm->set_cell({0, 0, 0}, asset, Tilemap::CellData{});
    expect(tm->asset_of(*tm->find({0, 0, 0})) == asset, "the cell's asset");
    retire_object(asset);
    expect(tm->asset_of(*tm->find({0, 0, 0})) == nullptr, "a destroyed asset is gone from the cell");

    // A new asset replaces everything the cell showed.
    Sprite* s1 = unit_sprite();
    Sprite* s2 = unit_sprite();
    Tilemap::CellData old;
    old.sprite = s1;
    old.color = {1, 0, 0, 1};
    old.matrix = Matrix4::scale(2, 2, 1);
    old.flags = 3;
    old.animated = true;
    old.anim.sprites = {s1, s2};
    tm->set_cell({0, 0, 0}, nullptr, old);
    Tilemap::Tile* t = tm->find({0, 0, 0});
    tm->set_animation_frame(*t, 1);
    Tilemap::CellData plain;
    plain.sprite = s2;
    tm->set_cell({0, 0, 0}, nullptr, plain);
    t = tm->find({0, 0, 0});
    expect(tm->current_sprite(*t) == s2 && t->anim == Tilemap::kNone, "the new sprite, no animation");
    expect(tm->colors[t->color].g == 1 && tm->matrices[t->matrix].at(0, 0) == 1 && t->flags == 0 &&
               t->anim_time_shift == 0,
           "white, identity, no flags, the animation clock reset");
    retire_object(tm);
    retire_object(s1);
    retire_object(s2);

    // Bounds and the tile anchor: GetCellCenterLocal is CellToLocalInterpolated(cell) + (anchor).
    auto* go = new GameObject();
    go->add_component(new Transform());
    auto* bm = new Tilemap();
    bm->matrices.push_back(Matrix4::identity());
    bm->colors.push_back({1, 1, 1, 1});
    go->add_component(bm);
    Sprite* sp = unit_sprite();
    bm->sprites.push_back(sp);
    bm->cell({0, 0, 0}).sprite = 0;
    bm->cell({3, 1, 0}).sprite = 0;
    Vector3 c, e;
    expect(bm->local_bounds(c, e), "a tilemap with sprites has bounds");
    expect(near3(c, {2, 1, 0}) && near3(e, {2, 1, 0}), "bounds span both 1x1 tiles centered on their cells");
    bm->tile_anchor = {0, 0, 0};
    bm->local_bounds(c, e);
    expect(near3(c, {1.5f, 0.5f, 0}), "the tile anchor moves the sprites");
    auto* hex = new Grid();
    hex->cell_layout = int32_t(CellLayout::Hexagon);
    go->add_component(hex);
    bm->tile_anchor = {0.5f, 0.5f, 0};
    GridGeometry g = bm->geometry();
    const Vector3 want = {g.cell_to_local_interpolated({1, 1, 0}).x + g.cell_to_local_interpolated({0.5f, 0.5f, 0}).x,
                          g.cell_to_local_interpolated({1, 1, 0}).y + g.cell_to_local_interpolated({0.5f, 0.5f, 0}).y, 0};
    expect(near3(bm->cell_center_local({1, 1, 0}), want), "hexagon: cell center = cell position + anchor offset");
    retire_object(go);
    retire_object(sp);
}

void test_animation_frames() {
    auto* tm = new Tilemap();
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    Sprite* s0 = unit_sprite();
    Sprite* s1 = unit_sprite();
    Sprite* s2 = unit_sprite();
    Tilemap::Anim an;
    an.sprites = {s0, s1, s2};
    an.speed = 2;
    an.time_offset = 0.25f;
    tm->anims.push_back(an);
    tm->animation_frame_rate = 2;  // 4 frames a second
    Tilemap::Tile& t = tm->cell({0, 0, 0});
    t.anim = 0;
    player::state.time = 0;
    expect(tm->current_frame(t) == 1, "time offset 0.25 s at 4 fps starts on frame 1");
    player::state.time = 0.5;
    expect(tm->current_frame(t) == 0, "frames wrap: (0.75 s * 4) mod 3");
    expect(tm->current_sprite(t) == s0, "the current sprite follows the frame");

    // SetAnimationFrame moves the clock to that frame; playback continues from there.
    player::state.time = 10;
    tm->set_animation_frame(t, 2);
    expect(tm->current_frame(t) == 2, "SetAnimationFrame shows the frame");
    player::state.time = 10.25;
    expect(tm->current_frame(t) == 0, "a frame later the animation has moved on (wrapping)");
    player::state.time = 10.5;
    expect(tm->current_frame(t) == 1, "and keeps playing");
    tm->set_animation_time(t, 0.5);
    expect(near(float(tm->animation_time(t)), 0.5f) && tm->current_frame(t) == 2, "SetAnimationTime sets the clock");

    tm->anims[0].flags = 1;  // LoopOnce
    t.anim_time_shift = 0;
    player::state.time = 10;
    expect(tm->current_frame(t) == 2, "LoopOnce holds the last frame");
    tm->anims[0].flags = 2;  // PauseAnimation: the clock stands at its start time
    expect(tm->current_frame(t) == 1, "PauseAnimation holds the frame of its start time");
    player::state.time = 0;
    retire_object(tm);
    for (Sprite* s : {s0, s1, s2}) retire_object(s);
}

}  // namespace

int main() {
    test_rectangle_layout();
    test_isometric_and_hexagon_layouts();
    test_cells_assets_and_bounds();
    test_animation_frames();
    test_chunk_cache();
    test_grid_changes_rebuild();
    test_individual_order();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("tilemap: all tests passed\n");
    return 0;
}
