#include "navigation/surface.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

#include "DetourCommon.h"
#include "core/unity_math.h"

namespace radical::navigation {
namespace {

std::map<int, std::shared_ptr<Surface>> surfaces;
std::vector<CarveBox> obstacles;
uint64_t generation = 0;

struct Filter final : dtQueryFilter {
    explicit Filter(int mask) : mask(mask) {}
    bool passFilter(dtPolyRef, const dtMeshTile*, const dtPoly* p) const override {
        return (mask & (1u << p->getArea())) != 0;
    }
    uint32_t mask;
};

// Unity 2020 computes face heights with dot-product barycentrics and snaps
// to edges with weighted endpoints. Even a one-ULP change in the projected
// position feeds back into measured velocity and subsequent wall avoidance.
bool project_detail(const dtMeshTile& tile, const dtPoly& poly, const float* point, float* result, bool& over,
                    bool only_over = false) {
    const auto& detail = tile.detailMeshes[&poly - tile.polys];
    auto vertex = [&](int index) {
        if (index < poly.vertCount) return tile.verts + 3 * poly.verts[index];
        return tile.detailVerts + 3 * (detail.vertBase + index - poly.vertCount);
    };
    float corners[3 * DT_VERTS_PER_POLYGON];
    for (int i = 0; i < poly.vertCount; ++i) dtVcopy(corners + 3 * i, vertex(i));
    over = dtPointInPolygon(point, corners, poly.vertCount);
    if (!over) {
        if (only_over) return false;
        float best = INFINITY;
        for (int i = 0; i < detail.triCount; ++i) {
            const auto* tri = tile.detailTris + 4 * (detail.triBase + i);
            for (int j = 2, next = 0; next < 3; j = next++) {
                if (!(dtGetDetailTriEdgeFlags(tri[3], j) & DT_DETAIL_EDGE_BOUNDARY)) continue;
                const float* a = vertex(tri[j]);
                const float* b = vertex(tri[next]);
                float t;
                const float d = dtDistancePtSegSqr2D(point, a, b, t);
                if (d >= best) continue;
                best = d;
                for (int k = 0; k < 3; ++k) result[k] = (1 - t) * a[k] + t * b[k];
            }
        }
        return std::isfinite(best);
    }
    for (int i = 0; i < detail.triCount; ++i) {
        const auto* tri = tile.detailTris + 4 * (detail.triBase + i);
        const float* a = vertex(tri[0]);
        float u[3], v[3], p[3];
        dtVsub(u, vertex(tri[2]), a);
        dtVsub(v, vertex(tri[1]), a);
        dtVsub(p, point, a);
        const float uu = dtVdot2D(u, u), uv = dtVdot2D(u, v), vv = dtVdot2D(v, v);
        const float up = dtVdot2D(u, p), vp = dtVdot2D(v, p);
        const float det = uu * vv - uv * uv;
        // On a thin triangle the subtraction can lose all significant bits.
        if (!(det > std::numeric_limits<float>::epsilon() * uu * vv) || !std::isfinite(det)) continue;
        const float inv = 1.f / det;
        const float s = (vv * up - uv * vp) * inv;
        const float t = (uu * vp - uv * up) * inv;
        if (s >= 0 && t >= 0 && s + t <= 1) {
            dtVset(result, point[0], a[1] + u[1] * s + v[1] * t, point[2]);
            return true;
        }
    }
    return false;
}

// Lower-bound squared distance from `p` to an AABB expanded by `pad` on each side.
inline float padded_aabb_dist_sq(const float* p, const float* bmin, const float* bmax, float pad) {
    float d2 = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float lo = bmin[i] - pad;
        const float hi = bmax[i] + pad;
        if (p[i] < lo) {
            const float d = lo - p[i];
            d2 += d * d;
        } else if (p[i] > hi) {
            const float d = p[i] - hi;
            d2 += d * d;
        }
    }
    return d2;
}

inline void quantize_tile_bounds(const dtMeshHeader& h, const float* qmin, const float* qmax,
                                 unsigned short bmin[3], unsigned short bmax[3]) {
    const float* tbmin = h.bmin;
    const float* tbmax = h.bmax;
    const float qfac = h.bvQuantFactor;
    for (int i = 0; i < 3; ++i) {
        const float lo = dtClamp(qmin[i], tbmin[i], tbmax[i]) - tbmin[i];
        const float hi = dtClamp(qmax[i], tbmin[i], tbmax[i]) - tbmin[i];
        bmin[i] = static_cast<unsigned short>(qfac * lo) & 0xfffeu;
        bmax[i] = static_cast<unsigned short>(qfac * hi + 1.0f) | 1u;
    }
}

// Unity first projects along the surface's vertical axis, then searches in all directions.
// Compare actual distance within each group, even on floors less than a climb apart.
struct Nearest final {
    explicit Nearest(Vector3 source, float radius = INFINITY)
        : source(source), limit(radius), limit_sq(radius * radius) {}
    Vector3 source;
    float limit;
    float limit_sq;
    bool projected = false;
    float point[3], position[3]{};
    float extent[3]{};
    float distance_sq = INFINITY;
    dtPolyRef ref = 0;
    int area = 0;
    Surface* current = nullptr;
    Surface* found = nullptr;

    void consider(dtPolyRef candidate, const dtMeshTile& tile, const dtPoly& poly) {
        float p[3];
        bool over = false;
        const bool only_over = projected;
        // Retain Detour's fallback for thin triangles and gaps in the detail mesh.
        if (!project_detail(tile, poly, point, p, over, only_over)) {
            if (only_over && !over) return;
            if (dtStatusFailed(current->active_mesh().query.closestPointOnPoly(candidate, point, p, &over))) return;
            if (only_over && !over) return;
        }
        // BV queries use quantized, tile-clamped boxes and can include out-of-range edges.
        for (int i = 0; i < 3; ++i)
            if (std::abs(point[i] - p[i]) > extent[i]) return;
        const float d = dtVdistSqr(point, p);
        if (!std::isfinite(d) || d > limit_sq) return;
        if ((over && !projected) || (over == projected && d < distance_sq)) {
            projected = over;
            distance_sq = d;
            ref = candidate;
            area = poly.getArea();
            found = current;
            dtVcopy(position, p);
        }
    }

    // Walk a single tile's BV tree (or polygon list if no BV tree), dynamically shrinking
    // the quantized query bounds as closer candidates are found.
    void query_tile(const dtNavMesh& mesh, const dtMeshTile& tile, const Filter& filter, bool column_only) {
        const dtMeshHeader& h = *tile.header;
        constexpr float kBoundPad = 1e-2f;
        const float max_d2 = std::min(limit_sq, distance_sq);
        float qmin[3], qmax[3];
        auto refresh_box = [&]() {
            // In a column probe, a vertical projection (over == true) beats any non-vertical hit
            // regardless of distance, so only shrink Y by distance_sq once projected == true.
            const bool shrink_y = !column_only || projected;
            const float cur_r =
                (shrink_y && std::isfinite(distance_sq)) ? std::min(limit, std::sqrt(distance_sq) + 1e-3f) : limit;
            const float ex = column_only ? kBoundPad : std::min(extent[0], cur_r);
            const float ey = std::min(extent[1], cur_r);
            const float ez = column_only ? kBoundPad : std::min(extent[2], cur_r);
            qmin[0] = point[0] - ex;
            qmin[1] = point[1] - ey;
            qmin[2] = point[2] - ez;
            qmax[0] = point[0] + ex;
            qmax[1] = point[1] + ey;
            qmax[2] = point[2] + ez;
        };
        refresh_box();
        if (qmax[0] < h.bmin[0] - kBoundPad || qmin[0] > h.bmax[0] + kBoundPad ||
            qmax[1] < h.bmin[1] - kBoundPad || qmin[1] > h.bmax[1] + kBoundPad ||
            qmax[2] < h.bmin[2] - kBoundPad || qmin[2] > h.bmax[2] + kBoundPad)
            return;
        if (!column_only && std::isfinite(max_d2) && padded_aabb_dist_sq(point, h.bmin, h.bmax, kBoundPad) > max_d2)
            return;

        const dtPolyRef base = mesh.getPolyRefBase(&tile);
        if (tile.bvTree && h.bvNodeCount > 0) {
            unsigned short bmin[3], bmax[3];
            quantize_tile_bounds(h, qmin, qmax, bmin, bmax);
            const dtBVNode* node = &tile.bvTree[0];
            const dtBVNode* end = &tile.bvTree[h.bvNodeCount];
            while (node < end) {
                const bool overlap = dtOverlapQuantBounds(bmin, bmax, node->bmin, node->bmax);
                const bool is_leaf = node->i >= 0;
                if (is_leaf && overlap) {
                    const dtPolyRef r = base | dtPolyRef(node->i);
                    const dtPoly& poly = tile.polys[node->i];
                    if (filter.passFilter(r, &tile, &poly)) {
                        const float prev_d2 = distance_sq;
                        const bool prev_proj = projected;
                        consider(r, tile, poly);
                        if (distance_sq < prev_d2 || projected != prev_proj) {
                            refresh_box();
                            quantize_tile_bounds(h, qmin, qmax, bmin, bmax);
                        }
                    }
                }
                if (overlap || is_leaf) ++node;
                else node += -node->i;
            }
            return;
        }
        for (int j = 0; j < h.polyCount; ++j) {
            const dtPoly& poly = tile.polys[j];
            if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION) continue;
            const dtPolyRef r = base | dtPolyRef(j);
            if (!filter.passFilter(r, &tile, &poly)) continue;
            float pmin[3], pmax[3];
            const float* v = &tile.verts[poly.verts[0] * 3];
            dtVcopy(pmin, v);
            dtVcopy(pmax, v);
            for (int k = 1; k < poly.vertCount; ++k) {
                v = &tile.verts[poly.verts[k] * 3];
                dtVmin(pmin, v);
                dtVmax(pmax, v);
            }
            if (!dtOverlapBounds(qmin, qmax, pmin, pmax)) continue;
            const float prev_d2 = distance_sq;
            const bool prev_proj = projected;
            consider(r, tile, poly);
            if (distance_sq < prev_d2 || projected != prev_proj) refresh_box();
        }
    }

    void search_agent(int agent_type, const Filter& filter) {
        for (auto& [scene, s] : surfaces)
            if (agent_type == -1 || agent_type == s->agent_type)
                search(*s, 2 * s->radius, s->height, filter);
    }

    void search(Surface& s, float horizontal, float vertical, const Filter& filter) {
        const Vector3 local = s.local(source);
        dtVset(point, local.x, local.y, local.z);
        if (!dtVisfinite(point) || !(horizontal >= 0) || !(vertical >= 0)) return;
        // A squared edge distance must fit in Detour's float accumulator.
        for (float v : point)
            if (std::abs(v) > kMaxCoordinate) return;
        current = &s;
        dtVset(extent, horizontal, vertical, horizontal);
        auto& active = s.active_mesh();
        if (!active.nodes) return;
        const dtNavMesh& mesh = active.mesh;
        const float width = mesh.getParams()->tileWidth;
        const bool grid_safe = std::max(std::abs(point[0]), std::abs(point[2])) / width < 1e9f;

        // Phase 1: Vertical column probe. Any vertical projection (over == true) strictly
        // dominates all non-vertical hits in Unity, so if the tile(s) directly containing
        // (point.x, point.z) yield a vertical projection, no other tile can beat it.
        constexpr float kBoundPad = 1e-2f;
        if (grid_safe) {
            const float col_min[3]{point[0] - kBoundPad, point[1], point[2] - kBoundPad};
            const float col_max[3]{point[0] + kBoundPad, point[1], point[2] + kBoundPad};
            int minx, minz, maxx, maxz;
            mesh.calcTileLoc(col_min, &minx, &minz);
            mesh.calcTileLoc(col_max, &maxx, &maxz);
            constexpr int kMaxNeis = 32;
            const dtMeshTile* neis[kMaxNeis];
            for (int tz = minz; tz <= maxz; ++tz) {
                for (int tx = minx; tx <= maxx; ++tx) {
                    const int n = mesh.getTilesAt(tx, tz, neis, kMaxNeis);
                    for (int i = 0; i < n; ++i)
                        if (neis[i]->header) query_tile(mesh, *neis[i], filter, true);
                }
            }
        } else {
            for (int i = 0; i < mesh.getMaxTiles(); ++i) {
                const auto* tile = mesh.getTile(i);
                if (tile->header) query_tile(mesh, *tile, filter, true);
            }
        }
        if (projected) return;

        // Phase 2: 3D nearest search when no vertical projection exists.
        // Gather candidate tiles overlapping the remaining search bounds, sort nearest-first
        // by tile AABB distance so distance_sq shrinks immediately and prunes distant tiles.
        struct TileCand {
            const dtMeshTile* tile;
            float dist_sq;
        };
        TileCand stack_cands[64];
        std::vector<TileCand> heap_cands;
        TileCand* cands = stack_cands;
        size_t cand_count = 0;
        auto push_cand = [&](const dtMeshTile* tile) {
            if (!tile || !tile->header) return;
            const dtMeshHeader& h = *tile->header;
            const float cur_r = std::isfinite(distance_sq) ? std::min(limit, std::sqrt(distance_sq) + 1e-3f) : limit;
            const float ex = std::min(extent[0], cur_r);
            const float ey = std::min(extent[1], cur_r);
            const float ez = std::min(extent[2], cur_r);
            if (point[0] + ex < h.bmin[0] - kBoundPad || point[0] - ex > h.bmax[0] + kBoundPad ||
                point[1] + ey < h.bmin[1] - kBoundPad || point[1] - ey > h.bmax[1] + kBoundPad ||
                point[2] + ez < h.bmin[2] - kBoundPad || point[2] - ez > h.bmax[2] + kBoundPad)
                return;
            const float d2 = padded_aabb_dist_sq(point, h.bmin, h.bmax, kBoundPad);
            if (d2 > limit_sq || d2 > distance_sq) return;
            if (cand_count < 64 && heap_cands.empty()) {
                stack_cands[cand_count++] = {tile, d2};
            } else {
                if (heap_cands.empty()) {
                    heap_cands.assign(stack_cands, stack_cands + cand_count);
                }
                heap_cands.push_back({tile, d2});
                cands = heap_cands.data();
                cand_count = heap_cands.size();
            }
        };

        const float eff_h = std::isfinite(distance_sq) ? std::min({horizontal, limit, std::sqrt(distance_sq) + 1e-3f})
                                                       : std::min(horizontal, limit);
        if (grid_safe && eff_h / width < 32 && std::isfinite(eff_h)) {
            const float qmin[3]{point[0] - eff_h - kBoundPad, point[1], point[2] - eff_h - kBoundPad};
            const float qmax[3]{point[0] + eff_h + kBoundPad, point[1], point[2] + eff_h + kBoundPad};
            int minx, minz, maxx, maxz;
            mesh.calcTileLoc(qmin, &minx, &minz);
            mesh.calcTileLoc(qmax, &maxx, &maxz);
            constexpr int kMaxNeis = 32;
            const dtMeshTile* neis[kMaxNeis];
            for (int tz = minz; tz <= maxz; ++tz) {
                for (int tx = minx; tx <= maxx; ++tx) {
                    const int n = mesh.getTilesAt(tx, tz, neis, kMaxNeis);
                    for (int i = 0; i < n; ++i) push_cand(neis[i]);
                }
            }
        } else {
            for (int i = 0; i < mesh.getMaxTiles(); ++i) push_cand(mesh.getTile(i));
        }

        if (cand_count > 1) {
            std::sort(cands, cands + cand_count, [](const TileCand& a, const TileCand& b) {
                return a.dist_sq < b.dist_sq;
            });
        }
        for (size_t i = 0; i < cand_count; ++i) {
            if (cands[i].dist_sq > distance_sq) break;
            query_tile(mesh, *cands[i].tile, filter, false);
        }
    }
};

constexpr int kStackCorridorCapacity = 256;
constexpr int kStackPointsCapacity = kStackCorridorCapacity + 2;

bool pull_path_into(const dtNavMeshQuery& query, const float* start, const float* finish,
                    const dtPolyRef* corridor, int count, float* points, dtPolyRef* refs,
                    int max_points, int& out_n) {
    out_n = 0;
    const auto status = query.findStraightPath(start, finish, corridor, count, points,
                                               nullptr, refs, &out_n, max_points);
    return dtStatusSucceed(status) && !(status & (DT_PARTIAL_RESULT | DT_BUFFER_TOO_SMALL)) && out_n;
}

bool pull_path(const dtNavMeshQuery& query, const float* start, const float* finish,
               const std::vector<dtPolyRef>& corridor, std::vector<float>& points) {
    const int count = int(corridor.size());
    const int max_points = count + 2;
    points.resize(3 * max_points);
    int n = 0;
    const bool ok = pull_path_into(query, start, finish, corridor.data(), count, points.data(),
                                   nullptr, max_points, n);
    points.resize(3 * n);
    return ok;
}

double path_length(const std::vector<float>& points) {
    double length = 0;
    for (size_t i = 3; i < points.size(); i += 3)
        length += dtVdist(&points[i-3], &points[i]);
    return length;
}

// Cutting a polygon can split its exit portal between two pieces. Detour's
// search visits the neighbour through the first piece and keeps that portal's
// midpoint, even when the funnel then turns at the end of an artificial seam.
// Try crossing via the other piece. Both links must exist and the sequence
// of baked polygons (and hence the area choices) must stay the same.
void repair_portals(const CarvedMesh& carved, const float* start, const float* finish,
                    const dtPolyRef* refs, int ref_count,
                    std::vector<dtPolyRef>& corridor, std::vector<float>& points) {
    if (ref_count <= 2) return;
    std::vector<float> trial;
    double best = path_length(points);
    // Each corner identifies the polygon entered. Walk the original bends
    // backwards so inserting a piece never moves an unvisited portal.
    size_t i = corridor.size() - 1;
    for (int corner = ref_count - 2; corner > 0; --corner) {
        const auto b = refs[corner];
        while (i > 0 && corridor[i] != b) --i;
        if (i == 0) break;
        const auto a = corridor[i-1];
        const auto from = carved.baked_ref(a), to = carved.baked_ref(b);
        if (from == to) continue;
        const dtMeshTile* tile;
        const dtPoly* poly;
        carved.mesh.getTileAndPolyByRefUnsafe(a, &tile, &poly);
        for (unsigned j = poly->firstLink; j != DT_NULL_LINK; j = tile->links[j].next) {
            const auto via = tile->links[j].ref;
            if (via == b) continue;
            const auto source = carved.baked_ref(via);
            if (source != from && source != to) continue;
            const dtMeshTile* via_tile;
            const dtPoly* via_poly;
            carved.mesh.getTileAndPolyByRefUnsafe(via, &via_tile, &via_poly);
            unsigned k = via_poly->firstLink;
            while (k != DT_NULL_LINK && via_tile->links[k].ref != b) k = via_tile->links[k].next;
            if (k == DT_NULL_LINK || std::find(corridor.begin(), corridor.end(), via) != corridor.end()) continue;

            corridor.insert(corridor.begin() + i, via);
            if (pull_path(carved.query, start, finish, corridor, trial)) {
                const double length = path_length(trial);
                if (length < best) {
                    best = length;
                    points.swap(trial);
                    break;
                }
            }
            corridor.erase(corridor.begin() + i);
        }
    }
}

bool find_route(Surface& s, QueryMesh& active, const Filter& filter, dtPolyRef first, dtPolyRef goal,
                const float* start, const float* end, Path& path) {
    if (active.nodes <= 0) return false;
    dtPolyRef stack_corridor[kStackCorridorCapacity];
    std::vector<dtPolyRef> heap_corridor;
    const int stack_cap = std::min(active.nodes, kStackCorridorCapacity);
    int count = 0;
    dtStatus result = active.query.findPath(first, goal, start, end, &filter,
                                            stack_corridor, &count, stack_cap);
    const dtPolyRef* corridor_data = stack_corridor;
    if (!dtStatusFailed(result) && (result & DT_BUFFER_TOO_SMALL) && active.nodes > stack_cap) {
        heap_corridor.resize(active.nodes);
        result = active.query.findPath(first, goal, start, end, &filter,
                                       heap_corridor.data(), &count, active.nodes);
        corridor_data = heap_corridor.data();
    }
    if (dtStatusFailed(result) || !count) return false;
    const auto last = corridor_data[count - 1];
    const bool complete = last == goal;
    float finish[3];
    if (complete) dtVcopy(finish, end);
    else if (dtStatusFailed(active.query.closestPointOnPoly(last, end, finish, nullptr))) return false;

    const bool carved = &active == s.carved.get();
    const int max_points = count + 2;
    float stack_points[3 * kStackPointsCapacity];
    dtPolyRef stack_refs[kStackPointsCapacity];
    std::vector<float> heap_points;
    std::vector<dtPolyRef> heap_refs;
    float* points_data = stack_points;
    dtPolyRef* refs_data = carved ? stack_refs : nullptr;
    if (max_points > kStackPointsCapacity) {
        heap_points.resize(3 * max_points);
        points_data = heap_points.data();
        if (carved) {
            heap_refs.resize(max_points);
            refs_data = heap_refs.data();
        }
    }

    int n = 0;
    if (!pull_path_into(active.query, start, finish, corridor_data, count, points_data, refs_data, max_points, n))
        return false;
    if (carved && n > 2) {
        if (heap_corridor.empty()) heap_corridor.assign(corridor_data, corridor_data + count);
        else heap_corridor.resize(count);
        if (heap_points.empty()) heap_points.assign(points_data, points_data + 3 * n);
        else heap_points.resize(3 * n);
        repair_portals(*s.carved, start, finish, refs_data, n, heap_corridor, heap_points);
        points_data = heap_points.data();
        n = int(heap_points.size() / 3);
    }
    if (s.carved && &active == &s && (!complete || !path_clear(s, obstacles, points_data, n))) return false;
    path.status = complete ? Status::Complete : Status::Partial;
    path.corners.reserve(n);
    for (int i = 0; i < n; ++i) path.corners.push_back(s.world(points_data + 3 * i));
    return true;
}

}  // namespace

void activate(int scene, std::shared_ptr<Surface> s) {
    if (!s) return;
    s->carved = carve(*s, obstacles);
    surfaces[scene] = std::move(s);
    ++generation;
}

void deactivate(int scene) {
    if (surfaces.erase(scene)) ++generation;
}

Triangulation calculate_triangulation() {
    Triangulation result;
    for (const auto& [scene, surface] : surfaces) {
        const dtNavMesh& mesh = surface->active_mesh().mesh;
        for (int i = 0; i < mesh.getMaxTiles(); ++i) {
            const auto* tile = mesh.getTile(i);
            if (!tile->header) continue;
            for (int j = 0; j < tile->header->polyCount; ++j) {
                const auto& poly = tile->polys[j];
                if (poly.getType() != DT_POLYTYPE_GROUND) continue;
                // Unity repeats vertices at polygon boundaries and emits a fan in polygon order.
                // The height-detail mesh can have extra vertices and a different triangulation.
                const auto first = int32_t(result.vertices.size());
                for (int k = 0; k < poly.vertCount; ++k)
                    result.vertices.push_back(surface->world(tile->verts + 3 * poly.verts[k]));
                for (int k = 2; k < poly.vertCount; ++k) {
                    result.indices.insert(result.indices.end(), {first, first + k - 1, first + k});
                    result.areas.push_back(poly.getArea());
                }
            }
        }
    }
    return result;
}

uint64_t revision() { return generation; }

void set_carve_boxes(const std::vector<CarveBox>& boxes) {
    auto same = [](const CarveBox& a, const CarveBox& b) {
        return a.shape == b.shape &&
               a.center.x == b.center.x && a.center.y == b.center.y && a.center.z == b.center.z &&
               a.half_extents.x == b.half_extents.x && a.half_extents.y == b.half_extents.y &&
               a.half_extents.z == b.half_extents.z && a.rotation.x == b.rotation.x &&
               a.rotation.y == b.rotation.y && a.rotation.z == b.rotation.z && a.rotation.w == b.rotation.w;
    };
    if (std::equal(boxes.begin(), boxes.end(), obstacles.begin(), obstacles.end(), same)) return;
    obstacles = boxes;
    bool changed = false;
    for (auto& [scene, s] : surfaces) {
        auto next = carve(*s, obstacles);
        if (s->carved || next) changed = true;
        s->carved = std::move(next);
    }
    if (changed) ++generation;
}

bool sample_position(Vector3 source, float max_distance, int area_mask, Hit& hit, int agent_type) {
    hit = {};
    Nearest nearest(source, max_distance);
    Filter filter(area_mask);
    for (auto& [scene, s] : surfaces)
        if (agent_type == -1 || agent_type == s->agent_type)
            nearest.search(*s, max_distance, max_distance, filter);
    if (!nearest.ref) return false;
    hit.position = nearest.found->world(nearest.position);
    hit.mask = int(1u << nearest.area);
    hit.distance = std::sqrt(nearest.distance_sq);
    hit.hit = 1;
    return true;
}

bool raycast(Vector3 source, Vector3 target, int area_mask, Hit& hit, int agent_type) {
    hit = {};
    Filter filter(area_mask);
    Nearest start(source);
    start.search_agent(agent_type, filter);
    if (!start.ref) return false;
    auto& s = *start.found;
    auto& active = s.active_mesh();
    const Vector3 local_end = s.local(target);
    const float end[3]{local_end.x, local_end.y, local_end.z};
    if (!dtVisfinite(end)) return false;
    for (float v : end)
        if (std::abs(v) > kMaxCoordinate) return false;

    const int max_path = std::max(active.nodes, 16);
    dtPolyRef stack_path[kStackCorridorCapacity];
    std::vector<dtPolyRef> heap_path;
    const int stack_cap = std::min(max_path, kStackCorridorCapacity);
    float t = 0.0f;
    float normal[3]{0, 0, 0};
    int count = 0;
    dtStatus status = active.query.raycast(start.ref, start.position, end, &filter, &t, normal,
                                           stack_path, &count, stack_cap);
    const dtPolyRef* path_data = stack_path;
    if (!dtStatusFailed(status) && (status & DT_BUFFER_TOO_SMALL) && max_path > stack_cap) {
        heap_path.resize(max_path);
        status = active.query.raycast(start.ref, start.position, end, &filter, &t, normal,
                                      heap_path.data(), &count, max_path);
        path_data = heap_path.data();
    }
    if (dtStatusFailed(status) || count <= 0) return false;
    const dtPolyRef last_ref = path_data[count - 1];
    const dtMeshTile* tile = nullptr;
    const dtPoly* poly = nullptr;
    if (dtStatusFailed(active.mesh.getTileAndPolyByRef(last_ref, &tile, &poly)) || !tile || !poly) return false;

    if (t >= 1.0f) {
        float point[3];
        bool over = false;
        if (!project_detail(*tile, *poly, end, point, over) &&
            dtStatusFailed(active.query.closestPointOnPoly(last_ref, end, point, nullptr))) {
            dtVcopy(point, end);
        }
        hit.position = s.world(point);
        hit.normal = {};
        hit.distance = unity_math::length(unity_math::sub(hit.position, source));
        hit.mask = int(1u << poly->getArea());
        hit.hit = 0;
        return false;
    }

    float point[3];
    dtVlerp(point, start.position, end, t);
    bool over = false;
    float projected[3];
    if (project_detail(*tile, *poly, point, projected, over) ||
        dtStatusSucceed(active.query.closestPointOnPoly(last_ref, point, projected, nullptr))) {
        dtVcopy(point, projected);
    }

    int blocked_mask = 0;
    float verts[3 * DT_VERTS_PER_POLYGON];
    for (int i = 0; i < poly->vertCount; ++i) dtVcopy(verts + 3 * i, tile->verts + 3 * poly->verts[i]);
    float tmin = 0, tmax = 0;
    int seg_min = -1, seg_max = -1;
    if (dtIntersectSegmentPoly2D(start.position, end, verts, poly->vertCount, tmin, tmax, seg_min, seg_max) &&
        seg_max >= 0 && seg_max < poly->vertCount) {
        const unsigned short nei = poly->neis[seg_max];
        if (nei & DT_EXT_LINK) {
            for (unsigned k = poly->firstLink; k != DT_NULL_LINK; k = tile->links[k].next) {
                const dtLink& link = tile->links[k];
                if (link.edge != seg_max || !link.ref) continue;
                const dtMeshTile* nt = nullptr;
                const dtPoly* np = nullptr;
                if (dtStatusSucceed(active.mesh.getTileAndPolyByRef(link.ref, &nt, &np)) && np &&
                    !filter.passFilter(link.ref, nt, np)) {
                    blocked_mask = int(1u << np->getArea());
                    break;
                }
            }
        } else if (nei != 0) {
            const dtPoly& np = tile->polys[nei - 1];
            const dtPolyRef nref = active.mesh.getPolyRefBase(tile) | dtPolyRef(nei - 1);
            if (!filter.passFilter(nref, tile, &np)) blocked_mask = int(1u << np.getArea());
        }
    }

    hit.position = s.world(point);
    hit.normal = rotate(s.rotation, {normal[0], normal[1], normal[2]});
    hit.distance = unity_math::length(unity_math::sub(hit.position, source));
    hit.mask = blocked_mask;
    hit.hit = 1;
    return true;
}

// Fast O(1) polygon validation for a coherent point (e.g. a moving agent still over
// its previous frame's polygon). Requires exact vertical projection (over == true)
// within 1 mm of the polygon surface so no other floor or polygon can beat it.
bool try_hint_polygon(Surface* surface, dtPolyRef ref, uint64_t rev, Vector3 source, int agent_type,
                      const Filter& filter, Surface*& out_surface, dtPolyRef& out_ref, float out_pos[3]) {
    if (!surface || !ref || rev == 0 || rev != generation) return false;
    if (agent_type != -1 && agent_type != surface->agent_type) return false;
    const Vector3 local = surface->local(source);
    const float pt[3]{local.x, local.y, local.z};
    if (!dtVisfinite(pt)) return false;
    for (float v : pt)
        if (std::abs(v) > kMaxCoordinate) return false;
    auto& active = surface->active_mesh();
    if (!active.nodes) return false;
    const dtMeshTile* tile = nullptr;
    const dtPoly* poly = nullptr;
    if (dtStatusFailed(active.mesh.getTileAndPolyByRef(ref, &tile, &poly)) || !tile || !poly) return false;
    if (!filter.passFilter(ref, tile, poly)) return false;
    float p[3];
    bool over = false;
    if (!project_detail(*tile, *poly, pt, p, over, /*only_over=*/true) || !over) return false;
    const float dy = std::abs(pt[1] - p[1]);
    if (!std::isfinite(dy) || dy > std::min(1e-3f, surface->height)) return false;
    out_surface = surface;
    out_ref = ref;
    dtVcopy(out_pos, p);
    return true;
}

// A step just outside a corner can be closer to the next wall than to the
// one the agent is sliding along. Let Detour restrict the search to reachable
// portals, then project in the selected polygon with Unity's edge arithmetic.
bool move_on_surface(Vector3 source, Vector3 target, int area_mask, int agent_type, Vector3& result,
                     PolyHint* hint) {
    Filter filter(area_mask);
    Surface* start_found = nullptr;
    dtPolyRef start_ref = 0;
    float start_pos[3]{};
    if (!hint || !try_hint_polygon(hint->surface, hint->ref, hint->revision, source, agent_type, filter,
                                   start_found, start_ref, start_pos)) {
        Nearest start(source);
        start.search_agent(agent_type, filter);
        if (!start.ref) return false;
        start_found = start.found;
        start_ref = start.ref;
        dtVcopy(start_pos, start.position);
    }
    auto& active = start_found->active_mesh();
    const auto local = start_found->local(target);
    const float end[]{local.x, local.y, local.z};
    float point[3];
    constexpr int max_visited = 16;
    dtPolyRef visited[max_visited];
    int count = 0;
    const auto status = active.query.moveAlongSurface(start_ref, start_pos, end, &filter, point,
                                                       visited, &count, max_visited);
    if (dtStatusFailed(status) || (status & DT_BUFFER_TOO_SMALL) || !count) return false;
    const dtPolyRef end_ref = visited[count - 1];
    const dtMeshTile* tile;
    const dtPoly* poly;
    active.mesh.getTileAndPolyByRefUnsafe(end_ref, &tile, &poly);
    bool over = false;
    if (!project_detail(*tile, *poly, end, point, over)) return false;
    result = start_found->world(point);
    if (hint) {
        hint->surface = start_found;
        hint->ref = end_ref;
        hint->revision = generation;
    }
    return true;
}

const Surface* local_boundary(Boundary& boundary, Vector3 point, float speed, int area_mask, int agent_type,
                              Boundary* cache, float range) {
    Filter filter(area_mask);
    Surface* start_found = nullptr;
    dtPolyRef start_ref = 0;
    float start_pos[3]{};
    if (!cache || !try_hint_polygon(const_cast<Surface*>(cache->surface), dtPolyRef(cache->polygon),
                                    cache->revision, point, agent_type, filter, start_found, start_ref,
                                    start_pos)) {
        Nearest start(point);
        start.search_agent(agent_type, filter);
        if (!start.ref) return nullptr;
        start_found = start.found;
        start_ref = start.ref;
        dtVcopy(start_pos, start.position);
    }
    // A cut invalidates the old scan via generation. The rebuilt mesh uses
    // the same wall selection and refresh distance as the original bake.
    if (!(range > 0) || !std::isfinite(range)) cache = nullptr;
    if (!cache) range = speed;
    const Vector3 center{start_pos[0], start_pos[1], start_pos[2]};
    // Keep the original mesh coordinates in the cache. Rebasing an already
    // rounded relative vector can flip whether a tangent hits an endpoint.
    auto relative_to_agent = [&] {
        for (int i = 0; i < boundary.count; ++i) {
            boundary.edges[i].origin.x -= center.x;
            boundary.edges[i].origin.z -= center.z;
        }
    };
    if (cache && cache->revision == generation && cache->surface == start_found &&
        cache->polygon == start_ref && cache->area_mask == area_mask) {
        // Speed changes update the 3D displacement threshold immediately.
        // They do not by themselves replace the walls selected at the last scan.
        auto offset = unity_math::sub(cache->center, center);
        if (unity_math::dot(offset, offset) <= range * range / 16) {
            boundary = *cache;
            relative_to_agent();
            return start_found;
        }
    }
    // Unity 2020 junction probes reach 16 polygons before selecting the
    // nearest eight walls. Keep the smaller scan on the midpoint fallback.
    auto& query = start_found->active_mesh().query;
    constexpr int max_polys = 16, max_segments = DT_VERTS_PER_POLYGON * 3;
    dtPolyRef refs[max_polys];
    int count = 0;
    query.findLocalNeighbourhood(start_ref, start_pos, range, &filter, refs, nullptr, &count,
                                 cache ? max_polys : 12);
    for (int i = 0; i < count; ++i) {
        float segments[max_segments * 6];
        int n = 0;
        query.getPolyWallSegments(refs[i], &filter, segments, nullptr, &n, max_segments);
        if (start_found->carved) start_found->carved->restore_wall_ends(refs[i], segments, n);
        for (int j = 0; j < n; ++j) {
            const auto* s = segments + j * 6;
            // Two abutting carved portals can leave a false gap in byte coordinates.
            if (s[0] == s[3] && s[2] == s[5]) continue;
            float t;
            float d = dtDistancePtSegSqr2D(start_pos, s, s + 3, t);
            if (d > range * range) continue;
            const Vector3 a{s[0], 0, s[2]};
            const Vector3 delta{s[3] - s[0], 0, s[5] - s[2]};
            if (!cache) {
                const float x = a.x - center.x + delta.x * 0.5f;
                const float z = a.z - center.z + delta.z * 0.5f;
                d = x * x + z * z;
            }
            int k = boundary.count;
            while (k > 0 && d < boundary.edges[k - 1].distance_sq) --k;
            // Detour appends ties at the tail, but inserts before equal
            // distances when displacing a farther wall. At a shared corner
            // this can decide which of the two edges survives the next insert.
            if (cache && k < boundary.count)
                while (k > 0 && d == boundary.edges[k - 1].distance_sq) --k;
            if (k == Boundary::capacity) continue;
            if (boundary.count < Boundary::capacity) ++boundary.count;
            for (int l = boundary.count - 1; l > k; --l) boundary.edges[l] = boundary.edges[l - 1];
            boundary.edges[k] = {a, delta, d};
        }
    }
    if (cache) {
        *cache = boundary;
        cache->center = center;
        cache->area_mask = area_mask;
        cache->revision = generation;
        cache->surface = start_found;
        cache->polygon = start_ref;
    }
    relative_to_agent();
    return start_found;
}

bool calculate_path(Vector3 source, Vector3 target, int area_mask, Path& path, int agent_type, const float* costs) {
    path = {};
    Filter filter(area_mask);
    Nearest start(source), end(target);
    // Map endpoints within the baked agent dimensions. Independent scene surfaces don't
    // share Detour references or portals, so select the source surface first.
    start.search_agent(agent_type, filter);
    if (!start.ref) return false;
    auto& s = *start.found;
    end.search(s, 2 * s.radius, s.height, filter);
    if (!end.ref) return false;
    for (int i = 0; i < 32; ++i) {
        const float cost = costs ? costs[i] : s.costs[i];
        if (std::isfinite(cost) && cost >= 1) filter.setAreaCost(i, cost);
    }
    // Clipping changes portal midpoints and can bias Detour toward a longer
    // corridor even when the original route remains unobstructed. Keep the
    // carved projections, including endpoints snapped to a new boundary.
    if (s.carved && find_route(s, s, filter, s.carved->baked_ref(start.ref), s.carved->baked_ref(end.ref),
                               start.position, end.position, path)) return true;
    return find_route(s, s.active_mesh(), filter, start.ref, end.ref, start.position, end.position, path);
}

}  // namespace radical::navigation
