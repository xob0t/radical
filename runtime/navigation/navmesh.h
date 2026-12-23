// Static navigation queries on the main thread. Paths own their corners and survive scene unload.
#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "core/math.h"

struct Il2CppObject;

namespace radical::navigation {

struct Hit {
    static constexpr float miss = std::numeric_limits<float>::infinity();
    Vector3 position{miss, miss, miss}, normal{};
    float distance = miss;
    int mask = 0, hit = 0;
};
static_assert(sizeof(Hit) == 36);

enum class Status { Complete, Partial, Invalid };
struct Path {
    Status status = Status::Invalid;
    std::vector<Vector3> corners;
};

// Keep the result alive if a managed finalizer runs during an agent binding.
std::shared_ptr<Path> managed_path(Il2CppObject* object);

struct Triangulation {
    std::vector<Vector3> vertices;
    std::vector<int32_t> indices, areas;
};

#ifdef RADICAL_NAVMESH
Triangulation calculate_triangulation();

struct Surface;
// Horizontal surface coordinates in the cache, relative to the agent in the returned query.
struct Boundary {
    struct Edge { Vector3 origin, delta; float distance_sq; };
    static constexpr int capacity = 8;
    Edge edges[capacity]{};
    int count = 0;
    Vector3 center{};
    int area_mask = 0;
    uint64_t revision = 0, polygon = 0;
    const Surface* surface = nullptr;
};

// Replace the world-space set of stationary obstacles. An empty set restores the bake.
struct CarveBox {
    Vector3 center;
    Vector3 half_extents;
    Quaternion rotation;
    int shape = 1;  // UnityEngine.AI.NavMeshObstacleShape: 0 = Capsule, 1 = Box
};
void set_carve_boxes(const std::vector<CarveBox>& boxes);

// -1 selects any agent type. A successful path can be partial. Costs, when supplied, are 32 area costs.
bool sample_position(Vector3 source, float max_distance, int area_mask, Hit& hit, int agent_type = -1);
bool raycast(Vector3 source, Vector3 target, int area_mask, Hit& hit, int agent_type = -1);
bool calculate_path(Vector3 source, Vector3 target, int area_mask, Path& path, int agent_type = -1,
                    const float* costs = nullptr);
Vector3 avoid_walls(Vector3 point, Vector3 current, Vector3 desired, int quality, int area_mask, int agent_type,
                    Boundary* cache = nullptr, float range = 0, float max_speed = 0);
uint64_t revision();
#endif

}  // namespace radical::navigation
