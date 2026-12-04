// Grid cell geometry, Tilemap cell storage and animation, and the bounds the renderer sorts by (render/tilemap.h).
#include <cmath>
#include <cstdio>

#include "core/object.h"
#include "player/player.h"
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

    GridGeometry hex;
    hex.layout = int32_t(CellLayout::Hexagon);
    expect(near3(hex.cell_to_local_interpolated({0, 1, 0}), {0.5f, 0.75f, 0}), "hexagon: odd rows shift half a cell");
    const Vector3Int c = hex.local_to_cell({2.45f, 0.8f, 0});
    expect(c.x == 2 && c.y == 1, "hexagon: local_to_cell picks the nearest center");
}

void test_cells_and_versions() {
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
    expect(tm->add_color({0.5f, 0.5f, 0.5f, 1}) == tm->add_color({0.5f, 0.5f, 0.5f, 1}), "colors are shared");
    tm->clear();
    expect(tm->tiles.empty() && tm->index.empty(), "clear");
    retire_object(tm);
}

void test_animation_frames() {
    auto* tm = new Tilemap();
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    auto* s0 = new Sprite();
    auto* s1 = new Sprite();
    auto* s2 = new Sprite();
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
    tm->anims[0].flags = 1;  // LoopOnce
    player::state.time = 10;
    expect(tm->current_frame(t) == 2, "LoopOnce holds the last frame");
    tm->anims[0].flags = 2;  // PauseAnimation
    expect(tm->current_frame(t) == 0, "PauseAnimation shows the first frame");
    tm->anims[0].flags = 0;
    t.anim_frame_override = 4;
    expect(tm->current_frame(t) == 1, "SetAnimationFrame wraps by the frame count");
    player::state.time = 0;
    retire_object(tm);
    for (Sprite* s : {s0, s1, s2}) retire_object(s);
}

void test_bounds() {
    auto* tm = new Tilemap();
    tm->matrices.push_back(Matrix4::identity());
    tm->colors.push_back({1, 1, 1, 1});
    auto* sp = new Sprite();
    sp->rect = {0, 0, 16, 16};
    sp->pixels_per_unit = 16;
    sp->build_fallback_quad();
    tm->sprites.push_back(sp);
    tm->cell({0, 0, 0}).sprite = 0;
    tm->cell({3, 1, 0}).sprite = 0;
    Vector3 c, e;
    expect(tm->local_bounds(c, e), "a tilemap with sprites has bounds");
    expect(near3(c, {2, 1, 0}) && near3(e, {2, 1, 0}), "bounds span both 1x1 tiles centered on their cells");
    tm->tile_anchor = {0, 0, 0};
    tm->local_bounds(c, e);
    expect(near3(c, {1.5f, 0.5f, 0}), "the tile anchor moves the sprites");
    retire_object(tm);
    retire_object(sp);
}

}  // namespace

int main() {
    test_rectangle_layout();
    test_isometric_and_hexagon_layouts();
    test_cells_and_versions();
    test_animation_frames();
    test_bounds();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("tilemap: all tests passed\n");
    return 0;
}
