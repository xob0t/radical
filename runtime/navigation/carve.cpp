// Subtract stationary boxes and capsules from the baked walkable surface.
// Conforming 2D boolean subtraction + monotone triangulation + convex merging
// eliminates T-junctions across carved corners and tile seams. Detour still
// performs projection, corridor search (including area costs) and string pulling.
#include "navigation/surface.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numeric>

#include "DetourAlloc.h"
#include "DetourCommon.h"
#include "core/log.h"

namespace radical::navigation {
namespace {

// Keep intersections in double precision until the new tiles are packed. The same
// seam can be split in opposite directions and at different points on either side.
struct Point { double x, y, z; };
using Polygon = std::vector<Point>;

constexpr double kPi = 3.14159265358979323846;

Point point(const float* p) { return {p[0], p[1], p[2]}; }

struct Plane {
    double x, y, z, limit;
    bool operator==(const Plane& other) const {
        return x == other.x && y == other.y && z == other.z && limit == other.limit;
    }
    double distance(Point p) const { return p.x*x + p.y*y + p.z*z - limit; }
};

struct Cutter {
    std::array<Plane, 10> planes{};
    int count = 0;
    int horizontal = 0;
    bool operator==(const Cutter& other) const {
        return count == other.count && std::equal(begin(), end(), other.begin());
    }
    const Plane* begin() const { return planes.data(); }
    const Plane* end() const { return planes.data() + count; }
};

// Precomputed unit normals for the circumscribed regular octagon used by Unity
// to carve capsule obstacles: (cos((2*k + 1) * pi/8), sin((2*k + 1) * pi/8)).
constexpr std::array<std::pair<double, double>, 8> kOctagonNormals = {{
    {0.92387953251128675613, 0.38268343236508977173},
    {0.38268343236508977173, 0.92387953251128675613},
    {-0.38268343236508977173, 0.92387953251128675613},
    {-0.92387953251128675613, 0.38268343236508977173},
    {-0.92387953251128675613, -0.38268343236508977173},
    {-0.38268343236508977173, -0.92387953251128675613},
    {0.38268343236508977173, -0.92387953251128675613},
    {0.92387953251128675613, -0.38268343236508977173},
}};

Cutter local_box(const Surface& s, const CarveBox& box) {
    const auto c = s.local(box.center);
    const auto q = s.rotation;
    const auto axis = rotate(Quaternion{-q.x, -q.y, -q.z, q.w} * box.rotation, {1, 0, 0});
    const double len = std::hypot(axis.x, axis.z);
    const double x = len > 0 ? axis.x / len : 1, z = len > 0 ? axis.z / len : 0;
    Cutter cutter;
    if (box.shape == 0) {
        // Unity carves capsules as a circumscribed regular octagon in XZ with inscribed radius r + agentRadius.
        const double r = double(box.half_extents.x) + s.radius;
        for (int k = 0; k < 8; ++k) {
            const double lx = kOctagonNormals[k].first, lz = kOctagonNormals[k].second;
            const double nx = lx * x - lz * z, nz = lx * z + lz * x;
            cutter.planes[k] = {nx, 0, nz, c.x * nx + c.z * nz + r};
        }
        cutter.horizontal = 8;
    } else {
        const double u = c.x*x + c.z*z, v = c.z*x - c.x*z;
        const double w = double(box.half_extents.x) + s.radius, d = double(box.half_extents.z) + s.radius;
        cutter.planes[0] = {x, 0, z, u+w};
        cutter.planes[1] = {-x, 0, -z, w-u};
        cutter.planes[2] = {-z, 0, x, v+d};
        cutter.planes[3] = {z, 0, -x, d-v};
        cutter.horizontal = 4;
    }
    // A foot position is blocked if the agent's vertical interval overlaps the obstacle.
    cutter.planes[cutter.horizontal] = {0, 1, 0, double(c.y) + box.half_extents.y};
    cutter.planes[cutter.horizontal + 1] = {0, -1, 0, box.half_extents.y - double(c.y) + s.height};
    cutter.count = cutter.horizontal + 2;
    return cutter;
}

bool overlaps(const Cutter& cutter, const dtMeshHeader& h) {
    for (const auto& plane : cutter) {
        const Point p{(plane.x < 0 ? h.bmax : h.bmin)[0], (plane.y < 0 ? h.bmax : h.bmin)[1],
                      (plane.z < 0 ? h.bmax : h.bmin)[2]};
        if (plane.distance(p) >= 0) return false;
    }
    return true;
}

// Positive for clockwise winding in XZ (Detour / Unity +Y normal).
double area2_cw(Point a, Point b, Point c) {
    return (b.x - a.x) * (a.z - c.z) - (b.z - a.z) * (a.x - c.x);
}

double area(const Polygon& p) {
    double a = 0;
    for (size_t i = 2; i < p.size(); ++i) a += area2_cw(p[0], p[i - 1], p[i]);
    return a;
}

// Interpolate height linearly on the plane of a planar polygon (flat or triangle).
struct HeightPlane {
    double base_x = 0, base_z = 0, base_y = 0, dy_dx = 0, dy_dz = 0;
    bool flat = true;

    static HeightPlane from(const Polygon& p) {
        HeightPlane hp;
        if (p.empty()) return hp;
        hp.base_x = p[0].x;
        hp.base_y = p[0].y;
        hp.base_z = p[0].z;
        bool all_same = true;
        for (size_t i = 1; i < p.size(); ++i) {
            if (p[i].y != p[0].y) {
                all_same = false;
                break;
            }
        }
        if (all_same || p.size() < 3) return hp;
        // Pick the triangle with largest XZ area for numerical stability.
        double best_det = 0;
        size_t bi = 1, bj = 2;
        for (size_t i = 1; i + 1 < p.size(); ++i) {
            for (size_t j = i + 1; j < p.size(); ++j) {
                const double det = (p[i].x - p[0].x) * (p[j].z - p[0].z) - (p[i].z - p[0].z) * (p[j].x - p[0].x);
                if (std::abs(det) > std::abs(best_det)) {
                    best_det = det;
                    bi = i;
                    bj = j;
                }
            }
        }
        if (std::abs(best_det) <= 1e-16) return hp;
        const double x1 = p[bi].x - p[0].x, z1 = p[bi].z - p[0].z, y1 = p[bi].y - p[0].y;
        const double x2 = p[bj].x - p[0].x, z2 = p[bj].z - p[0].z, y2 = p[bj].y - p[0].y;
        hp.dy_dx = (y1 * z2 - y2 * z1) / best_det;
        hp.dy_dz = (x1 * y2 - x2 * y1) / best_det;
        hp.flat = false;
        return hp;
    }

    double eval(double x, double z) const {
        return flat ? base_y : base_y + dy_dx * (x - base_x) + dy_dz * (z - base_z);
    }
};

// Clip a convex polygon to the inside of a Cutter (all planes <= 0).
Polygon clip_inside(const Polygon& subject, const Cutter& cutter) {
    Polygon cur = subject;
    Polygon next;
    for (const auto& plane : cutter) {
        if (cur.size() < 3) return {};
        next.clear();
        Point a = cur.back();
        double da = plane.distance(a);
        for (Point b : cur) {
            const double db = plane.distance(b);
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                const double t = da / (da - db);
                next.push_back({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t});
            }
            if (db <= 0) next.push_back(b);
            a = b;
            da = db;
        }
        cur.swap(next);
    }
    // Remove duplicate consecutive vertices.
    Polygon clean;
    for (Point p : cur) {
        if (clean.empty() || std::hypot(p.x - clean.back().x, p.z - clean.back().z) > 1e-9)
            clean.push_back(p);
    }
    while (clean.size() >= 2 && std::hypot(clean.front().x - clean.back().x, clean.front().z - clean.back().z) <= 1e-9)
        clean.pop_back();
    if (clean.size() < 3 || area(clean) <= 1e-12) return {};
    return clean;
}

// Test whether stepping from (mx, mz) in direction (nx, nz) enters convex CW polygon Q.
bool in_convex_side(const Polygon& q, double mx, double mz, double nx, double nz) {
    const size_t n = q.size();
    for (size_t i = 0; i < n; ++i) {
        const Point a = q[i], b = q[(i + 1) % n];
        // Outward normal of CW edge a->b is left normal (-dz, +dx).
        const double ex = -(b.z - a.z), ez = b.x - a.x;
        const double elen = std::hypot(ex, ez);
        if (elen <= 1e-12) continue;
        const double d = ((mx - a.x) * ex + (mz - a.z) * ez) / elen;
        if (d > 5e-6) return false;
        if (d >= -5e-6) {
            if (nx * ex + nz * ez >= 0) return false;
        }
    }
    return true;
}

bool point_in_polygon_xz(double px, double pz, const Polygon& poly) {
    bool inside = false;
    const size_t n = poly.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = poly[i].x, zi = poly[i].z;
        const double xj = poly[j].x, zj = poly[j].z;
        if (((zi > pz) != (zj > pz)) && (px < (xj - xi) * (pz - zi) / (zj - zi) + xi))
            inside = !inside;
    }
    return inside;
}

// Clean up duplicate and strictly collinear vertices on a loop.
Polygon simplify_loop(const Polygon& raw) {
    Polygon p;
    for (Point v : raw) {
        if (p.empty() || std::hypot(v.x - p.back().x, v.z - p.back().z) > 2e-6) p.push_back(v);
    }
    while (p.size() >= 2 && std::hypot(p.front().x - p.back().x, p.front().z - p.back().z) <= 2e-6)
        p.pop_back();
    bool removed = true;
    while (removed && p.size() > 3) {
        removed = false;
        for (size_t i = 0; i < p.size(); ++i) {
            const Point a = p[(i + p.size() - 1) % p.size()];
            const Point b = p[i];
            const Point c = p[(i + 1) % p.size()];
            const double abx = b.x - a.x, abz = b.z - a.z;
            const double bcx = c.x - b.x, bcz = c.z - b.z;
            const double l1 = std::hypot(abx, abz), l2 = std::hypot(bcx, bcz);
            if (l1 <= 1e-12 || l2 <= 1e-12) {
                p.erase(p.begin() + i);
                removed = true;
                break;
            }
            const double cross = std::abs(abx * bcz - abz * bcx);
            const double dot = abx * bcx + abz * bcz;
            if (cross <= 1e-6 * l1 * l2 && dot > 0) {
                p.erase(p.begin() + i);
                removed = true;
                break;
            }
        }
    }
    return p;
}

// Exact 2D boolean difference: subject \ union(holes_convex).
// Outputs regions, each consisting of [outer CW loop, hole0 CCW, hole1 CCW, ...].
struct Region {
    std::vector<Polygon> loops;  // loops[0] is outer CW; loops[1..] are holes CCW
};

std::vector<Region> boolean_difference(const Polygon& subject, const std::vector<Polygon>& holes_convex,
                                       const HeightPlane& hp) {
    struct Seg { Point a, b; };
    std::vector<Seg> raw_segs;
    auto add_poly_segs = [&](const Polygon& p) {
        for (size_t i = 0; i < p.size(); ++i) raw_segs.push_back({p[i], p[(i + 1) % p.size()]});
    };
    add_poly_segs(subject);
    for (const auto& h : holes_convex) add_poly_segs(h);

    // Subdivide every segment at all pairwise intersections and endpoints.
    std::vector<Point> verts;
    auto intern_vert = [&](double x, double z) -> int {
        for (size_t i = 0; i < verts.size(); ++i) {
            if (std::hypot(verts[i].x - x, verts[i].z - z) <= 2e-6) return int(i);
        }
        verts.push_back({x, hp.eval(x, z), z});
        return int(verts.size()) - 1;
    };

    std::vector<std::pair<int, int>> edges;
    std::vector<double> ts;
    for (size_t i = 0; i < raw_segs.size(); ++i) {
        const Point a = raw_segs[i].a, b = raw_segs[i].b;
        const double dx = b.x - a.x, dz = b.z - a.z;
        const double len = std::hypot(dx, dz);
        if (len <= 1e-10) continue;
        ts.clear();
        ts.push_back(0.0);
        ts.push_back(1.0);
        for (size_t j = 0; j < raw_segs.size(); ++j) {
            if (i == j) continue;
            const Point c = raw_segs[j].a, d = raw_segs[j].b;
            const double ex = d.x - c.x, ez = d.z - c.z;
            const double elen = std::hypot(ex, ez);
            if (elen <= 1e-10) continue;
            const double denom = dx * ez - dz * ex;
            if (std::abs(denom) > 1e-12 * len * elen) {
                const double t = ((c.x - a.x) * ez - (c.z - a.z) * ex) / denom;
                const double u = ((c.x - a.x) * dz - (c.z - a.z) * dx) / denom;
                if (t > -1e-9 && t < 1.0 + 1e-9 && u > -1e-9 && u < 1.0 + 1e-9) {
                    ts.push_back(std::clamp(t, 0.0, 1.0));
                }
            }
            // Project endpoints c and d onto segment (a, b) when nearly incident
            // (covers both parallel and slightly-skewed grazing segments).
            auto project = [&](Point q) {
                const double dist = std::abs((q.x - a.x) * dz - (q.z - a.z) * dx) / len;
                if (dist <= 2e-6) {
                    const double t = ((q.x - a.x) * dx + (q.z - a.z) * dz) / (len * len);
                    if (t > 0.0 && t < 1.0) ts.push_back(t);
                }
            };
            project(c);
            project(d);
        }
        std::sort(ts.begin(), ts.end());
        double prev_t = ts[0];
        for (size_t k = 1; k < ts.size(); ++k) {
            if ((ts[k] - prev_t) * len <= 2e-6) continue;
            const int u = intern_vert(a.x + dx * prev_t, a.z + dz * prev_t);
            const int v = intern_vert(a.x + dx * ts[k], a.z + dz * ts[k]);
            if (u != v) edges.push_back(u < v ? std::pair<int, int>{u, v} : std::pair<int, int>{v, u});
            prev_t = ts[k];
        }
    }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());

    // Keep directed half-edges where R is strictly on the right and !R on the left.
    auto in_R_side = [&](double mx, double mz, double nx, double nz) -> bool {
        if (!in_convex_side(subject, mx, mz, nx, nz)) return false;
        for (const auto& h : holes_convex)
            if (in_convex_side(h, mx, mz, nx, nz)) return false;
        return true;
    };

    struct HalfEdge { int u, v; };
    std::vector<HalfEdge> kept;
    for (auto [u, v] : edges) {
        const double mx = 0.5 * (verts[u].x + verts[v].x);
        const double mz = 0.5 * (verts[u].z + verts[v].z);
        const double dx = verts[v].x - verts[u].x;
        const double dz = verts[v].z - verts[u].z;
        const bool right_in = in_R_side(mx, mz, dz, -dx);
        const bool left_in = in_R_side(mx, mz, -dz, dx);
        if (right_in && !left_in) kept.push_back({u, v});
        else if (left_in && !right_in) kept.push_back({v, u});
    }
    if (kept.empty()) return {};

    // Extract minimal cycles by turning tightest toward the interior (smallest positive CCW angle from back).
    std::vector<std::vector<int>> outgoing(verts.size());
    for (size_t i = 0; i < kept.size(); ++i) outgoing[kept[i].u].push_back(int(i));
    std::vector<bool> used(kept.size(), false);
    std::vector<Polygon> outers, holes;
    for (size_t i = 0; i < kept.size(); ++i) {
        if (used[i]) continue;
        Polygon loop;
        int cur = int(i);
        while (!used[cur]) {
            used[cur] = true;
            const int u = kept[cur].u, v = kept[cur].v;
            loop.push_back(verts[u]);
            const double ang_back = std::atan2(verts[u].z - verts[v].z, verts[u].x - verts[v].x);
            int best = -1;
            double best_delta = 1e30;
            for (int next_e : outgoing[v]) {
                const int w = kept[next_e].v;
                const double ang_out = std::atan2(verts[w].z - verts[v].z, verts[w].x - verts[v].x);
                double delta = std::fmod(ang_out - ang_back, 2 * kPi);
                if (delta <= 1e-12) delta += 2 * kPi;
                if (delta < best_delta) {
                    best_delta = delta;
                    best = next_e;
                }
            }
            if (best < 0) break;
            cur = best;
        }
        loop = simplify_loop(loop);
        if (loop.size() < 3) continue;
        const double a = area(loop);
        if (a > 1e-12) outers.push_back(std::move(loop));
        else if (a < -1e-12) holes.push_back(std::move(loop));
    }

    std::vector<Region> regions;
    regions.reserve(outers.size());
    for (auto& o : outers) {
        Region r;
        r.loops.push_back(std::move(o));
        regions.push_back(std::move(r));
    }
    for (auto& h : holes) {
        // Assign each hole to the smallest-area outer loop enclosing it.
        int best = -1;
        double best_area = 1e30;
        for (size_t i = 0; i < regions.size(); ++i) {
            if (point_in_polygon_xz(h[0].x, h[0].z, regions[i].loops[0])) {
                const double a = area(regions[i].loops[0]);
                if (a < best_area) {
                    best_area = a;
                    best = int(i);
                }
            }
        }
        if (best >= 0) regions[best].loops.push_back(std::move(h));
    }
    return regions;
}

// Sweep-line monotone partitioning and triangulation along +X (matching libtess2).
// Orientation-preserving 90-deg CCW rotation maps (x, z) -> (u, v) = (-z, x),
// so sweeping increasing v sweeps left-to-right in +X.
bool monotone_triangulate(const Region& region, std::vector<std::array<Point, 3>>& tris) {
    struct V { Point p; double u, v; int nxt, prv; };
    std::vector<V> verts;
    for (const auto& loop : region.loops) {
        const int base = int(verts.size());
        const int m = int(loop.size());
        for (int i = 0; i < m; ++i) {
            const Point p = loop[i];
            verts.push_back({p, -p.z, p.x, base + (i + 1) % m, base + (i + m - 1) % m});
        }
    }
    const int n = int(verts.size());
    if (n < 3) return false;

    auto below = [&](int i, int j) {
        if (verts[i].v != verts[j].v) return verts[i].v < verts[j].v;
        if (verts[i].u != verts[j].u) return verts[i].u < verts[j].u;
        return i < j;
    };

    enum Type { kStart, kEnd, kSplit, kMerge, kReg };
    std::vector<Type> vtype(n, kReg);
    for (int i = 0; i < n; ++i) {
        const int p = verts[i].prv, q = verts[i].nxt;
        const bool bp = below(p, i), bq = below(q, i);
        const double turn = area2_cw(verts[p].p, verts[i].p, verts[q].p);
        if (!bp && !bq) vtype[i] = turn >= 0 ? kStart : kSplit;
        else if (bp && bq) vtype[i] = turn >= 0 ? kEnd : kMerge;
        else vtype[i] = kReg;
    }

    std::vector<int> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), below);

    struct Active { int edge_start; int helper; };
    std::vector<Active> active;
    std::vector<std::pair<int, int>> diags;

    auto find_active = [&](int e) -> int {
        for (size_t i = 0; i < active.size(); ++i)
            if (active[i].edge_start == e) return int(i);
        return -1;
    };
    auto edge_u_at_v = [&](int u, double v_query) {
        const auto& a = verts[u];
        const auto& b = verts[a.nxt];
        const double dv = b.v - a.v;
        if (std::abs(dv) <= 1e-14) return std::min(a.u, b.u);
        return a.u + (b.u - a.u) * ((v_query - a.v) / dv);
    };
    auto find_left_edge = [&](int v) -> int {
        const double vu = verts[v].u, vv = verts[v].v;
        int best = -1;
        double best_u = -1e30;
        for (size_t i = 0; i < active.size(); ++i) {
            if (active[i].edge_start == v) continue;
            const double eu = edge_u_at_v(active[i].edge_start, vv);
            if (eu <= vu + 1e-8 && eu > best_u) {
                best_u = eu;
                best = int(i);
            }
        }
        return best;
    };

    for (int v : order) {
        const Type t = vtype[v];
        if (t == kStart) {
            active.push_back({v, v});
        } else if (t == kEnd) {
            const int idx = find_active(verts[v].prv);
            if (idx >= 0) {
                if (vtype[active[idx].helper] == kMerge) diags.push_back({v, active[idx].helper});
                active.erase(active.begin() + idx);
            }
        } else if (t == kSplit) {
            const int idx = find_left_edge(v);
            if (idx < 0) return false;
            diags.push_back({v, active[idx].helper});
            active[idx].helper = v;
            active.push_back({v, v});
        } else if (t == kMerge) {
            const int e_idx = find_active(verts[v].prv);
            if (e_idx >= 0) {
                if (vtype[active[e_idx].helper] == kMerge) diags.push_back({v, active[e_idx].helper});
                active.erase(active.begin() + e_idx);
            }
            const int idx = find_left_edge(v);
            if (idx < 0) return false;
            if (vtype[active[idx].helper] == kMerge) diags.push_back({v, active[idx].helper});
            active[idx].helper = v;
        } else {
            if (below(verts[v].prv, v)) {
                const int e_idx = find_active(verts[v].prv);
                if (e_idx >= 0) {
                    if (vtype[active[e_idx].helper] == kMerge) diags.push_back({v, active[e_idx].helper});
                    active.erase(active.begin() + e_idx);
                }
                active.push_back({v, v});
            } else {
                const int idx = find_left_edge(v);
                if (idx < 0) return false;
                if (vtype[active[idx].helper] == kMerge) diags.push_back({v, active[idx].helper});
                active[idx].helper = v;
            }
        }
    }

    // Split into monotone faces via directed half-edges.
    struct HE { int u, v; };
    std::vector<HE> hes;
    hes.reserve(n + 2 * diags.size());
    for (int i = 0; i < n; ++i) hes.push_back({i, verts[i].nxt});
    for (auto [a, b] : diags) {
        hes.push_back({a, b});
        hes.push_back({b, a});
    }
    std::vector<std::vector<int>> out_adj(n);
    for (size_t i = 0; i < hes.size(); ++i) out_adj[hes[i].u].push_back(int(i));
    std::vector<bool> used(hes.size(), false);
    std::vector<std::vector<int>> faces;
    for (size_t i = 0; i < hes.size(); ++i) {
        if (used[i]) continue;
        std::vector<int> face;
        int cur = int(i);
        while (!used[cur]) {
            used[cur] = true;
            const int u = hes[cur].u, v = hes[cur].v;
            face.push_back(u);
            const double ang_back = std::atan2(verts[u].p.z - verts[v].p.z, verts[u].p.x - verts[v].p.x);
            int best = -1;
            double best_d = 1e30;
            for (int e_idx : out_adj[v]) {
                const int w = hes[e_idx].v;
                const double ang_out = std::atan2(verts[w].p.z - verts[v].p.z, verts[w].p.x - verts[v].p.x);
                double d = std::fmod(ang_out - ang_back, 2 * kPi);
                if (d <= 1e-12) d += 2 * kPi;
                if (d < best_d) {
                    best_d = d;
                    best = e_idx;
                }
            }
            if (best < 0) break;
            cur = best;
        }
        if (face.size() >= 3) {
            double a = 0;
            for (size_t k = 2; k < face.size(); ++k)
                a += area2_cw(verts[face[0]].p, verts[face[k - 1]].p, verts[face[k]].p);
            if (a > 1e-12) faces.push_back(std::move(face));
        }
    }

    // Triangulate each monotone face.
    std::vector<std::array<Point, 3>> out;
    for (const auto& face : faces) {
        const int m = int(face.size());
        if (m == 3) {
            out.push_back({verts[face[0]].p, verts[face[1]].p, verts[face[2]].p});
            continue;
        }
        int bot = 0, top = 0;
        for (int k = 1; k < m; ++k) {
            if (below(face[k], face[bot])) bot = k;
            if (below(face[top], face[k])) top = k;
        }
        std::vector<int> side(m, 0);
        for (int k = (bot + m - 1) % m; k != top; k = (k + m - 1) % m) side[k] = 1;

        std::vector<int> seq(m);
        std::iota(seq.begin(), seq.end(), 0);
        std::sort(seq.begin(), seq.end(), [&](int a, int b) { return below(face[a], face[b]); });

        auto emit_cw = [&](Point a, Point b, Point c) {
            const double ar = area2_cw(a, b, c);
            if (ar > 1e-12) out.push_back({a, b, c});
            else if (ar < -1e-12) out.push_back({a, c, b});
        };

        std::vector<int> stack{seq[0], seq[1]};
        for (int j = 2; j < m - 1; ++j) {
            const int u = seq[j];
            if (side[u] != side[stack.back()]) {
                while (stack.size() > 1) {
                    const int a = stack.back();
                    stack.pop_back();
                    const int b = stack.back();
                    emit_cw(verts[face[b]].p, verts[face[a]].p, verts[face[u]].p);
                }
                stack.clear();
                stack.push_back(seq[j - 1]);
                stack.push_back(u);
            } else {
                int last = stack.back();
                stack.pop_back();
                while (!stack.empty()) {
                    const int prev = stack.back();
                    const bool ok = side[u] == 0
                        ? area2_cw(verts[face[prev]].p, verts[face[last]].p, verts[face[u]].p) > 1e-12
                        : area2_cw(verts[face[u]].p, verts[face[last]].p, verts[face[prev]].p) > 1e-12;
                    if (!ok) break;
                    emit_cw(verts[face[prev]].p, verts[face[last]].p, verts[face[u]].p);
                    last = prev;
                    stack.pop_back();
                }
                stack.push_back(last);
                stack.push_back(u);
            }
        }
        const int u = seq.back();
        while (stack.size() > 1) {
            const int a = stack.back();
            stack.pop_back();
            const int b = stack.back();
            emit_cw(verts[face[u]].p, verts[face[a]].p, verts[face[b]].p);
        }
    }

    // Verify area conservation.
    double expected_area = 0;
    for (const auto& l : region.loops) expected_area += area(l);
    double got_area = 0;
    for (const auto& t : out) got_area += area2_cw(t[0], t[1], t[2]);
    if (std::abs(got_area - expected_area) > std::max(1e-4, 1e-3 * expected_area)) return false;
    tris.insert(tris.end(), out.begin(), out.end());
    return true;
}

// Merge adjacent triangles into convex polygons up to DT_VERTS_PER_POLYGON (6).
std::vector<Polygon> merge_convex(const std::vector<std::array<Point, 3>>& tris) {
    std::vector<Polygon> polys;
    polys.reserve(tris.size());
    for (const auto& t : tris) polys.push_back({t[0], t[1], t[2]});
    auto same_pt = [](Point a, Point b) {
        return std::abs(a.x - b.x) <= 1e-7 && std::abs(a.z - b.z) <= 1e-7;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < polys.size() && !changed; ++i) {
            for (size_t j = i + 1; j < polys.size() && !changed; ++j) {
                const auto& pi = polys[i];
                const auto& pj = polys[j];
                if (pi.size() + pj.size() - 2 > DT_VERTS_PER_POLYGON) continue;
                int ei = -1, ej = -1;
                for (size_t a = 0; a < pi.size() && ei < 0; ++a) {
                    const Point p0 = pi[a], p1 = pi[(a + 1) % pi.size()];
                    for (size_t b = 0; b < pj.size(); ++b) {
                        if (same_pt(pj[b], p1) && same_pt(pj[(b + 1) % pj.size()], p0)) {
                            ei = int(a);
                            ej = int(b);
                            break;
                        }
                    }
                }
                if (ei < 0) continue;
                const size_t ni = pi.size(), nj = pj.size();
                const Point a_prev = pi[(ei + ni - 1) % ni];
                const Point a_pt = pi[ei];
                const Point a_next = pj[(ej + 2) % nj];
                const Point b_prev = pj[(ej + nj - 1) % nj];
                const Point b_pt = pi[(ei + 1) % ni];
                const Point b_next = pi[(ei + 2) % ni];
                if (area2_cw(a_prev, a_pt, a_next) >= -1e-9 && area2_cw(b_prev, b_pt, b_next) >= -1e-9) {
                    Polygon merged;
                    merged.reserve(ni + nj - 2);
                    for (size_t k = 0; k < ni; ++k) {
                        const size_t idx = (ei + 1 + k) % ni;
                        merged.push_back(pi[idx]);
                        if (int(idx) == ei) {
                            for (size_t m = 1; m + 1 < nj; ++m)
                                merged.push_back(pj[(ej + 1 + m) % nj]);
                        }
                    }
                    polys[i] = std::move(merged);
                    polys.erase(polys.begin() + j);
                    changed = true;
                }
            }
        }
    }
    // Rotate each convex polygon to start at its lexicographically smallest (x, z)
    // vertex so fan triangulation and edge-ordered portal links are independent of
    // arbitrary merge diagonal order.
    for (auto& poly : polys) {
        if (poly.size() < 2) continue;
        auto best = std::min_element(poly.begin(), poly.end(), [](Point a, Point b) {
            if (std::abs(a.x - b.x) > 1e-7) return a.x < b.x;
            return a.z < b.z;
        });
        std::rotate(poly.begin(), best, poly.end());
    }
    return polys;
}

// Fallback half-plane subtraction if monotone triangulation hits a degenerate case.
bool subtract_planes(const Polygon& p, const Cutter& box, std::vector<Polygon>& result) {
    for (const auto& plane : box)
        if (std::none_of(p.begin(), p.end(), [&](Point a) { return plane.distance(a) < 0; })) return false;
    const auto before = result.size();
    Polygon rest = p;
    for (const auto& plane : box) {
        Polygon inside, outside;
        Point a = rest.back();
        double da = plane.distance(a);
        for (Point b : rest) {
            const double db = plane.distance(b);
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                const double t = da / (da - db);
                const Point cut{a.x + (b.x-a.x)*t, a.y + (b.y-a.y)*t, a.z + (b.z-a.z)*t};
                inside.push_back(cut);
                outside.push_back(cut);
            }
            if (db <= 0) inside.push_back(b);
            if (db >= 0) outside.push_back(b);
            a = b;
            da = db;
        }
        if (area(inside) <= 1e-12) {
            result.resize(before);
            return false;
        }
        if (area(outside) > 1e-12) result.push_back(std::move(outside));
        rest = std::move(inside);
    }
    return true;
}

bool carve_convex_face(const Polygon& face, const std::vector<Cutter>& boxes, std::vector<Polygon>& out_pieces) {
    std::vector<Polygon> holes;
    for (const auto& box : boxes) {
        Polygon h = clip_inside(face, box);
        if (!h.empty()) holes.push_back(std::move(h));
    }
    if (holes.empty()) return false;

    const HeightPlane hp = HeightPlane::from(face);
    const auto regions = boolean_difference(face, holes, hp);
    std::vector<std::array<Point, 3>> tris;
    bool ok = true;
    for (const auto& r : regions) {
        if (!monotone_triangulate(r, tris)) {
            ok = false;
            break;
        }
    }
    if (ok) {
        auto merged = merge_convex(tris);
        for (auto& m : merged) out_pieces.push_back(std::move(m));
        return true;
    }

    // Degenerate fallback: half-plane subtraction.
    std::vector<Polygon> pieces{face}, next;
    for (const auto& box : boxes) {
        next.clear();
        for (auto& p : pieces) {
            if (!subtract_planes(p, box, next)) next.push_back(std::move(p));
        }
        pieces.swap(next);
    }
    for (auto& p : pieces) {
        while (p.size() > DT_VERTS_PER_POLYGON) {
            out_pieces.push_back(Polygon(p.begin(), p.begin() + DT_VERTS_PER_POLYGON));
            p.erase(p.begin() + 1, p.begin() + DT_VERTS_PER_POLYGON - 1);
        }
        out_pieces.push_back(std::move(p));
    }
    return true;
}

struct Piece {
    Polygon vertices;
    int source;
    bool original;
};

struct Tile {
    const dtMeshTile* baked;
    std::vector<Piece> pieces;
    std::vector<size_t> first;  // piece range for each baked polygon
    dtTileRef base = 0;
    bool changed = false;
};

}  // namespace

struct CarveCache {
    struct Entry {
        std::vector<Cutter> cutters;
        std::vector<Piece> pieces;
    };
    // Precomputed local-space cutters for the active obstacle set (reused by path_clear()).
    std::vector<Cutter> cutters;
    // Per-baked-polygon carve cache indexed by tile_entry_base[tile] + poly.
    std::vector<Entry> entries;
    std::vector<size_t> tile_entry_base;
    std::vector<uint8_t> tile_was_cut;
    std::vector<uint8_t> tile_changed;
    std::vector<int> tile_poly_count;
    // Symmetric baked tile neighbor adjacency (computed once per Surface).
    std::vector<std::vector<int>> tile_neighbors;
    bool initialized = false;
};

namespace {

// Reject only when every hull and detail vertex lies outside the same
// half-space. A rotated box can reach past its centre's tile, and a detail
// triangle can rise above the baked hull.
bool may_cut(const dtMeshTile& tile, int index, const Cutter& cutter) {
    const auto& poly = tile.polys[index];
    const auto& detail = tile.detailMeshes[index];
    for (const auto& plane : cutter) {
        bool inside = false;
        for (int j = 0; j < poly.vertCount && !inside; ++j)
            inside = plane.distance(point(tile.verts + 3 * poly.verts[j])) <= 0;
        for (int j = 0; j < detail.vertCount && !inside; ++j)
            inside = plane.distance(point(tile.detailVerts + 3 * (detail.vertBase + j))) <= 0;
        if (!inside) return false;
    }
    return true;
}

bool clip_poly(Tile& out, int index, const std::vector<Cutter>& boxes) {
    const auto& tile = *out.baked;
    const auto& poly = tile.polys[index];
    const auto& detail = tile.detailMeshes[index];
    Polygon hull;
    hull.reserve(poly.vertCount);
    for (int j = 0; j < poly.vertCount; ++j) hull.push_back(point(tile.verts + 3 * poly.verts[j]));
    if (boxes.empty()) {
        out.pieces.push_back({std::move(hull), index, true});
        return false;
    }

    // Keep flat polygons whole. On slopes use the actual height field, including
    // extra detail vertices, so the top and bottom planes can split the walkable face.
    std::vector<Polygon> faces;
    if (!detail.vertCount && std::all_of(hull.begin(), hull.end(), [&](Point p) { return p.y == hull[0].y; })) {
        faces.push_back(hull);
    } else {
        for (int j = 0; j < detail.triCount; ++j) {
            const auto* t = tile.detailTris + 4 * (detail.triBase + j);
            Polygon tri;
            for (int k = 0; k < 3; ++k)
                tri.push_back(t[k] < poly.vertCount ? hull[t[k]] :
                    point(tile.detailVerts + 3 * (detail.vertBase + t[k] - poly.vertCount)));
            if (area(tri) < 0) std::swap(tri[1], tri[2]);
            if (area(tri) > 0) faces.push_back(std::move(tri));
        }
    }

    bool changed = false;
    std::vector<Polygon> carved_pieces;
    for (auto& face : faces) {
        std::vector<Polygon> sub;
        if (carve_convex_face(face, boxes, sub)) {
            changed = true;
            for (auto& s : sub) carved_pieces.push_back(std::move(s));
        } else {
            carved_pieces.push_back(std::move(face));
        }
    }
    if (!changed) {
        out.pieces.push_back({std::move(hull), index, true});
        return false;
    }
    for (auto& p : carved_pieces) out.pieces.push_back({std::move(p), index, false});
    return true;
}

// Find the common interval of oppositely directed edges. Tile seams quantized
// independently by Recast can differ by ~1e-6, so use a 1e-4 collinearity margin.
void connect(const Polygon& p, const Tile& target, int source, dtPolyRef self, std::vector<dtLink>& links,
             CarvedMesh& result) {
    for (size_t i = target.first[source]; i < target.first[source+1]; ++i) {
        const auto ref = target.base | dtPolyRef(i);
        if (ref == self) continue;
        const auto& other = target.pieces[i].vertices;
        for (size_t j = 0; j < p.size(); ++j) {
            const auto a = p[j], b = p[(j+1) % p.size()];
            const double x = b.x-a.x, z = b.z-a.z, len2 = x*x + z*z;
            if (len2 <= 1e-16) continue;
            auto aligned = [&](Point c) {
                const double cross = x*(c.z-a.z) - z*(c.x-a.x);
                return cross*cross <= 1e-8 * len2;
            };
            auto along = [&](Point c) { return ((c.x-a.x)*x + (c.z-a.z)*z) / len2; };
            for (size_t k = 0; k < other.size(); ++k) {
                const auto c = other[k], d = other[(k+1) % other.size()];
                if (!aligned(c) || !aligned(d)) continue;
                const double lo = std::max(0., along(d)), hi = std::min(1., along(c));
                if (hi - lo <= 1e-9) continue;
                const int first = lo <= 1e-5 ? 0 : int(std::ceil(lo*255 - 1e-7));
                const int last = hi >= 1.0 - 1e-5 ? 255 : int(std::floor(hi*255 + 1e-7));
                if (first > last) continue;
                // Side zero enables sub-edge limits in getPortalPoints without
                // giving the same polygon multiple search states.
                links.push_back({ref, DT_NULL_LINK, uint8_t(j), 0, uint8_t(first), uint8_t(last)});
                // getPolyWallSegments uses these rounded limits as the ends
                // of solid walls. Keep the two matching unrounded vertices
                // from the opposite edge, even when several portals abut.
                auto remember = [&](int limit, Point vertex, bool start) {
                    if (limit == 0 || limit == 255) return;
                    float v[3], from[]{float(a.x), 0, float(a.z)}, to[]{float(b.x), 0, float(b.z)};
                    dtVlerp(v, from, to, limit / 255.f);
                    const unsigned tile_idx = result.mesh.decodePolyIdTile(self);
                    const uint16_t poly_idx = uint16_t(result.mesh.decodePolyIdPoly(self));
                    result.wall_ends[tile_idx][poly_idx].push_back(
                        {{v[0], v[2]}, {float(vertex.x), float(vertex.z)}, start});
                };
                remember(first, d, false);
                remember(last, c, true);
            }
        }
    }
}

std::vector<dtLink> portals(const dtNavMesh& mesh, const Tile& tile, const std::vector<Tile>& tiles,
                            std::vector<unsigned>& heads, CarvedMesh& result) {
    std::vector<dtLink> links;
    for (size_t i = 0; i < tile.pieces.size(); ++i) {
        const auto& piece = tile.pieces[i];
        const auto self = tile.base | dtPolyRef(i);
        const size_t begin = links.size();
        connect(piece.vertices, tile, piece.source, self, links, result);
        // Only reconnect baked neighbours. Coincident edges of disconnected
        // islands (or stacked floors) must never open up just because we cut.
        const auto& poly = tile.baked->polys[piece.source];
        for (unsigned j = poly.firstLink; j != DT_NULL_LINK; j = tile.baked->links[j].next) {
            auto link = tile.baked->links[j];
            const auto& target = tiles[mesh.decodePolyIdTile(link.ref)];
            const auto index = mesh.decodePolyIdPoly(link.ref);
            const auto first = target.first[index];
            if (first == target.first[index+1]) continue;
            if (piece.original && target.pieces[first].original) {
                link.ref = target.base | dtPolyRef(first);
                links.push_back(link);
            } else {
                connect(piece.vertices, target, index, self, links, result);
            }
        }
        // Match Detour's connectIntLinks ordering (ascending polygon edge index)
        // rather than grouping same-source carved pieces ahead of baked neighbours.
        std::stable_sort(links.begin() + begin, links.end(),
                         [](const dtLink& a, const dtLink& b) { return a.edge < b.edge; });
        unsigned head = DT_NULL_LINK;
        for (size_t j = links.size(); j > begin; --j) {
            links[j-1].next = head;
            head = unsigned(j-1);
        }
        heads.push_back(head);
    }
    return links;
}

struct BVItem {
    unsigned short bmin[3];
    unsigned short bmax[3];
    int i;
};

void calc_bv_extents(const BVItem* items, int imin, int imax, unsigned short bmin[3], unsigned short bmax[3]) {
    for (int k = 0; k < 3; ++k) {
        bmin[k] = items[imin].bmin[k];
        bmax[k] = items[imin].bmax[k];
    }
    for (int i = imin + 1; i < imax; ++i) {
        for (int k = 0; k < 3; ++k) {
            if (items[i].bmin[k] < bmin[k]) bmin[k] = items[i].bmin[k];
            if (items[i].bmax[k] > bmax[k]) bmax[k] = items[i].bmax[k];
        }
    }
}

void subdivide_bv(BVItem* items, int imin, int imax, int& cur_node, dtBVNode* nodes) {
    const int inum = imax - imin;
    const int icur = cur_node;
    dtBVNode& node = nodes[cur_node++];
    if (inum == 1) {
        for (int k = 0; k < 3; ++k) {
            node.bmin[k] = items[imin].bmin[k];
            node.bmax[k] = items[imin].bmax[k];
        }
        node.i = items[imin].i;
        return;
    }
    calc_bv_extents(items, imin, imax, node.bmin, node.bmax);
    int axis = 0;
    unsigned short max_span = node.bmax[0] - node.bmin[0];
    if (node.bmax[1] - node.bmin[1] > max_span) {
        axis = 1;
        max_span = node.bmax[1] - node.bmin[1];
    }
    if (node.bmax[2] - node.bmin[2] > max_span) axis = 2;

    const int isplit = imin + inum / 2;
    std::nth_element(items + imin, items + isplit, items + imax, [axis](const BVItem& a, const BVItem& b) {
        if (a.bmin[axis] != b.bmin[axis]) return a.bmin[axis] < b.bmin[axis];
        return a.i < b.i;
    });
    subdivide_bv(items, imin, isplit, cur_node, nodes);
    subdivide_bv(items, isplit, imax, cur_node, nodes);
    node.i = -(cur_node - icur);
}

// Build a quantized Detour dtBVNode tree for a carved tile using conservative
// floor/ceil bounds over both polygon hull vertices and any extra detail vertices.
int build_bv_tree(const dtMeshHeader& h, const float* verts, const dtPoly* polys,
                  const dtPolyDetail* details, const float* extra, dtBVNode* nodes) {
    if (h.polyCount <= 0) return 0;
    std::vector<BVItem> items(h.polyCount);
    const float qfac = h.bvQuantFactor;
    for (int i = 0; i < h.polyCount; ++i) {
        const dtPoly& poly = polys[i];
        float pmin[3], pmax[3];
        const float* v0 = verts + 3 * poly.verts[0];
        dtVcopy(pmin, v0);
        dtVcopy(pmax, v0);
        for (int j = 1; j < poly.vertCount; ++j) {
            const float* v = verts + 3 * poly.verts[j];
            dtVmin(pmin, v);
            dtVmax(pmax, v);
        }
        const dtPolyDetail& d = details[i];
        for (int j = 0; j < d.vertCount; ++j) {
            const float* v = extra + 3 * (d.vertBase + j);
            dtVmin(pmin, v);
            dtVmax(pmax, v);
        }
        BVItem& it = items[i];
        it.i = i;
        for (int k = 0; k < 3; ++k) {
            const float pmin_c = dtClamp(pmin[k], h.bmin[k], h.bmax[k]);
            const float pmax_c = dtClamp(pmax[k], h.bmin[k], h.bmax[k]);
            const float lo = std::clamp(std::floor((pmin_c - h.bmin[k]) * qfac), 0.0f, 65535.0f);
            const float hi = std::clamp(std::ceil((pmax_c - h.bmin[k]) * qfac), 0.0f, 65535.0f);
            it.bmin[k] = static_cast<unsigned short>(lo);
            it.bmax[k] = static_cast<unsigned short>(hi);
        }
    }
    int cur_node = 0;
    subdivide_bv(items.data(), 0, h.polyCount, cur_node, nodes);
    return cur_node;
}

const dtMeshTile* tile_at(const dtNavMesh& mesh, int i) { return mesh.getTile(i); }
dtMeshTile* mutable_tile_at(dtNavMesh& mesh, int i) {
    return const_cast<dtMeshTile*>(static_cast<const dtNavMesh&>(mesh).getTile(i));
}

void finalize_tile_neis(dtMeshTile& active) {
    for (int i = 0; i < active.header->polyCount; ++i) {
        auto& poly = active.polys[i];
        std::fill_n(poly.neis, DT_VERTS_PER_POLYGON, 0);
        for (unsigned j = poly.firstLink; j != DT_NULL_LINK; j = active.links[j].next) {
            auto& link = active.links[j];
            // Use DT_EXT_LINK | 0xff so Detour's connectExtLinks ignores our explicit
            // links when an adjacent tile is later added incrementally, while wall/portal
            // queries (which test `neis[edge] & DT_EXT_LINK`) still treat the edge as a portal.
            // Note: tiles.cpp rejects layer != 0 so same-cell multi-layer connectExtLinks
            // (side == -1) cannot occur on decoded surfaces; zeroed neis on newly added tiles
            // and linksFreeList = DT_NULL_LINK provide defense-in-depth.
            poly.neis[link.edge] = DT_EXT_LINK | 0xff;
            if (link.side == 0xff) link.bmax = 255;
        }
    }
}

// Match the native addTile layout used by tiles.cpp. Retain the bake's shared
// vertices and detail data for uncut faces and append fans for new convex faces.
bool add_tile(QueryMesh& result, const Tile& tile, const std::vector<dtLink>& links,
              const std::vector<unsigned>& heads, bool has_ext_neighbors) {
    const auto& old = *tile.baked;
    dtMeshHeader h = *old.header;
    h.polyCount = h.detailMeshCount = h.offMeshBase = int(tile.pieces.size());
    const bool rebuild_bv = tile.changed && h.polyCount > 0;
    if (rebuild_bv) {
        float max_extent = 0.0f;
        for (int k = 0; k < 3; ++k) max_extent = std::max(max_extent, h.bmax[k] - h.bmin[k]);
        if (!std::isfinite(h.bvQuantFactor) || h.bvQuantFactor <= 0.0f ||
            max_extent * h.bvQuantFactor >= 65534.0f) {
            h.bvQuantFactor = (max_extent > 0.0f && std::isfinite(max_extent)) ? (65530.0f / max_extent) : 1.0f;
        }
        h.bvNodeCount = 2 * h.polyCount - 1;
    }
    // Leave modest link slack on tiles that border other tiles so future incremental
    // neighbor portal splits can update links in-place without reallocating the tile.
    const int link_slack = has_ext_neighbors ? 16 : 0;
    h.maxLinkCount = std::max(1, int(links.size()) + link_slack);
    for (const auto& p : tile.pieces) {
        if (p.original) continue;
        h.vertCount += int(p.vertices.size());
        h.detailTriCount += int(p.vertices.size()) - 2;
    }
    if (h.vertCount > UINT16_MAX) return false;
    const int header_size = dtAlign4(int(sizeof(dtMeshHeader)));
    const int verts_size = dtAlign4(12 * h.vertCount);
    const int polys_size = dtAlign4(int(sizeof(dtPoly)) * h.polyCount);
    const int links_size = dtAlign4(int(sizeof(dtLink)) * h.maxLinkCount);
    const int details_size = dtAlign4(int(sizeof(dtPolyDetail)) * h.detailMeshCount);
    const int extra_size = dtAlign4(12 * h.detailVertCount);
    const int tris_size = dtAlign4(4 * h.detailTriCount);
    const int bv_size = dtAlign4(int(sizeof(dtBVNode)) * h.bvNodeCount);
    const int size = header_size + verts_size + polys_size + links_size + details_size + extra_size + tris_size + bv_size;
    std::unique_ptr<unsigned char, decltype(&dtFree)> data(
        static_cast<unsigned char*>(dtAlloc(size, DT_ALLOC_PERM)), dtFree);
    if (!data) return false;
    std::memset(data.get(), 0, size);
    auto* out = data.get();
    *dtGetThenAdvanceBufferPointer<dtMeshHeader>(out, header_size) = h;
    auto* verts = dtGetThenAdvanceBufferPointer<float>(out, verts_size);
    auto* polys = dtGetThenAdvanceBufferPointer<dtPoly>(out, polys_size);
    auto* pool = dtGetThenAdvanceBufferPointer<dtLink>(out, links_size);
    auto* details = dtGetThenAdvanceBufferPointer<dtPolyDetail>(out, details_size);
    auto* extra = dtGetThenAdvanceBufferPointer<float>(out, extra_size);
    auto* tris = dtGetThenAdvanceBufferPointer<uint8_t>(out, tris_size);
    auto* bv = h.bvNodeCount ? dtGetThenAdvanceBufferPointer<dtBVNode>(out, bv_size) : nullptr;
    int nv = old.header->vertCount, nt = old.header->detailTriCount;
    std::memcpy(verts, old.verts, 12 * nv);
    std::memcpy(extra, old.detailVerts, 12 * h.detailVertCount);
    std::memcpy(tris, old.detailTris, 4 * nt);
    for (int i = 0; i < h.polyCount; ++i) {
        const auto& p = tile.pieces[i];
        auto& poly = polys[i];
        poly = old.polys[p.source];
        std::fill_n(poly.neis, DT_VERTS_PER_POLYGON, 0);
        if (p.original) {
            details[i] = old.detailMeshes[p.source];
            continue;
        }
        poly.vertCount = uint8_t(p.vertices.size());
        for (int j = 0; j < poly.vertCount; ++j) {
            const auto v = p.vertices[j];
            dtVset(verts + 3 * nv, float(v.x), float(v.y), float(v.z));
            poly.verts[j] = uint16_t(nv++);
        }
        details[i] = {0, unsigned(nt), 0, uint8_t(poly.vertCount-2)};
        for (int j = 2; j < poly.vertCount; ++j) {
            auto* t = tris + 4 * nt++;
            t[0] = 0;
            t[1] = uint8_t(j-1);
            t[2] = uint8_t(j);
            t[3] = 4 | (j == 2 ? 1 : 0) | (j == poly.vertCount-1 ? 16 : 0);
        }
    }
    if (rebuild_bv) {
        build_bv_tree(h, verts, polys, details, extra, bv);
    } else if (h.bvNodeCount && old.bvTree) {
        std::memcpy(bv, old.bvTree, sizeof(dtBVNode) * h.bvNodeCount);
    }
    if (dtStatusFailed(result.mesh.addTile(data.get(), size, DT_TILE_FREE_DATA, tile.base, nullptr))) return false;
    data.release();
    // addTile initializes the link pool. All newly added tiles have empty neis
    // arrays, so subsequent addTile calls cannot alter our explicit links.
    std::copy(links.begin(), links.end(), pool);
    for (int i = 0; i < h.polyCount; ++i) polys[i].firstLink = heads[i];
    if (dtMeshTile* active = mutable_tile_at(result.mesh, int(result.mesh.decodePolyIdTile(tile.base))))
        active->linksFreeList = DT_NULL_LINK;
    return true;
}

bool segment_hits_cutter_xz(const Cutter& cutter, const float* points, int count) {
    for (int i = 1; i < count; ++i) {
        const Point a = point(points + 3 * (i - 1)), b = point(points + 3 * i);
        double lo = 0, hi = 1;
        for (int j = 0; j < cutter.horizontal; ++j) {
            const double da = cutter.planes[j].distance(a), db = cutter.planes[j].distance(b);
            if (da > 0 && db > 0) {
                hi = -1;
                break;
            }
            if (da > 0) lo = std::max(lo, da / (da - db));
            if (db > 0) hi = std::min(hi, da / (da - db));
        }
        if (lo <= hi) return true;
    }
    return false;
}

}  // namespace

void CarvedMesh::restore_wall_ends(dtPolyRef ref, float* segments, int count) const {
    const unsigned tile_idx = mesh.decodePolyIdTile(ref);
    if (tile_idx >= wall_ends.size() || wall_ends[tile_idx].empty()) return;
    const auto it = wall_ends[tile_idx].find(uint16_t(mesh.decodePolyIdPoly(ref)));
    if (it == wall_ends[tile_idx].end()) return;
    // Match only endpoints emitted by Detour after area filtering. A
    // filtered-out neighbour must still close its entire portal.
    for (int i = 0; i < count * 2; ++i) {
        float* p = segments + 3 * i;
        for (const auto& end : it->second) {
            if (end.start == (i % 2 == 0) && p[0] == end.packed.x && p[2] == end.packed.y) {
                p[0] = end.exact.x;
                p[2] = end.exact.y;
                break;
            }
        }
    }
}

// Test the actual funnel segments, not just their containing polygons. Use
// the full XZ footprint even on slopes, where corner heights do not describe
// the intervening detail triangles. An uncertain route uses the carved query.
bool path_clear(const Surface& surface, const float* points, int count) {
    if (!surface.carve_cache || !surface.carve_cache->initialized) return true;
    for (const auto& cutter : surface.carve_cache->cutters) {
        if (segment_hits_cutter_xz(cutter, points, count)) return false;
    }
    return true;
}

std::unique_ptr<CarvedMesh> carve(Surface& surface, const std::vector<CarveBox>& boxes) {
    if (boxes.empty()) {
        surface.carve_cache.reset();
        return {};
    }
    std::vector<Cutter> cutters;
    cutters.reserve(boxes.size());
    for (const auto& b : boxes) cutters.push_back(local_box(surface, b));
    const auto& baked = surface.mesh;
    auto params = *baked.getParams();
    if (!surface.carve_cache) surface.carve_cache = std::make_shared<CarveCache>();
    auto& cache = *surface.carve_cache;
    cache.cutters = std::move(cutters);
    if (!cache.initialized) {
        cache.tile_entry_base.resize(params.maxTiles);
        size_t total_entries = 0;
        for (int i = 0; i < params.maxTiles; ++i) {
            cache.tile_entry_base[i] = total_entries;
            const dtMeshTile* bt = baked.getTile(i);
            if (bt && bt->header) total_entries += size_t(bt->header->polyCount);
        }
        cache.entries.resize(total_entries);
        cache.tile_was_cut.assign(params.maxTiles, 0);
        cache.tile_changed.assign(params.maxTiles, 0);
        cache.tile_poly_count.resize(params.maxTiles);
        for (int i = 0; i < params.maxTiles; ++i) {
            const dtMeshTile* bt = baked.getTile(i);
            cache.tile_poly_count[i] = (bt && bt->header) ? bt->header->polyCount : 0;
        }
        cache.tile_neighbors.assign(params.maxTiles, {});
        for (int i = 0; i < params.maxTiles; ++i) {
            const dtMeshTile* bt = baked.getTile(i);
            if (!bt || !bt->header) continue;
            for (int j = 0; j < bt->header->polyCount; ++j) {
                const dtPoly& poly = bt->polys[j];
                for (unsigned k = poly.firstLink; k != DT_NULL_LINK; k = bt->links[k].next) {
                    const int target = int(baked.decodePolyIdTile(bt->links[k].ref));
                    if (target == i) continue;
                    cache.tile_neighbors[i].push_back(target);
                    cache.tile_neighbors[target].push_back(i);
                }
            }
        }
        for (auto& neis : cache.tile_neighbors) {
            std::sort(neis.begin(), neis.end());
            neis.erase(std::unique(neis.begin(), neis.end()), neis.end());
        }
        cache.initialized = true;
    }

    std::vector<uint8_t> tile_dirty(params.maxTiles, 0);
    std::vector<Cutter> nearby;
    std::vector<Cutter> candidates;
    bool recut = false;
    bool changed = false;
    int max_polys = params.maxPolys;
    for (int i = 0; i < params.maxTiles; ++i) {
        const dtMeshTile* bt = baked.getTile(i);
        if (!bt || !bt->header) continue;
        nearby.clear();
        for (const auto& cutter : cache.cutters)
            if (overlaps(cutter, *bt->header)) nearby.push_back(cutter);
        if (nearby.empty() && !cache.tile_was_cut[i]) {
            cache.tile_changed[i] = 0;
            cache.tile_poly_count[i] = bt->header->polyCount;
            max_polys = std::max(max_polys, bt->header->polyCount);
            continue;
        }
        const size_t base = cache.tile_entry_base[i];
        bool any_cut = false;
        bool any_changed = false;
        bool dirty = false;
        int poly_count = 0;
        for (int j = 0; j < bt->header->polyCount; ++j) {
            // The bake and visit order are immutable. Reuse only the geometry
            // for an identical ordered set of local cutting planes. A neighbour
            // may still have split or vanished, so rebuild links below.
            candidates.clear();
            for (const auto& c : nearby)
                if (may_cut(*bt, j, c)) candidates.push_back(c);
            auto& prev = cache.entries[base + size_t(j)];
            if (candidates.empty()) {
                if (!prev.cutters.empty()) {
                    dirty = true;
                    prev = {};
                }
                poly_count += 1;
            } else if (prev.cutters == candidates) {
                any_cut = true;
                poly_count += int(prev.pieces.size());
                any_changed |= prev.pieces.empty() || !prev.pieces.front().original;
            } else {
                dirty = true;
                any_cut = true;
                Tile tmp;
                tmp.baked = bt;
                any_changed |= clip_poly(tmp, j, candidates);
                prev.cutters = candidates;
                prev.pieces = std::move(tmp.pieces);
                poly_count += int(prev.pieces.size());
            }
        }
        cache.tile_was_cut[i] = any_cut ? 1 : 0;
        cache.tile_changed[i] = any_changed ? 1 : 0;
        cache.tile_poly_count[i] = poly_count;
        tile_dirty[i] = dirty ? 1 : 0;
        recut |= dirty;
        changed |= any_changed;
        max_polys = std::max(max_polys, poly_count);
    }
    if (!changed) return {};
    if (!recut && surface.carved) return std::move(surface.carved);

    auto populate_tile = [&](int i, Tile& tile, dtTileRef base_ref) {
        tile.baked = baked.getTile(i);
        tile.base = base_ref;
        tile.changed = cache.tile_changed[i] != 0;
        if (!tile.baked || !tile.baked->header) {
            tile.first.push_back(0);
            return;
        }
        const size_t entry_base = cache.tile_entry_base[i];
        tile.pieces.reserve(size_t(cache.tile_poly_count[i]));
        tile.first.reserve(size_t(tile.baked->header->polyCount) + 1);
        for (int j = 0; j < tile.baked->header->polyCount; ++j) {
            tile.first.push_back(tile.pieces.size());
            const auto& prev = cache.entries[entry_base + size_t(j)];
            if (prev.cutters.empty()) {
                const auto& poly = tile.baked->polys[j];
                Polygon hull;
                hull.reserve(poly.vertCount);
                for (int k = 0; k < poly.vertCount; ++k)
                    hull.push_back(point(tile.baked->verts + 3 * poly.verts[k]));
                tile.pieces.push_back({std::move(hull), j, true});
            } else {
                tile.pieces.insert(tile.pieces.end(), prev.pieces.begin(), prev.pieces.end());
            }
        }
        tile.first.push_back(tile.pieces.size());
    };

    // Incremental in-place tile update when CarvedMesh already exists and its poly-bit
    // budget can represent the new per-tile polygon counts.
    auto* existing = surface.carved.get();
    const bool can_incremental =
        existing && existing->mesh.getMaxTiles() == params.maxTiles &&
        existing->sources.size() == size_t(params.maxTiles) &&
        existing->wall_ends.size() == size_t(params.maxTiles) &&
        dtIlog2(dtNextPow2(unsigned(std::max(1, max_polys)))) <=
            dtIlog2(dtNextPow2(unsigned(std::max(1, existing->mesh.getParams()->maxPolys))));

    if (can_incremental) {
        std::vector<uint8_t> update_links(params.maxTiles, 0);
        for (int i = 0; i < params.maxTiles; ++i) {
            if (!tile_dirty[i]) continue;
            update_links[i] = 1;
            for (int nei : cache.tile_neighbors[i]) update_links[nei] = 1;
        }
        std::vector<uint8_t> need_pieces(params.maxTiles, 0);
        for (int i = 0; i < params.maxTiles; ++i) {
            if (!update_links[i]) continue;
            need_pieces[i] = 1;
            for (int nei : cache.tile_neighbors[i]) need_pieces[nei] = 1;
        }

        std::vector<Tile> tiles(params.maxTiles);
        for (int i = 0; i < params.maxTiles; ++i) {
            const dtTileRef base_ref = existing->mesh.encodePolyId(1, i, 0);
            if (need_pieces[i]) populate_tile(i, tiles[i], base_ref);
            else tiles[i].base = base_ref;
        }

        struct PendingTile {
            int index = 0;
            bool reallocate = false;
            std::vector<dtLink> links;
            std::vector<unsigned> heads;
        };
        std::vector<PendingTile> pending;
        for (int i = 0; i < params.maxTiles; ++i) {
            if (!update_links[i]) continue;
            existing->wall_ends[i].clear();
            PendingTile p;
            p.index = i;
            const dtMeshTile* cur = tile_at(existing->mesh, i);
            const bool currently_present = cur && cur->header != nullptr;
            const bool want_present = !tiles[i].pieces.empty();
            if (want_present) p.links = portals(surface.mesh, tiles[i], tiles, p.heads, *existing);
            if (tile_dirty[i] || currently_present != want_present ||
                (want_present && int(p.links.size()) > cur->header->maxLinkCount)) {
                p.reallocate = true;
            }
            pending.push_back(std::move(p));
        }

        // If a non-dirty neighbor tile must be reallocated (because its link count grew
        // past maxLinkCount), removeTile() will unconnect links on its 2-hop neighbors.
        // Save those 2-hop neighbors' link tables so we can restore them verbatim after.
        struct SavedLinks {
            int tile_index;
            std::vector<dtLink> links;
            std::vector<unsigned> first_links;
        };
        std::vector<SavedLinks> saved_2hop;
        std::vector<uint8_t> saved_mark(params.maxTiles, 0);
        for (const auto& p : pending) {
            if (!p.reallocate || tile_dirty[p.index]) continue;
            for (int nei : cache.tile_neighbors[p.index]) {
                if (update_links[nei] || saved_mark[nei]) continue;
                const dtMeshTile* nt = tile_at(existing->mesh, nei);
                if (!nt || !nt->header) continue;
                saved_mark[nei] = 1;
                SavedLinks s;
                s.tile_index = nei;
                s.links.assign(nt->links, nt->links + nt->header->maxLinkCount);
                s.first_links.resize(nt->header->polyCount);
                for (int k = 0; k < nt->header->polyCount; ++k) s.first_links[k] = nt->polys[k].firstLink;
                saved_2hop.push_back(std::move(s));
            }
        }

        for (const auto& p : pending) {
            if (!p.reallocate) continue;
            existing->sources[p.index].clear();
            const dtMeshTile* cur = tile_at(existing->mesh, p.index);
            if (cur && cur->header) existing->mesh.removeTile(existing->mesh.getTileRef(cur), nullptr, nullptr);
        }

        for (const auto& p : pending) {
            const auto& tile = tiles[p.index];
            if (tile.pieces.empty()) continue;
            if (p.reallocate) {
                auto& refs = existing->sources[p.index];
                const auto base = surface.mesh.getPolyRefBase(tile.baked);
                refs.reserve(tile.pieces.size());
                for (const auto& piece : tile.pieces) refs.push_back(base | dtPolyRef(piece.source));
                const bool has_ext = !cache.tile_neighbors[p.index].empty();
                if (!add_tile(*existing, tile, p.links, p.heads, has_ext)) {
                    RWARN("navmesh", "cannot rebuild carved tile");
                    return std::make_unique<CarvedMesh>();
                }
            } else {
                dtMeshTile* cur = mutable_tile_at(existing->mesh, p.index);
                std::copy(p.links.begin(), p.links.end(), cur->links);
                for (int k = 0; k < cur->header->polyCount; ++k) cur->polys[k].firstLink = p.heads[k];
                cur->linksFreeList = DT_NULL_LINK;
            }
        }

        for (const auto& p : pending) {
            if (tiles[p.index].pieces.empty()) continue;
            dtMeshTile* active = mutable_tile_at(existing->mesh, p.index);
            if (active && active->header) finalize_tile_neis(*active);
        }
        for (const auto& s : saved_2hop) {
            dtMeshTile* nt = mutable_tile_at(existing->mesh, s.tile_index);
            if (!nt || !nt->header) continue;
            std::copy(s.links.begin(), s.links.end(), nt->links);
            for (int k = 0; k < nt->header->polyCount; ++k) nt->polys[k].firstLink = s.first_links[k];
            nt->linksFreeList = DT_NULL_LINK;
        }

        int total_nodes = 0;
        for (int i = 0; i < params.maxTiles; ++i)
            total_nodes = std::min(65535, total_nodes + int(existing->sources[i].size()));
        if (total_nodes == 0) {
            existing->nodes = 0;
        } else {
            const int needed = std::max(4, total_nodes);
            existing->nodes = needed;
            if (needed > existing->query_capacity) {
                const int alloc_nodes = std::min(65535, std::max(needed * 2, needed + 64));
                if (dtStatusFailed(existing->query.init(&existing->mesh, alloc_nodes))) {
                    RWARN("navmesh", "cannot resize carved query");
                    return std::make_unique<CarvedMesh>();
                }
                existing->query_capacity = alloc_nodes;
            }
        }
        return std::move(surface.carved);
    }

    // Full build: as in decode(), leave at least ten salt bits in a 32-bit Detour
    // reference. Give maxPolys headroom within the bit budget so later incremental
    // carves don't force a full rebuild when a tile splits into more polygons.
    const int tile_bits = int(dtIlog2(dtNextPow2(unsigned(params.maxTiles))));
    const int max_poly_bits = 22 - tile_bits;
    if (max_poly_bits < 0 || int(dtIlog2(dtNextPow2(unsigned(std::max(1, max_polys))))) > max_poly_bits) {
        RWARN("navmesh", "cannot allocate carved mesh");
        return std::make_unique<CarvedMesh>();
    }
    const int max_allowed_polys = 1 << max_poly_bits;
    params.maxPolys = std::min(max_allowed_polys, std::max({max_polys * 2, max_polys + 32, 64}));

    auto result = std::make_unique<CarvedMesh>();
    if (dtStatusFailed(result->mesh.init(&params))) {
        RWARN("navmesh", "cannot allocate carved mesh");
        return std::make_unique<CarvedMesh>();
    }
    std::vector<Tile> tiles(params.maxTiles);
    for (int i = 0; i < params.maxTiles; ++i)
        populate_tile(i, tiles[i], result->mesh.encodePolyId(1, i, 0));

    result->sources.reserve(tiles.size());
    result->wall_ends.resize(tiles.size());
    int total_nodes = 0;
    for (int i = 0; i < params.maxTiles; ++i) {
        const auto& tile = tiles[i];
        auto& refs = result->sources.emplace_back();
        if (tile.pieces.empty()) continue;
        const auto base = surface.mesh.getPolyRefBase(tile.baked);
        refs.reserve(tile.pieces.size());
        for (const auto& piece : tile.pieces) refs.push_back(base | dtPolyRef(piece.source));
        std::vector<unsigned> heads;
        const auto links = portals(surface.mesh, tile, tiles, heads, *result);
        const bool has_ext = !cache.tile_neighbors[i].empty();
        if (!add_tile(*result, tile, links, heads, has_ext)) {
            RWARN("navmesh", "cannot build carved tile");
            return std::make_unique<CarvedMesh>();
        }
        total_nodes = std::min(65535, total_nodes + int(tile.pieces.size()));
    }
    // Only restore neighbour flags after every addTile. Doing this sooner
    // would let Detour connect tiles a second time. Wall queries use neis
    // to distinguish solid edges from portals, even with explicit links.
    for (int i = 0; i < params.maxTiles; ++i) {
        if (tiles[i].pieces.empty()) continue;
        dtMeshTile* active = mutable_tile_at(result->mesh, i);
        if (active && active->header) finalize_tile_neis(*active);
    }
    if (total_nodes) {
        const int needed = std::max(4, total_nodes);
        result->nodes = needed;
        const int alloc_nodes = std::min(65535, std::max(needed * 2, needed + 64));
        if (dtStatusFailed(result->query.init(&result->mesh, alloc_nodes))) {
            RWARN("navmesh", "cannot allocate carved query");
            return std::make_unique<CarvedMesh>();
        }
        result->query_capacity = alloc_nodes;
    }
    return result;
}

}  // namespace radical::navigation
