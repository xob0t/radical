#pragma once

#include "core/object.h"
#ifdef RADICAL_NAVMESH
#include "navigation/navmesh.h"
#endif

namespace radical::navigation {

struct ObstacleSettings {
    int shape = 0;
    Vector3 center{}, extents{0.5f, 1, 0.5f};
    bool carve = false, only_stationary = true;
    float move_threshold = 0.1f, time_to_stationary = 0.5f;
};

class Obstacle final : public Behaviour {
public:
    Obstacle() : Behaviour(ClassID::NavMeshObstacle, DeferRegister{}) { register_object(); }
    ~Obstacle() override { begin_destroy(); }

    ObstacleSettings settings;
#ifdef RADICAL_NAVMESH
    bool step(float dt, CarveBox& box);

private:
    CarveBox last{};
    float remaining = 0;
    bool tracking = false;
    uint64_t cached_global_tgen = 0;
    uint64_t cached_tr_ver = 0;
    int cached_shape = -1;
    Vector3 cached_center{};
    Vector3 cached_extents{};
    bool cached_only_stationary = true;
#endif
};

#ifdef RADICAL_NAVMESH
void update_obstacles(float dt);
#endif

}  // namespace radical::navigation

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(navigation::Obstacle, ClassID::NavMeshObstacle);
}  // namespace radical
