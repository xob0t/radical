// Unity 2020 direct icalls, including managed receivers on injected struct accessors.
#include "physics3d/character_joint.h"
#include "physics3d/world.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::physics3d {
namespace {

CharacterJoint* joint(Il2CppObject* self) { return object_cast<CharacterJoint>(managed::cached_ptr(self)); }

RADICAL_ICALL("UnityEngine.Joint::get_connectedBody()", Il2CppObject*, get_connected_body, (Il2CppObject* self)) {
    auto* j = joint(self);
    return j ? managed::wrapper_of(j->connected_body()) : nullptr;
}

RADICAL_ICALL("UnityEngine.Joint::set_connectedBody(UnityEngine.Rigidbody)", void, set_connected_body,
              (Il2CppObject* self, Il2CppObject* value)) {
    if (auto* j = joint(self)) {
        j->connect(object_cast<Rigidbody>(managed::cached_ptr(value)));
        note_joints_dirty();
    }
}

#define FLAG(name, field)                                                                                           \
    RADICAL_ICALL("UnityEngine.Joint::get_" #name "()", bool, get_##name, (Il2CppObject* self)) {                    \
        auto* j = joint(self);                                                                                       \
        return j && j->field;                                                                                        \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine.Joint::set_" #name "(System.Boolean)", void, set_##name, (Il2CppObject* self, bool v)) { \
        if (auto* j = joint(self); j && j->field != v) {                                                             \
            j->field = v;                                                                                           \
            ++j->revision;                                                                                           \
            note_joints_dirty();                                                                                            \
        }                                                                                                            \
    }

FLAG(enableCollision, settings.collision)
FLAG(enablePreprocessing, settings.preprocessing)
#undef FLAG

RADICAL_ICALL("UnityEngine.Joint::get_autoConfigureConnectedAnchor()", bool, get_auto, (Il2CppObject* self)) {
    auto* j = joint(self);
    return j && j->auto_anchor;
}

RADICAL_ICALL("UnityEngine.Joint::set_autoConfigureConnectedAnchor(System.Boolean)", void, set_auto,
              (Il2CppObject* self, bool value)) {
    if (auto* j = joint(self)) {
        j->auto_anchor = value;
        j->capture_frame();
        ++j->revision;
        note_joints_dirty();
    }
}

#define STRUCT(cls, name, type, managed_type, field, update)                                                        \
    RADICAL_ICALL("UnityEngine." #cls "::get_" #name "_Injected(UnityEngine." #managed_type "&)", void, get_##name, \
                  (Il2CppObject* self, type* out)) {                                                                \
        auto* j = joint(self);                                                                                      \
        if (out) *out = j ? j->settings.field : type{};                                                             \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #cls "::set_" #name "_Injected(UnityEngine." #managed_type "&)", void, set_##name, \
                  (Il2CppObject* self, const type* v)) {                                                            \
        if (auto* j = joint(self); j && v) {                                                                       \
            j->settings.field = *v;                                                                                \
            update;                                                                                                \
            ++j->revision;                                                                                          \
            note_joints_dirty();                                                                                           \
        }                                                                                                           \
    }

STRUCT(Joint, axis, Vector3, Vector3, axis, j->reorient())
STRUCT(CharacterJoint, swingAxis, Vector3, Vector3, swing_axis, j->reorient())
STRUCT(Joint, anchor, Vector3, Vector3, anchor, j->configure_anchor())
STRUCT(Joint, connectedAnchor, Vector3, Vector3, connected_anchor, j->configure_anchor())
STRUCT(CharacterJoint, lowTwistLimit, JointLimit, SoftJointLimit, low, )
STRUCT(CharacterJoint, highTwistLimit, JointLimit, SoftJointLimit, high, )
STRUCT(CharacterJoint, swing1Limit, JointLimit, SoftJointLimit, swing1, )
STRUCT(CharacterJoint, swing2Limit, JointLimit, SoftJointLimit, swing2, )
STRUCT(CharacterJoint, twistLimitSpring, LimitSpring, SoftJointLimitSpring, twist_spring, )
STRUCT(CharacterJoint, swingLimitSpring, LimitSpring, SoftJointLimitSpring, swing_spring, )
#undef STRUCT

}  // namespace
}  // namespace radical::physics3d
