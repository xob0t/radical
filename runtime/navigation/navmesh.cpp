#include "navigation/surface.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "DetourCommon.h"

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

    void consider(dtPolyRef candidate, const dtPoly& poly) {
        float p[3];
        bool over = false;
        if (dtStatusFailed(current->active_mesh().query.closestPointOnPoly(candidate, point, p, &over))) return;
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

    void process(const dtMeshTile*, dtPoly** polys, dtPolyRef* refs, int count) override {
        for (int i = 0; i < count; ++i) consider(refs[i], *polys[i]);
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
                if (filter.passFilter(base | j, tile, &p)) consider(base | j, p);
            }
        }
    }
};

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

    std::vector<float> points(3 * (count + 2));
    int n = 0;
    if (dtStatusFailed(active.query.findStraightPath(start, finish, corridor.data(), count, points.data(),
                                                     nullptr, nullptr, &n, count + 2)) || !n) return false;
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

uint64_t revision() { return generation; }

void set_carve_boxes(const std::vector<CarveBox>& boxes) {
    auto same = [](const CarveBox& a, const CarveBox& b) {
        return a.center.x == b.center.x && a.center.y == b.center.y && a.center.z == b.center.z &&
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

bool calculate_path(Vector3 source, Vector3 target, int area_mask, Path& path, int agent_type, const float* costs) {
    path = {};
    Filter filter(area_mask);
    Nearest start(source), end(target);
    // Map endpoints within the baked agent dimensions. Independent scene surfaces don't
    // share Detour references or portals, so select the source surface first.
    for (auto& [scene, s] : surfaces)
        if (agent_type == -1 || agent_type == s->agent_type)
            start.search(*s, 2 * s->radius, s->height, filter);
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
