// Polygon geometry for Physics2D colliders: Box2D only takes convex polygons of at most 8 vertices, while
// PolygonCollider2D paths are any outline the editor or a sprite produced (concave, with holes, sometimes
// self-crossing). Pure functions, no engine state: tests/physics2d/geometry_test.cpp checks them alone.
#pragma once

#include <vector>

namespace radical::physics2d::geom {

struct P {
    float x = 0, y = 0;
};
using Path = std::vector<P>;

float signed_area(const Path& p);  // > 0 counter-clockwise
bool point_in_polygon(const Path& poly, P pt);  // even-odd; points on an edge may go either way

// The convex hull of `pts`, counter-clockwise, with points closer than `weld` merged and collinear points dropped
// (the rules b2PolygonShape::Set applies). Fewer than 3 points when the points are degenerate.
Path convex_hull(const Path& pts, float weld);

struct DecomposeStats {
    int loops = 0;            // simple outlines after splitting self-crossing paths
    int self_crossings = 0;   // splits made at crossing edges
    int holes = 0;            // loops inside an odd number of others
    int triangles = 0;
    int forced_ears = 0;      // ears cut without a clean ear test (degenerate or touching outlines)
    int dropped = 0;          // pieces too small or degenerate to keep
};

// Splits a collider's paths into convex pieces of at most `max_vertices` vertices, counter-clockwise. Paths are
// filled even-odd, as Unity fills them: a path inside another is a hole. Self-crossing paths are split at their
// crossings first. `weld` is the distance under which points are one point; pieces whose area is under
// `min_area` are dropped. Every piece passes convex_hull(piece, weld) with 3 or more points.
std::vector<Path> decompose(const std::vector<Path>& paths, int max_vertices, float weld, float min_area,
                            DecomposeStats* stats = nullptr);

}  // namespace radical::physics2d::geom
