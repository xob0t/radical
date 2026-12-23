#pragma once

#include <unordered_set>

#include "physics3d/rigidbody.h"

namespace radical::physics3d {

class CharacterJoint final : public Component {
public:
    CharacterJoint() : Component(ClassID::CharacterJoint, DeferRegister{}) { register_object(); }
    ~CharacterJoint() override { begin_destroy(); }

    CharacterConstraint settings;  // anchors in Transform space until sync
    bool auto_anchor = true;
    uint32_t revision = 1;
    // Scene hierarchy order or prefab path ID. Each copy gets its own group.
    // Runtime joints use their creation serial instead.
    int64_t source_order = 0;
    uint32_t group_creation = 0;

    Rigidbody* connected_body() const;
    // Deserialization and cloning can resolve a reference before transforms are wired.
    void restore_connection(Rigidbody* body, bool world);
    void connect(Rigidbody* body);
    void configure_anchor();
    void reorient();
    // After scene attachment or clone remapping, before scripts can pose the links.
    void capture_frame();
    void capture_scene_order();
    // An unresolved or retired reference must not turn into an attachment to the world.
    bool world_connection = true;

private:
    friend class CharacterJoints;
    Quaternion rest_{};
    Vector3 solver_anchor_{};
    uint32_t owner_creation_ = 0;
    intptr_t connected_ptr_ = 0;
    uint32_t connected_creation_ = 0;
};

class CharacterJoints {
public:
    bool empty() const;
    bool generation_changed() const;
    bool has_unlinked() const;
    void sync(Scene& scene, const Rigidbodies& bodies, class RemovalBatch& removals);
    // Incremental joint sync when only a known subset of Rigidbody actors changed BodyId or scale.
    void sync_for_bodies(Scene& scene, const Rigidbodies& bodies, class RemovalBatch& removals,
                         const uint32_t* changed_creations, size_t changed_count);

private:
    struct Entry {
        JointId id = no_joint;
        BodyId owner = no_body, connected = no_body;
        uint32_t revision = 0;
        uint64_t t_version = ~uint64_t(0), target_version = ~uint64_t(0);
        Vector3 anchor{}, connected_anchor{};
        bool seen = false;
    };
    uint64_t active_class_gen_ = ~uint64_t(0);
    uint64_t active_epoch_ = ~uint64_t(0);
    bool any_unlinked_ = false;
    std::vector<CharacterJoint*> active_cache_;
    std::unordered_set<uint32_t> jointed_bodies_;
    const std::vector<CharacterJoint*>& active_joints();
    void sync_one(CharacterJoint* j, Scene& scene, const Rigidbodies& bodies, class RemovalBatch& removals,
                  bool mark_seen);
    std::unordered_map<uint32_t, Entry> entries_;
};

}  // namespace radical::physics3d

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::CharacterJoint, ClassID::CharacterJoint);
}
