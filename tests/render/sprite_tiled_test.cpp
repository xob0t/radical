// SpriteRenderer draw mode Tiled (render/sprite.h build_tiled_mesh): Continuous and Adaptive tiling, borders.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "test_runner.h"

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

struct Quad {
    float x0, x1, y0, y1, u0, u1, v0, v1;
};

// The mesh's quads (4 vertices each: x0y0, x0y1, x1y1, x1y0), sorted left to right, bottom to top.
std::vector<Quad> quads(const std::vector<Vector3>& pos, const std::vector<Vector2>& uv) {
    std::vector<Quad> q;
    for (size_t i = 0; i + 3 < pos.size(); i += 4)
        q.push_back({pos[i].x, pos[i + 2].x, pos[i].y, pos[i + 1].y, uv[i].x, uv[i + 2].x, uv[i].y, uv[i + 1].y});
    std::sort(q.begin(), q.end(), [](const Quad& a, const Quad& b) { return a.y0 != b.y0 ? a.y0 < b.y0 : a.x0 < b.x0; });
    return q;
}

// A 32x16 px sprite at 16 px a unit (2 x 1 units), pivot in the middle, on a 32x16 texture.
Sprite* make_sprite(Texture2D* tex, float border_lr) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->rect = {0, 0, 32, 16};
    sp->texture_rect = {0, 0, 32, 16};
    sp->pixels_per_unit = 16;
    sp->pivot_norm = {0.5f, 0.5f};
    sp->border = {border_lr, 0, border_lr, 0};
    return sp;
}

void test_continuous() {
    auto* tex = new Texture2D();
    tex->width = 32;
    tex->height = 16;
    Sprite* sp = make_sprite(tex, 0);
    std::vector<Vector3> pos;
    std::vector<Vector2> uv;
    std::vector<uint16_t> idx;

    build_tiled_mesh(sp, {2, 1}, false, 0.5f, pos, uv, idx);
    auto q = quads(pos, uv);
    expect(q.size() == 1, "natural size: one tile");
    expect(q.size() == 1 && near(q[0].x0, -1) && near(q[0].x1, 1) && near(q[0].u0, 0) && near(q[0].u1, 1),
           "natural size: the whole UV span between the edges");
    expect(idx.size() == 6, "one quad, two triangles");

    build_tiled_mesh(sp, {4, 1}, false, 0.5f, pos, uv, idx);
    q = quads(pos, uv);
    expect(q.size() == 2 && near(q[0].x0, -2) && near(q[0].x1, 0) && near(q[1].x1, 2) && near(q[0].u0, 0) &&
               near(q[1].u1, 1),
           "twice the width: two whole tiles");

    // Tiles start at the lower edge, as Unity's do: 1.5 times the width is a whole tile, then half of the next.
    build_tiled_mesh(sp, {3, 1}, false, 0.5f, pos, uv, idx);
    q = quads(pos, uv);
    expect(q.size() == 2, "1.5 times the width: two tiles");
    if (q.size() == 2) {
        expect(near(q[0].x0, -1.5f) && near(q[0].x1, 0.5f) && near(q[0].u0, 0) && near(q[0].u1, 1),
               "the first tile is whole, from the left edge");
        expect(near(q[1].x0, 0.5f) && near(q[1].x1, 1.5f) && near(q[1].u0, 0) && near(q[1].u1, 0.5f),
               "the last tile shows its left half");
    }

    build_tiled_mesh(sp, {6, 1}, false, 0.5f, pos, uv, idx);
    q = quads(pos, uv);
    expect(q.size() == 3, "three times the width: three whole tiles");
    for (const Quad& t : q) expect(near(t.u0, 0) && near(t.u1, 1), "three times the width: no tile is cropped");
    retire_object(sp);
    retire_object(tex);
}

void test_borders() {
    auto* tex = new Texture2D();
    tex->width = 32;
    tex->height = 16;
    Sprite* sp = make_sprite(tex, 4);  // 0.25-unit borders left and right; a 1.5-unit middle
    std::vector<Vector3> pos;
    std::vector<Vector2> uv;
    std::vector<uint16_t> idx;
    build_tiled_mesh(sp, {2, 1}, false, 0.5f, pos, uv, idx);
    auto q = quads(pos, uv);
    expect(q.size() == 3, "natural size with borders: border, middle, border");
    if (q.size() == 3) {
        expect(near(q[0].x1 - q[0].x0, 0.25f) && near(q[0].u1, 4.0f / 32), "left border keeps its size and UVs");
        expect(near(q[1].x0, -0.75f) && near(q[1].x1, 0.75f) && near(q[1].u0, 4.0f / 32) && near(q[1].u1, 28.0f / 32),
               "the middle meets both borders with its whole UV span");
        expect(near(q[2].x1 - q[2].x0, 0.25f) && near(q[2].u0, 28.0f / 32), "right border keeps its size and UVs");
    }
    build_tiled_mesh(sp, {5, 1}, false, 0.5f, pos, uv, idx);
    q = quads(pos, uv);
    expect(!q.empty() && near(q.front().x0, -2.5f) && near(q.front().x1, -2.25f), "wider: the left border stays 0.25");
    expect(!q.empty() && near(q.back().x0, 2.25f) && near(q.back().x1, 2.5f), "wider: the right border stays 0.25");
    retire_object(sp);
    retire_object(tex);
}

void test_adaptive() {
    auto* tex = new Texture2D();
    tex->width = 32;
    tex->height = 16;
    Sprite* sp = make_sprite(tex, 0);
    std::vector<Vector3> pos;
    std::vector<Vector2> uv;
    std::vector<uint16_t> idx;
    build_tiled_mesh(sp, {4, 1}, true, 0.0f, pos, uv, idx);
    expect(quads(pos, uv).size() == 2, "threshold 0 at exactly two tiles: no extra repeat");
    build_tiled_mesh(sp, {4.4f, 1}, true, 0.0f, pos, uv, idx);
    expect(quads(pos, uv).size() == 3, "threshold 0 past two tiles: a third one");
    build_tiled_mesh(sp, {4.8f, 1}, true, 0.5f, pos, uv, idx);
    auto q = quads(pos, uv);
    expect(q.size() == 2 && near(q[0].x1 - q[0].x0, 2.4f) && near(q[0].u1, 1), "under the threshold: two stretched tiles");
    build_tiled_mesh(sp, {5.2f, 1}, true, 0.5f, pos, uv, idx);
    expect(quads(pos, uv).size() == 3, "at the threshold: three tiles");
    build_tiled_mesh(sp, {1, 1}, true, 0.5f, pos, uv, idx);
    expect(quads(pos, uv).size() == 1, "smaller than a tile: one squeezed tile");
    retire_object(sp);
    retire_object(tex);
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_continuous();
    test_borders();
    test_adaptive();
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sprite_tiled: all tests passed\n");
    return 0;
}
