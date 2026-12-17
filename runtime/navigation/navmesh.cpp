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
bool project_detail(const dtMeshTile& tile, const dtPoly& poly, const float* point, float* result, bool& over) {
    const auto& detail = tile.detailMeshes[&poly - tile.polys];
    auto vertex = [&](int index) {
        if (index < poly.vertCount) return tile.verts + 3 * poly.verts[index];
        return tile.detailVerts + 3 * (detail.vertBase + index - poly.vertCount);
    };
    float corners[3 * DT_VERTS_PER_POLYGON];
    for (int i = 0; i < poly.vertCount; ++i) dtVcopy(corners + 3 * i, vertex(i));
    over = dtPointInPolygon(point, corners, poly.vertCount);
    if (!over) {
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

// Unity first projects along the surface's vertical axis, then searches in all directions.
// Compare actual distance within each group, even on floors less than a climb apart.
struct Nearest final : dtPolyQuery {
    explicit Nearest(Vector3 source, float radius = INFINITY) : source(source), limit_sq(radius * radius) {}
    Vector3 source;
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
        // Retain Detour's fallback for thin triangles and gaps in the detail mesh.
        if (!project_detail(tile, poly, point, p, over) &&
            dtStatusFailed(current->active_mesh().query.closestPointOnPoly(candidate, point, p, &over))) return;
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

    void process(const dtMeshTile* tile, dtPoly** polys, dtPolyRef* refs, int count) override {
        for (int i = 0; i < count; ++i) consider(refs[i], *tile, *polys[i]);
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
        // Detour converts the box to signed grid coordinates and walks every cell, even empty
        // ones. For huge radii (including infinity), bound the work by the loaded tiles instead.
        if (horizontal / width < 32 && std::isfinite(vertical) &&
            std::max(std::abs(point[0]), std::abs(point[2])) / width < 1e9f) {
            active.query.queryPolygons(point, extent, &filter, this);
            return;
        }
        for (int i = 0; i < mesh.getMaxTiles(); ++i) {
            const auto* tile = mesh.getTile(i);
            if (!tile->header) continue;
            const auto base = mesh.getPolyRefBase(tile);
            for (int j = 0; j < tile->header->polyCount; ++j) {
                const dtPoly& p = tile->polys[j];
                if (filter.passFilter(base | j, tile, &p)) consider(base | j, *tile, p);
            }
        }
    }
};

bool pull_path(const dtNavMeshQuery& query, const float* start, const float* finish,
               const std::vector<dtPolyRef>& corridor, std::vector<float>& points,
               std::vector<dtPolyRef>* refs = nullptr) {
    const int count = int(corridor.size());
    points.resize(3 * (count + 2));
    if (refs) refs->resize(count + 2);
    int n = 0;
    const auto status = query.findStraightPath(start, finish, corridor.data(), count, points.data(),
                                               nullptr, refs ? refs->data() : nullptr, &n, count + 2);
    points.resize(3 * n);
    if (refs) refs->resize(n);
    return dtStatusSucceed(status) && !(status & (DT_PARTIAL_RESULT | DT_BUFFER_TOO_SMALL)) && n;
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
void repair_portals(const CarvedMesh& carved, const float* start, const float* finish, const std::vector<dtPolyRef>& refs,
                    std::vector<dtPolyRef>& corridor, std::vector<float>& points) {
    if (refs.size() <= 2) return;
    std::vector<float> trial;
    double best = path_length(points);
    // Each corner identifies the polygon entered. Walk the original bends
    // backwards so inserting a piece never moves an unvisited portal.
    size_t i = corridor.size() - 1;
    for (size_t corner = refs.size() - 2; corner > 0; --corner) {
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
    std::vector<dtPolyRef> corridor(active.nodes);
    int count = 0;
    const dtStatus result = active.query.findPath(first, goal, start, end, &filter,
                                                  corridor.data(), &count, active.nodes);
    if (dtStatusFailed(result) || !count) return false;
    const auto last = corridor[count - 1];
    const bool complete = last == goal;
    float finish[3];
    if (complete) dtVcopy(finish, end);
    else if (dtStatusFailed(active.query.closestPointOnPoly(last, end, finish, nullptr))) return false;

    corridor.resize(count);
    std::vector<float> points;
    std::vector<dtPolyRef> refs;
    const bool carved = &active == s.carved.get();
    if (!pull_path(active.query, start, finish, corridor, points, carved ? &refs : nullptr)) return false;
    if (carved) repair_portals(*s.carved, start, finish, refs, corridor, points);
    const int n = int(points.size() / 3);
    if (s.carved && &active == &s && (!complete || !path_clear(s, obstacles, points.data(), n))) return false;
    path.status = complete ? Status::Complete : Status::Partial;
    path.corners.reserve(n);
    for (int i = 0; i < n; ++i) path.corners.push_back(s.world(points.data() + 3 * i));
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

// A step just outside a corner can be closer to the next wall than to the
// one the agent is sliding along. Let Detour restrict the search to reachable
// portals, then project in the selected polygon with Unity's edge arithmetic.
bool move_on_surface(Vector3 source, Vector3 target, int area_mask, int agent_type, Vector3& result) {
    Nearest start(source);
    Filter filter(area_mask);
    start.search_agent(agent_type, filter);
    if (!start.ref) return false;
    auto& active = start.found->active_mesh();
    const auto local = start.found->local(target);
    const float end[]{local.x, local.y, local.z};
    float point[3];
    constexpr int max_visited = 16;
    dtPolyRef visited[max_visited];
    int count = 0;
    const auto status = active.query.moveAlongSurface(start.ref, start.position, end, &filter, point,
                                                       visited, &count, max_visited);
    if (dtStatusFailed(status) || (status & DT_BUFFER_TOO_SMALL) || !count) return false;
    const dtMeshTile* tile;
    const dtPoly* poly;
    active.mesh.getTileAndPolyByRefUnsafe(visited[count - 1], &tile, &poly);
    bool over = false;
    if (!project_detail(*tile, *poly, end, point, over)) return false;
    result = start.found->world(point);
    return true;
}

const Surface* local_boundary(Boundary& boundary, Vector3 point, float speed, int area_mask, int agent_type,
                              Boundary* cache, float range) {
    Nearest start(point);
    Filter filter(area_mask);
    start.search_agent(agent_type, filter);
    if (!start.ref) return nullptr;
    // A cut invalidates the old scan via generation. The rebuilt mesh uses
    // the same wall selection and refresh distance as the original bake.
    if (!(range > 0) || !std::isfinite(range)) cache = nullptr;
    if (!cache) range = speed;
    const Vector3 center{start.position[0], start.position[1], start.position[2]};
    // Keep the original mesh coordinates in the cache. Rebasing an already
    // rounded relative vector can flip whether a tangent hits an endpoint.
    auto relative_to_agent = [&] {
        for (int i = 0; i < boundary.count; ++i) {
            boundary.edges[i].origin.x -= center.x;
            boundary.edges[i].origin.z -= center.z;
        }
    };
    if (cache && cache->revision == generation && cache->surface == start.found &&
        cache->polygon == start.ref && cache->area_mask == area_mask) {
        // Speed changes update the 3D displacement threshold immediately.
        // They do not by themselves replace the walls selected at the last scan.
        auto offset = unity_math::sub(cache->center, center);
        if (unity_math::dot(offset, offset) <= range * range / 16) {
            boundary = *cache;
            relative_to_agent();
            return start.found;
        }
    }
    // Unity 2020 junction probes reach 16 polygons before selecting the
    // nearest eight walls. Keep the smaller scan on the midpoint fallback.
    auto& query = start.found->active_mesh().query;
    constexpr int max_polys = 16, max_segments = DT_VERTS_PER_POLYGON * 3;
    dtPolyRef refs[max_polys];
    int count = 0;
    query.findLocalNeighbourhood(start.ref, start.position, range, &filter, refs, nullptr, &count,
                                 cache ? max_polys : 12);
    for (int i = 0; i < count; ++i) {
        float segments[max_segments * 6];
        int n = 0;
        query.getPolyWallSegments(refs[i], &filter, segments, nullptr, &n, max_segments);
        if (start.found->carved) start.found->carved->restore_wall_ends(refs[i], segments, n);
        for (int j = 0; j < n; ++j) {
            const auto* s = segments + j * 6;
            // Two abutting carved portals can leave a false gap in byte coordinates.
            if (s[0] == s[3] && s[2] == s[5]) continue;
            float t;
            float d = dtDistancePtSegSqr2D(start.position, s, s + 3, t);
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
        cache->surface = start.found;
        cache->polygon = start.ref;
    }
    relative_to_agent();
    return start.found;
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
