// Unity Rigidbody components and their scene-local actors.
#pragma once

#include <unordered_map>

#include "core/object.h"
#include "physics3d/scene.h"

namespace radical::physics3d {

class ConstantForce final : public Behaviour {
public:
    ConstantForce() : Behaviour(ClassID::ConstantForce, DeferRegister{}) { register_object(); }
    ~ConstantForce() override { begin_destroy(); }

    struct Values {
        Vector3 force{}, relative_force{}, torque{}, relative_torque{};
    } values;
    std::optional<uint32_t> fixed_activation;  // GameObject activation at the start of FixedUpdate
};

class Rigidbody final : public Component {
public:
    explicit Rigidbody(const Dynamics& authored = {});
    ~Rigidbody() override { begin_destroy(); }

    Dynamics dynamics;
    int32_t interpolation = 0;
    bool detect_collisions = true;
    Velocity velocity;
    Forces forces;
    bool sleeping = false;
    bool sleep_changed = false;
    std::optional<Vector3> move_position;
    std::optional<Quaternion> move_rotation;

    Transform* transform() const { return game_object ? game_object->transform() : nullptr; }
    Pose pose() const;
    Pose query_pose() const;
    MassProperties mass_properties() const;
    Vector3 world_center_of_mass() const;
    void prepare_teleport();
    void set_sleeping(bool sleep);
    void set_detect_collisions(bool enabled);
    void set_constraints(int32_t flags);
    void add_force(ForceMode mode, Vector3 force, Vector3 torque = {}, const Vector3* position = nullptr);
};

// Includes colliders on child objects up to the next Rigidbody.
Rigidbody* attached_rigidbody(Transform* t);

class Rigidbodies {
public:
    bool empty() const;
    bool generation_changed() const;
    BodyId id(const Rigidbody* rb) const {
        if (!rb) return no_body;
        auto it = actors_.find(rb->creation);
        return it == actors_.end() ? no_body : it->second.id;
    }
    void attach(Rigidbody* rb, Transform* t, Attachment part);
    BodyId synced_dynamic(const Rigidbody& rb) const;
    bool synced_mass_properties(const Rigidbody& rb) const;
    void sync(Scene& scene, bool simulate, class RemovalBatch& removals);
    // Incremental pose-only sync for a dirty Rigidbody whose scale and child colliders did not change.
    // Returns false if the caller must collect this body's subtree colliders and call sync_one().
    bool sync_pose(Scene& scene, Rigidbody* rb);
    // Incremental full sync for one Rigidbody after the caller has populated its pending attachments.
    // Returns true if the actor's BodyId or lossy_scale changed (callers may need to re-sync joints).
    bool sync_one(Scene& scene, Rigidbody* rb, bool simulate, bool mark_seen = true);
    void sync_detection(Scene& scene, const Rigidbody& rb);
    void write_back(const Scene& scene);
    Pose pose(const Rigidbody& rb, bool synchronized = false) const;
    void prepare_teleport(Rigidbody& rb);
    void interpolate(float fraction);
    void reset_interpolation();

private:
    struct Entry {
        BodyId id = no_body;
        Dynamics dynamics;
        Velocity velocity;
        Pose transform;  // last Transform readback, including parent-space rounding
        Pose fixed;      // simulation pose before presentation
        Vector3 lossy_scale{1, 1, 1};
        Vector3 own_local_scale{1, 1, 1};
        Vector3 anc_scale_prod{1, 1, 1};
        std::optional<Pose> previous;
        bool detect_collisions = true;
        bool displayed = false;
        bool pose_dirty = false;
        bool shear_sensitive = false;
        bool pending_shear_sensitive = false;
        Pose simulation_pose(Pose current) const;
        std::vector<Attachment> shapes, pending;
        std::vector<Pose> relative_poses, pending_relative;
        bool seen = false;
    };
    bool has_history_ = false;
    bool presenting_ = false;
    uint64_t active_class_gen_ = ~uint64_t(0);
    uint64_t active_epoch_ = ~uint64_t(0);
    std::vector<Rigidbody*> active_cache_;
    const std::vector<Rigidbody*>& active_bodies();
    void apply_poses(bool restore, float fraction);
    std::unordered_map<uint32_t, Entry> actors_;  // component creation serials, never raw pointers
};

}  // namespace radical::physics3d

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::ConstantForce, ClassID::ConstantForce);
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::Rigidbody, ClassID::Rigidbody);
}
