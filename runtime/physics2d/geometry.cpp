#include "physics2d/geometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace radical::physics2d::geom {

namespace {

float cross(P o, P a, P b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); }
float dist2(P a, P b) {
    const float dx = a.x - b.x, dy = a.y - b.y;
    return dx * dx + dy * dy;
}

// Consecutive points closer than `weld` merged, then points that add no area dropped, until nothing changes.
Path clean(const Path& in, float weld) {
    const float w2 = weld * weld;
    Path p;
    p.reserve(in.size());
    for (P v : in)
        if (std::isfinite(v.x) && std::isfinite(v.y) && (p.empty() || dist2(p.back(), v) > w2)) p.push_back(v);
    while (p.size() > 1 && dist2(p.front(), p.back()) <= w2) p.pop_back();
    for (bool changed = true; changed && p.size() >= 3;) {
        changed = false;
        Path q;
        q.reserve(p.size());
        const size_t n = p.size();
        for (size_t i = 0; i < n; i++) {
            const P a = q.empty() ? p[(i + n - 1) % n] : q.back();
            const P b = p[i], c = p[(i + 1) % n];
            const float len = std::sqrt(dist2(a, c));
            // b on the line a-c (collinear, or a spike folding back onto it): it adds no area.
            if (len <= weld ? dist2(a, b) <= w2 : std::fabs(cross(a, b, c)) <= weld * 0.01f * len) {
                changed = true;
                continue;
            }
            q.push_back(b);
        }
        p.swap(q);
    }
    return p;
}

// Proper crossing of segments a-b and c-d (not at an end point): the crossing point.
bool proper_crossing(P a, P b, P c, P d, P& x) {
    const float d1 = cross(c, d, a), d2 = cross(c, d, b), d3 = cross(a, b, c), d4 = cross(a, b, d);
    if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0))) {
        const float t = d1 / (d1 - d2);
        x = {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
        return true;
    }
    return false;
}

// A self-crossing outline cut at each crossing into simple loops.
void split_crossings(Path path, float weld, std::vector<Path>& out, int& splits, int& dropped) {
    std::vector<Path> stack;
    stack.push_back(std::move(path));
    int guard = 0;
    while (!stack.empty()) {
        const bool had_points = !stack.back().empty();
        Path q = clean(stack.back(), weld);
        stack.pop_back();
        if (q.size() < 3) {
            if (had_points) dropped++;
            continue;
        }
        const size_t n = q.size();
        bool split = false;
        for (size_t i = 0; i < n && !split; i++) {
            for (size_t j = i + 2; j < n && !split; j++) {
                if (i == 0 && j == n - 1) continue;  // neighbours through the closing edge
                P x;
                if (!proper_crossing(q[i], q[(i + 1) % n], q[j], q[(j + 1) % n], x)) continue;
                split = true;
                if (++guard > 4096) {  // pathological input: keep what there is
                    out.push_back(q);
                    break;
                }
                Path a(q.begin(), q.begin() + std::ptrdiff_t(i + 1));
                a.push_back(x);
                a.insert(a.end(), q.begin() + std::ptrdiff_t(j + 1), q.end());
                Path b;
                b.push_back(x);
                b.insert(b.end(), q.begin() + std::ptrdiff_t(i + 1), q.begin() + std::ptrdiff_t(j + 1));
                stack.push_back(std::move(a));
                stack.push_back(std::move(b));
                splits++;
            }
        }
        if (!split) out.push_back(std::move(q));
    }
}

bool in_triangle(P p, P a, P b, P c) {
    // Either winding; points on an edge count as inside.
    const float c1 = cross(a, b, p), c2 = cross(b, c, p), c3 = cross(c, a, p);
    const bool neg = c1 < 0 || c2 < 0 || c3 < 0;
    const bool pos = c1 > 0 || c2 > 0 || c3 > 0;
    return !(neg && pos);
}

bool same_point(P a, P b) { return a.x == b.x && a.y == b.y; }

// Joins holes (clockwise) to an outline (counter-clockwise) through bridges to a visible vertex, so the result is
// one polygon (with each bridge walked twice) ear clipping can cut (D. Eberly, "Triangulation by Ear Clipping").
Path merge_holes(Path outer, std::vector<Path> holes) {
    auto max_x = [](const Path& h) {
        size_t m = 0;
        for (size_t i = 1; i < h.size(); i++)
            if (h[i].x > h[m].x || (h[i].x == h[m].x && h[i].y < h[m].y)) m = i;
        return m;
    };
    std::sort(holes.begin(), holes.end(),
              [&](const Path& a, const Path& b) { return a[max_x(a)].x > b[max_x(b)].x; });
    for (const Path& h : holes) {
        const size_t mi = max_x(h);
        const P m = h[mi];
        const size_t n = outer.size();
        float best = std::numeric_limits<float>::infinity();
        size_t edge = n;
        P hit{};
        for (size_t i = 0; i < n; i++) {
            const P a = outer[i], b = outer[(i + 1) % n];
            if (a.y == b.y || std::min(a.y, b.y) > m.y || std::max(a.y, b.y) < m.y) continue;
            const float t = (m.y - a.y) / (b.y - a.y);
            const float x = a.x + t * (b.x - a.x);
            if (x < m.x || x - m.x >= best) continue;
            best = x - m.x;
            edge = i;
            hit = {x, m.y};
        }
        if (edge == n) continue;  // not inside the outline after all: ignore the hole
        const size_t e1 = (edge + 1) % n;
        size_t pick = outer[edge].x > outer[e1].x ? edge : e1;
        if (same_point(hit, outer[edge])) {
            pick = edge;
        } else if (same_point(hit, outer[e1])) {
            pick = e1;
        } else {
            // A reflex vertex inside the triangle (m, hit, candidate) would block the bridge: take the one closest
            // in angle to the ray instead.
            const P cand = outer[pick];
            float best_sin = std::numeric_limits<float>::infinity(), best_d = best_sin;
            for (size_t k = 0; k < n; k++) {
                if (k == pick) continue;
                const P v = outer[k];
                if (cross(outer[(k + n - 1) % n], v, outer[(k + 1) % n]) >= 0) continue;  // convex
                if (!in_triangle(v, m, hit, cand)) continue;
                const float dx = v.x - m.x, dy = v.y - m.y;
                const float d = dx * dx + dy * dy;
                if (d <= 0) continue;
                const float s = std::fabs(dy) / std::sqrt(d);
                if (s < best_sin - 1e-6f || (std::fabs(s - best_sin) <= 1e-6f && d < best_d)) {
                    best_sin = s;
                    best_d = d;
                    pick = k;
                }
            }
        }
        Path merged;
        merged.reserve(n + h.size() + 2);
        merged.insert(merged.end(), outer.begin(), outer.begin() + std::ptrdiff_t(pick + 1));
        for (size_t k = 0; k <= h.size(); k++) merged.push_back(h[(mi + k) % h.size()]);
        merged.push_back(outer[pick]);
        merged.insert(merged.end(), outer.begin() + std::ptrdiff_t(pick + 1), outer.end());
        outer.swap(merged);
    }
    return outer;
}

using Tri = std::array<int, 3>;

// Ear clipping of a counter-clockwise polygon into triangles (indices into poly).
void ear_clip(const Path& poly, std::vector<Tri>& tris, int& forced) {
    std::vector<int> idx(poly.size());
    for (size_t i = 0; i < idx.size(); i++) idx[i] = int(i);
    size_t start = 0;
    while (idx.size() > 3) {
        const size_t n = idx.size();
        bool cut = false;
        for (size_t s = 0; s < n; s++) {
            const size_t k = (start + s) % n;
            const int a = idx[(k + n - 1) % n], b = idx[k], c = idx[(k + 1) % n];
            const P pa = poly[size_t(a)], pb = poly[size_t(b)], pc = poly[size_t(c)];
            if (cross(pa, pb, pc) <= 0) continue;  // reflex or flat
            bool blocked = false;
            for (int v : idx) {
                if (v == a || v == b || v == c) continue;
                const P pv = poly[size_t(v)];
                if (same_point(pv, pa) || same_point(pv, pb) || same_point(pv, pc)) continue;  // a bridge's twin
                if (in_triangle(pv, pa, pb, pc)) {
                    blocked = true;
                    break;
                }
            }
            if (blocked) continue;
            tris.push_back({a, b, c});
            idx.erase(idx.begin() + std::ptrdiff_t(k));
            start = k % idx.size();
            cut = true;
            break;
        }
        if (cut) continue;
        // No clean ear (touching or overlapping outlines): cut the flattest corner so the clipping goes on.
        size_t best = 0;
        float best_c = std::numeric_limits<float>::infinity();
        for (size_t k = 0; k < n; k++) {
            const float cr = std::fabs(cross(poly[size_t(idx[(k + n - 1) % n])], poly[size_t(idx[k])],
                                             poly[size_t(idx[(k + 1) % n])]));
            if (cr < best_c) {
                best_c = cr;
                best = k;
            }
        }
        const int a = idx[(best + n - 1) % n], b = idx[best], c = idx[(best + 1) % n];
        if (cross(poly[size_t(a)], poly[size_t(b)], poly[size_t(c)]) > 0) tris.push_back({a, b, c});
        idx.erase(idx.begin() + std::ptrdiff_t(best));
        start = best % idx.size();
        forced++;
    }
    if (idx.size() == 3 && cross(poly[size_t(idx[0])], poly[size_t(idx[1])], poly[size_t(idx[2])]) > 0)
        tris.push_back({idx[0], idx[1], idx[2]});
}

bool convex(const Path& poly, const int* ids, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (cross(poly[size_t(ids[(i + n - 1) % n])], poly[size_t(ids[i])], poly[size_t(ids[(i + 1) % n])]) < -1e-9f)
            return false;
    return true;
}

// a (na points, whose edge e is u->v) and b (nb points, whose edge f is v->u) joined across that edge into m: v ... u
// of a, then b's points after u and before v. Returns m's size.
size_t join_across(const int* a, size_t na, size_t e, const int* b, size_t nb, size_t f, int* m) {
    size_t n = 0;
    for (size_t k = 0; k < na; k++) m[n++] = a[(e + 1 + k) % na];  // v ... u
    for (size_t k = 2; k < nb; k++) m[n++] = b[(f + k) % nb];      // after u, before v
    return n;
}

// Hertel-Mehlhorn: triangles sharing an edge merged while the result stays convex and small enough.
//
// Each polygon in turn, each of its edges in turn: the first edge whose neighbour across it can be merged with it is
// merged, and the merged polygon is scanned again from its first edge. That neighbour is the polygon with the
// reverse edge, the last one in the list when several have it (an outline whose bridges or seams overlap gives a
// few). A polygon scanned without a merge is not scanned again while its neighbours only grow: a merge adds points
// and makes the angles at the shared edge's ends larger, so in exact arithmetic it is no more convex. Rescanning
// from the first polygon happens only when a merge changes which polygon owns an edge that another polygon has
// too. With float tolerance a near-collinear vertex can flip that test, so in rare cases (~0.08% of fuzzed
// outlines) the pieces or their order differ from rescanning every polygon after each merge; both are valid. The table of edge owners is made once and updated in place,
// not rebuilt for each merge: EllipsePolygonCollider sets a 52-point ring every frame, 50 triangles and 21 merges.
// The merged polygons, in one buffer: polygon p's points are ids[p * stride ...], size[p] of them (0: merged away).
struct Merged {
    size_t stride = 0;
    std::vector<int> ids;
    std::vector<uint8_t> size;
    const int* at(size_t p) const { return ids.data() + p * stride; }
    int* at(size_t p) { return ids.data() + p * stride; }
};

void merge_convex(const Path& poly, const std::vector<Tri>& tris, int max_vertices, Merged& out) {
    // A polygon never has more than max_vertices points (or 3, a triangle), and its size fits a byte below 256.
    out.stride = size_t(std::clamp(max_vertices, 3, 255));
    out.ids.assign(tris.size() * out.stride, 0);
    out.size.assign(tris.size(), 3);
    for (size_t p = 0; p < tris.size(); p++)
        for (size_t k = 0; k < 3; k++) out.at(p)[k] = tris[p][k];
    std::vector<int> joined(2 * out.stride);

    // One slot per edge of a polygon, by start point: start[u] .. start[u + 1] hold the edges from u, with the
    // polygon that has each (-1 once merged away). A merge makes no edge, so the table is sized once.
    const size_t np = poly.size();
    std::vector<int> start(np + 1, 0);
    for (const Tri& t : tris)
        for (int u : t) start[size_t(u) + 1]++;
    for (size_t i = 0; i < np; i++) start[i + 1] += start[i];
    const size_t edges = size_t(start[np]);
    std::vector<int> edge_to(edges), edge_owner(edges);
    {
        std::vector<int> fill(start.begin(), start.end() - 1);
        for (size_t p = 0; p < tris.size(); p++)
            for (size_t e = 0; e < 3; e++) {
                const int s = fill[size_t(tris[p][e])]++;
                edge_to[size_t(s)] = tris[p][(e + 1) % 3];
                edge_owner[size_t(s)] = int(p);
            }
    }
    // The last polygon with edge u->v (-1: none).
    auto owner_of = [&](int u, int v) {
        int best = -1;
        for (int s = start[size_t(u)]; s < start[size_t(u) + 1]; s++)
            if (edge_to[size_t(s)] == v && edge_owner[size_t(s)] >= 0) best = std::max(best, edge_owner[size_t(s)]);
        return best;
    };
    // Gives polygon `from`'s edge u->v to `to` (-1: drops it); true if another polygon has that edge too.
    auto move_edge = [&](int u, int v, int from, int to) {
        bool shared = false, moved = false;
        for (int s = start[size_t(u)]; s < start[size_t(u) + 1]; s++) {
            if (edge_to[size_t(s)] != v || edge_owner[size_t(s)] < 0) continue;
            if (!moved && edge_owner[size_t(s)] == from) {
                edge_owner[size_t(s)] = to;
                moved = true;
            } else {
                shared = true;
            }
        }
        return shared;
    };

    for (size_t p = 0; p < tris.size(); p++) {
        for (size_t e = 0; e < out.size[p];) {
            const int* a = out.at(p);
            const size_t na = out.size[p];
            const int u = a[e], v = a[(e + 1) % na];
            const int owner = owner_of(v, u);
            if (owner < 0 || size_t(owner) == p) {
                e++;
                continue;
            }
            const size_t q = size_t(owner);
            const int* b = out.at(q);
            const size_t nb = out.size[q];
            if (na + nb - 2 > size_t(max_vertices)) {
                e++;
                continue;
            }
            size_t f = nb;  // the last v->u in b, as the first form's table kept
            for (size_t k = 0; k < nb; k++)
                if (b[k] == v && b[(k + 1) % nb] == u) f = k;
            const size_t nm = join_across(a, na, e, b, nb, f, joined.data());
            if (!convex(poly, joined.data(), nm)) {
                e++;
                continue;
            }
            bool restart = move_edge(u, v, int(p), -1);
            restart |= move_edge(v, u, int(q), -1);
            for (size_t k = 0; k < nb; k++)
                if (k != f) restart |= move_edge(b[k], b[(k + 1) % nb], int(q), int(p));
            std::copy(joined.data(), joined.data() + nm, out.at(p));
            out.size[p] = uint8_t(nm);
            out.size[q] = 0;
            e = 0;
            if (restart) {  // an edge's owner may now be another polygon: scan everything again
                p = size_t(-1);
                break;
            }
        }
    }
}

// convex_hull of pts[0 .. n), into out, with ps as scratch (both reused, so a caller in a loop allocates nothing).
void convex_hull_into(const P* pts, size_t n, float weld, Path& ps, Path& out) {
    ps.clear();
    out.clear();
    for (size_t j = 0; j < n; j++) {
        const P v = pts[j];
        bool unique = std::isfinite(v.x) && std::isfinite(v.y);
        for (P u : ps)
            if (dist2(u, v) < weld * weld) {
                unique = false;
                break;
            }
        if (unique) ps.push_back(v);
    }
    if (ps.size() < 3) return;
    std::sort(ps.begin(), ps.end(), [](P a, P b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    out.resize(2 * ps.size());
    size_t k = 0;
    for (size_t i = 0; i < ps.size(); i++) {
        while (k >= 2 && cross(out[k - 2], out[k - 1], ps[i]) <= 0) k--;
        out[k++] = ps[i];
    }
    for (size_t i = ps.size() - 1, t = k + 1; i > 0; i--) {
        while (k >= t && cross(out[k - 2], out[k - 1], ps[i - 1]) <= 0) k--;
        out[k++] = ps[i - 1];
    }
    out.resize(k > 0 ? k - 1 : 0);
    if (out.size() < 3) out.clear();
}

}  // namespace

float signed_area(const Path& p) {
    double a = 0;
    for (size_t i = 0, n = p.size(); i < n; i++) {
        const P u = p[i], v = p[(i + 1) % n];
        a += double(u.x) * v.y - double(v.x) * u.y;
    }
    return float(a * 0.5);
}

bool point_in_polygon(const Path& poly, P pt) {
    bool in = false;
    for (size_t i = 0, n = poly.size(), j = n - 1; i < n; j = i++) {
        const P a = poly[i], b = poly[j];
        if ((a.y > pt.y) != (b.y > pt.y) && pt.x < (b.x - a.x) * (pt.y - a.y) / (b.y - a.y) + a.x) in = !in;
    }
    return in;
}

Path convex_hull(const Path& pts, float weld) {
    Path ps, out;
    convex_hull_into(pts.data(), pts.size(), weld, ps, out);
    return out;
}

std::vector<Path> decompose(const std::vector<Path>& paths, int max_vertices, float weld, float min_area,
                            DecomposeStats* stats) {
    DecomposeStats st;
    std::vector<Path> loops;
    for (const Path& p : paths) {
        const size_t before = loops.size();
        split_crossings(p, weld, loops, st.self_crossings, st.dropped);
        auto kept_end = std::remove_if(
            loops.begin() + ptrdiff_t(before), loops.end(),
            [&](const Path& l) { return l.size() < 3 || std::fabs(signed_area(l)) < min_area; });
        const int removed = int(loops.end() - kept_end);
        loops.erase(kept_end, loops.end());
        if (removed > 0) st.dropped += removed;
    }
    st.loops = int(loops.size());

    // Even-odd fill: a loop inside an odd number of others is a hole of the smallest loop around it.
    const size_t n = loops.size();
    std::vector<float> area(n);
    for (size_t i = 0; i < n; i++) area[i] = std::fabs(signed_area(loops[i]));
    std::vector<int> depth(n, 0), parent(n, -1);
    for (size_t i = 0; i < n; i++) {
        float parent_area = std::numeric_limits<float>::infinity();
        for (size_t j = 0; j < n; j++) {
            if (i == j || area[j] <= area[i] || !point_in_polygon(loops[j], loops[i][0])) continue;
            depth[i]++;
            if (area[j] < parent_area) {
                parent_area = area[j];
                parent[i] = int(j);
            }
        }
    }
    std::vector<std::vector<Path>> holes_of(n);
    for (size_t i = 0; i < n; i++) {
        if (depth[i] % 2 == 0) {
            if (signed_area(loops[i]) < 0) std::reverse(loops[i].begin(), loops[i].end());
        } else if (parent[i] >= 0) {
            if (signed_area(loops[i]) > 0) std::reverse(loops[i].begin(), loops[i].end());
            holes_of[size_t(parent[i])].push_back(loops[i]);
            st.holes++;
        }
    }

    std::vector<Path> out;
    Merged merged;
    Path piece, scratch, hull;  // reused for every piece
    for (size_t i = 0; i < n; i++) {
        if (depth[i] % 2 != 0) continue;
        const Path poly = holes_of[i].empty() ? loops[i] : merge_holes(loops[i], holes_of[i]);
        std::vector<Tri> tris;
        tris.reserve(poly.size());
        ear_clip(poly, tris, st.forced_ears);
        st.triangles += int(tris.size());
        merge_convex(poly, tris, max_vertices, merged);
        for (size_t p = 0; p < merged.size.size(); p++) {
            if (merged.size[p] == 0) continue;
            piece.clear();
            for (size_t k = 0; k < merged.size[p]; k++) piece.push_back(poly[size_t(merged.at(p)[k])]);
            convex_hull_into(piece.data(), piece.size(), weld, scratch, hull);
            if (hull.size() < 3 || signed_area(hull) < min_area || hull.size() > size_t(max_vertices)) {
                st.dropped++;
                continue;
            }
            out.emplace_back(hull.begin(), hull.end());
        }
    }
    if (stats) *stats = st;
    return out;
}

}  // namespace radical::physics2d::geom
