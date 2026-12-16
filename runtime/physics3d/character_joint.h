#pragma once

#include "physics3d/rigidbody.h"

namespace radical::physics3d {

class CharacterJoint final : public Component {
public:
    CharacterJoint() : Component(ClassID::CharacterJoint, DeferRegister{}) { register_object(); }
    ~CharacterJoint() override { begin_destroy(); }

    CharacterConstraint settings;  // anchors in Transform space until sync
    bool auto_anchor = true;
    uint32_t revision = 1;

    Rigidbody* connected_body() const;
    void connect(Rigidbody* body);
    void configure_anchor();
    // An unresolved or retired reference must not turn into an attachment to the world.
    bool world_connection = true;

private:
    intptr_t connected_ptr_ = 0;
    uint32_t connected_creation_ = 0;
};

class CharacterJoints {
public:
    void sync(Scene& scene, const Rigidbodies& bodies);

private:
    struct Entry {
        JointId id = no_joint;
        BodyId owner = no_body, connected = no_body;
        uint32_t revision = 0, owner_creation = 0, connected_creation = 0;
        Quaternion rest{};
        Vector3 anchor{}, connected_anchor{};
        bool seen = false;
    };
    std::unordered_map<uint32_t, Entry> entries_;
};

}  // namespace radical::physics3d

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(physics3d::CharacterJoint, ClassID::CharacterJoint);
}
