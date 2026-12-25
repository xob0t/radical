// Internal interface between the scene loader, Unity tile reader and queries.
#pragma once

#include <memory>
#include <unordered_map>
#include <vector>

#include "DetourNavMesh.h"
#include "DetourNavMeshQuery.h"
#include "navigation/navmesh.h"
#include "navigation/scene.h"

namespace radical::navigation {

// Squared XZ distances between any two points must be strictly below FLT_MAX in Detour.
constexpr float kMaxCoordinate = 1e18f;

struct Bake {
    int agent_type = 0;
    float height = 0, radius = 0, climb = 0, cell_size = 0;
    int tile_size = 0;
    std::vector<std::vector<uint8_t>> tiles;
    Vector3 position{};
    Quaternion rotation{0, 0, 0, 1};
};

struct QueryMesh {
    dtNavMesh mesh;
    dtNavMeshQuery query;
    int nodes = 0;
};

struct CarvedMesh : QueryMesh {
    // Keep the cut geometry for steering. Detour's portal bounds only have
    // eight bits of precision along the edge and are rounded inwards.
    struct WallEnd {
        Vector2 packed, exact;
        bool start;
    };
    std::vector<std::unordered_map<uint16_t, std::vector<WallEnd>>> wall_ends;
    void restore_wall_ends(dtPolyRef ref, float* segments, int count) const;
    std::vector<std::vector<dtPolyRef>> sources;
    int query_capacity = 0;
    dtPolyRef baked_ref(dtPolyRef ref) const {
        return sources[mesh.decodePolyIdTile(ref)][mesh.decodePolyIdPoly(ref)];
    }
};

struct CarveCache;
struct Surface : QueryMesh {
    // One generation of clipped polygons for this immutable bake.
    std::shared_ptr<CarveCache> carve_cache;
    std::unique_ptr<CarvedMesh> carved;
    QueryMesh& active_mesh() { return carved ? static_cast<QueryMesh&>(*carved) : *this; }

    int agent_type = 0;
    float height = 0, radius = 0;
    float costs[32]{};
    Vector3 position{};
    Quaternion rotation{};

    Vector3 local(Vector3 p) const {
        return rotate({-rotation.x, -rotation.y, -rotation.z, rotation.w},
                      {p.x - position.x, p.y - position.y, p.z - position.z});
    }
    Vector3 world(const float* p) const {
        auto v = rotate(rotation, {p[0], p[1], p[2]});
        return {position.x + v.x, position.y + v.y, position.z + v.z};
    }
};

struct PolyHint {
    Surface* surface = nullptr;
    dtPolyRef ref = 0;
    uint64_t revision = 0;
};

bool move_on_surface(Vector3 source, Vector3 target, int area_mask, int agent_type, Vector3& result,
                     PolyHint* hint = nullptr);
const Surface* local_boundary(Boundary& boundary, Vector3 point, float speed, int area_mask, int agent_type,
                              Boundary* cache, float range);
std::unique_ptr<Surface> decode(const Bake& bake);
bool path_clear(const Surface& surface, const std::vector<CarveBox>& boxes, const float* points, int count);
std::unique_ptr<CarvedMesh> carve(Surface& surface, const std::vector<CarveBox>& boxes);

}  // namespace radical::navigation
