// Polygon decomposition for PolygonCollider2D (runtime/physics2d/geometry.h): concave outlines, holes,
// self-crossing paths and degenerate input all give convex pieces Box2D accepts, covering the filled area.
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "physics2d/geometry.h"
#include "test_runner.h"

using namespace radical::physics2d::geom;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        g_failures++;
    }
}

constexpr float kWeld = 0.0025f, kMinArea = 0.000025f;

float total_area(const std::vector<Path>& pieces) {
    float a = 0;
    for (const Path& p : pieces) a += signed_area(p);
    return a;
}

bool all_valid(const std::vector<Path>& pieces, int max_vertices) {
    for (const Path& p : pieces) {
        if (p.size() < 3 || p.size() > size_t(max_vertices)) return false;
        if (signed_area(p) <= 0) return false;
        if (convex_hull(p, kWeld).size() != p.size()) return false;  // convex, no collinear or welded points
    }
    return true;
}

// Is `pt` inside some piece?
bool covered(const std::vector<Path>& pieces, P pt) {
    for (const Path& p : pieces)
        if (point_in_polygon(p, pt)) return true;
    return false;
}

void test_convex_square() {
    const std::vector<Path> in = {{{0, 0}, {1, 0}, {1, 1}, {0, 1}}};
    const std::vector<Path> out = decompose(in, 8, kWeld, kMinArea);
    check(out.size() == 1, "a square is one piece");
    check(all_valid(out, 8), "square piece valid");
    check(std::fabs(total_area(out) - 1) < 1e-4f, "square area kept");
}

void test_clockwise_concave_l() {
    // An L, clockwise.
    const std::vector<Path> in = {{{0, 0}, {0, 2}, {1, 2}, {1, 1}, {2, 1}, {2, 0}}};
    const std::vector<Path> out = decompose(in, 8, kWeld, kMinArea);
    check(out.size() >= 2, "an L needs two convex pieces");
    check(all_valid(out, 8), "L pieces valid");
    check(std::fabs(total_area(out) - 3) < 1e-4f, "L area kept");
    check(covered(out, {0.5f, 1.5f}) && covered(out, {1.5f, 0.5f}), "L arms covered");
    check(!covered(out, {1.5f, 1.5f}), "L notch empty");
}

void test_many_vertices_split() {
    // A 40-gon (convex): more than Box2D's 8 vertices, so several pieces.
    Path circle;
    for (int i = 0; i < 40; i++) {
        const float a = 2 * 3.14159265f * float(i) / 40;
        circle.push_back({std::cos(a), std::sin(a)});
    }
    const std::vector<Path> out = decompose({circle}, 8, kWeld, kMinArea);
    check(out.size() >= 6, "40-gon split into pieces of at most 8 vertices");
    check(all_valid(out, 8), "40-gon pieces valid");
    check(std::fabs(total_area(out) - signed_area(circle)) < 1e-3f, "40-gon area kept");
}

void test_hole() {
    // A 4x4 square with a 2x2 hole in the middle: two paths, as PolygonCollider2D stores them.
    const std::vector<Path> in = {{{0, 0}, {4, 0}, {4, 4}, {0, 4}}, {{1, 1}, {3, 1}, {3, 3}, {1, 3}}};
    DecomposeStats st;
    const std::vector<Path> out = decompose(in, 8, kWeld, kMinArea, &st);
    check(st.holes == 1, "inner path is a hole");
    check(all_valid(out, 8), "holed pieces valid");
    check(std::fabs(total_area(out) - 12) < 1e-3f, "holed area is 16 - 4");
    check(!covered(out, {2, 2}), "hole empty");
    check(covered(out, {0.5f, 2}) && covered(out, {3.5f, 2}) && covered(out, {2, 0.5f}), "ring covered");
}

void test_self_crossing() {
    // A bow tie: the outline crosses itself at (1, 1). Even-odd fill: both lobes are solid.
    const std::vector<Path> in = {{{0, 0}, {2, 2}, {2, 0}, {0, 2}}};
    DecomposeStats st;
    const std::vector<Path> out = decompose(in, 8, kWeld, kMinArea, &st);
    check(st.self_crossings == 1, "bow tie split once");
    check(all_valid(out, 8), "bow tie pieces valid");
    check(std::fabs(total_area(out) - 2) < 1e-3f, "bow tie area: two triangles of 1");
    check(covered(out, {0.3f, 1}) && covered(out, {1.7f, 1}), "both lobes covered");
    check(!covered(out, {1, 0.3f}), "between the lobes empty");
}

void test_degenerate() {
    const std::vector<Path> in = {
        {{0, 0}, {1, 0}, {2, 0}},                            // a line
        {{5, 5}, {5, 5}, {5.0001f, 5}},                      // a point
        {},                                                  // nothing
        {{0, 0}, {NAN, 1}, {1, 1}},                          // NaN
    };
    const std::vector<Path> out = decompose(in, 8, kWeld, kMinArea);
    check(out.empty(), "degenerate paths give no pieces");
    check(convex_hull({{0, 0}, {1, 1}, {2, 2}}, kWeld).empty(), "collinear hull is degenerate");
}

void test_spiky_concave() {
    // A comb: deep notches, many reflex vertices.
    Path comb = {{0, 0}, {10, 0}, {10, 3}};
    for (int i = 9; i >= 0; i--) {
        comb.push_back({float(i) + 0.75f, 3});
        comb.push_back({float(i) + 0.5f, 1});
        comb.push_back({float(i) + 0.25f, 3});
    }
    comb.push_back({0, 3});
    const std::vector<Path> out = decompose({comb}, 8, kWeld, kMinArea);
    check(all_valid(out, 8), "comb pieces valid");
    check(std::fabs(total_area(out) - signed_area(comb)) < 1e-3f, "comb area kept");
    check(!covered(out, {0.5f, 2.5f}), "a notch empty");
    check(covered(out, {0.1f, 2.5f}), "a tooth covered");
}

// An elliptic ring as one path, the way a script builds one every frame (Rubinite's EllipsePolygonCollider): the
// outer ellipse in +theta steps, then the inner one in -theta steps, 1 / theta + 1 points each, so both run one step
// past a full turn and cross themselves. Its triangles share a directed edge at the seam, which the convex merge
// takes the last polygon's for, as it always has.
Path ellipse_ring(float theta, float rx, float ry, float width) {
    const int n = int(1.0f / theta + 1.0f);
    const float step = 2 * 3.14159265f * theta;
    Path p;
    float a = 0;
    for (int i = 0; i < n; i++) {
        a += step;
        p.push_back({(rx + width / 2) * std::cos(a), (ry + width / 2) * std::sin(a)});
    }
    a = 0;
    for (int i = 0; i < n; i++) {
        a -= step;
        p.push_back({(rx - width / 2) * std::cos(a), (ry - width / 2) * std::sin(a)});
    }
    return p;
}

void test_ellipse_ring() {
    for (float theta : {0.04f, 0.01f}) {
        const std::vector<Path> out = decompose({ellipse_ring(theta, 3, 1.5f, 0.6f)}, 8, kWeld, kMinArea);
        check(all_valid(out, 8), "ring pieces valid");
        // The band between ellipses (3.3, 1.8) and (2.7, 1.2), less what the polygon's chords cut off.
        const float band = 3.14159265f * (3.3f * 1.8f - 2.7f * 1.2f);
        check(std::fabs(total_area(out) - band) < band * (theta > 0.02f ? 0.03f : 0.005f), "ring area kept");
        check(!covered(out, {0, 0}) && !covered(out, {2, 0}), "ring's middle empty");
        check(covered(out, {3, 0}) && covered(out, {0, 1.5f}) && covered(out, {-3, 0}) && covered(out, {0, -1.5f}),
              "ring covered all round");
    }
    // The merge's pieces for the 52-point ring: merging in a different order would change them.
    check(decompose({ellipse_ring(0.04f, 3, 1.5f, 0.6f)}, 8, kWeld, kMinArea).size() == 29, "52-point ring: 29 pieces");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_ellipse_ring();
    test_convex_square();
    test_clockwise_concave_l();
    test_many_vertices_split();
    test_hole();
    test_self_crossing();
    test_degenerate();
    test_spiky_concave();
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("physics2d geometry: all passed\n");
    return 0;
}
