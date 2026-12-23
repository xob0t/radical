// NavMeshAgent's serialized settings are copied on Instantiate. Placement and steering belong to one instance.
#pragma once

#include "core/object.h"
#ifdef RADICAL_NAVMESH
#include "navigation/navmesh.h"
#endif

namespace radical::navigation {

struct AgentSettings {
    int agent_type = 0;
    float radius = 0.5f, height = 2, base_offset = 0;
    float speed = 3.5f, acceleration = 8, angular_speed = 120, stopping_distance = 0;
    int avoidance_priority = 50, avoidance_type = 4;
    uint32_t area_mask = ~0u;
    bool auto_traverse = true, auto_braking = true, auto_repath = true;
};

class Agent final : public Behaviour {
public:
    Agent() : Behaviour(ClassID::NavMeshAgent, DeferRegister{}) { register_object(); }
    ~Agent() override { begin_destroy(); }

    AgentSettings settings;
    bool update_position = true, update_rotation = true, update_up_axis = true;
    bool pending = false, stopped = false;
    Vector3 position{}, velocity{}, desired{};

#ifdef RADICAL_NAVMESH
    bool on_mesh();
    void place_added();
    Vector3 next_position();
    bool warp(Vector3 target);
    void move(Vector3 delta);
    void set_next_position(Vector3 target);
    void set_velocity(Vector3 value);
    bool set_destination(Vector3 target);
    bool calculate(Vector3 target, Path& result);
    bool set_path(const Path& value);
    Path copy_path() const;
    bool sample_path(int mask, float distance, Hit& hit) const;
    void reset_path();
    void detach();
    void step(float dt);
    void sync_transform();
    void set_update_position(bool value);
    Vector3 destination();
    Vector3 steering_target() const;
    Vector3 path_end() const { return has_path() ? path.corners.back() : position; }
    float remaining_distance() const;
    bool has_path() const { return corner < path.corners.size(); }
    bool reports_path() const;
    bool stale() const;
    Status status() const { return path.status; }

private:
    bool active() const;
    void bind();
    bool project(Vector3 target, Vector3& result) const;
    Vector3 foot(Vector3 point) const;
    void write_position();
    void advance_corners();
    void sync_transform_active();
    void stamp_transform_sync(const Transform* t);
    bool bound = false, manual = false, path_stale = false;
    bool projection_pending = false;
    uint64_t mesh_revision = 0;
    uint64_t sync_global_tgen = 0;
    uint64_t sync_tr_ver = 0;
    int agent_type = 0;
    uint32_t area_mask = 0;
    float offset = 0;
    Vector3 requested{}, manual_velocity{}, last_transform{}, next_velocity{};
    Boundary boundary;
    void* move_hint_surface = nullptr;
    uint32_t move_hint_ref = 0;
    uint64_t move_hint_rev = 0;
    Path path;
    size_t corner = 0;
#else
    bool on_mesh() const { return false; }
    void place_added() {}
    void set_update_position(bool value) { update_position = value; }
#endif
};

#ifdef RADICAL_NAVMESH
void update_agents(float dt);
void sync_agents();
#endif

}  // namespace radical::navigation

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(navigation::Agent, ClassID::NavMeshAgent);
}
