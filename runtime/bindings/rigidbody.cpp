// Unity 2020 direct icalls use managed receivers, including the injected struct accessors.
#include "bindings/direct.h"
#include "core/unity_math.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

#include <algorithm>
#include <cmath>

namespace radical::physics3d {
namespace {

Rigidbody* body(Il2CppObject* self) { return object_cast<Rigidbody>(managed::cached_ptr(self)); }

ConstantForce* constant_force(Il2CppObject* self) { return object_cast<ConstantForce>(managed::cached_ptr(self)); }

#define FORCE_VECTOR(name, field)                                                                                    \
    RADICAL_ICALL("UnityEngine.ConstantForce::get_" #name "_Injected(UnityEngine.Vector3&)", void, cf_get_##name,    \
                  (Il2CppObject* self, Vector3* out)) {                                                              \
        auto* c = constant_force(self);                                                                              \
        if (out) *out = c ? c->values.field : Vector3{};                                                             \
    }                                                                                                                \
    RADICAL_ICALL("UnityEngine.ConstantForce::set_" #name "_Injected(UnityEngine.Vector3&)", void, cf_set_##name,    \
                  (Il2CppObject* self, const Vector3* v)) {                                                          \
        if (auto* c = constant_force(self); c && v) c->values.field = *v;                                            \
    }
FORCE_VECTOR(force, force)
FORCE_VECTOR(relativeForce, relative_force)
FORCE_VECTOR(torque, torque)
FORCE_VECTOR(relativeTorque, relative_torque)
#undef FORCE_VECTOR

RADICAL_ICALL("UnityEngine.Collider::get_attachedRigidbody()", Il2CppObject*, collider_body, (Il2CppObject* self)) {
    auto* c = object_cast<Component>(managed::cached_ptr(self));
    auto* rb = c && c->game_object ? attached_rigidbody(c->game_object->transform()) : nullptr;
    return rb ? managed::wrapper_of(rb) : nullptr;
}

#define PROPERTY(name, type, managed_type, field, value)                                                           \
    RADICAL_ICALL("UnityEngine.Rigidbody::get_" #name "()", type, rb_get_##name, (Il2CppObject* self)) {            \
        auto* rb = body(self);                                                                                     \
        return rb ? rb->field : type{};                                                                            \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.Rigidbody::set_" #name "(" managed_type ")", void, rb_set_##name,                    \
                  (Il2CppObject* self, type v)) {                                                                  \
        if (auto* rb = body(self)) {                                                                               \
            const type next = (value);                                                                             \
            if (rb->field == next) return;                                                                         \
            rb->field = next;                                                                                      \
            note_body_dirty(rb);                                                                                   \
        }                                                                                                          \
    }

#define PROPERTY_NATIVE(name, type, managed_type, field, value)                                                    \
    RADICAL_ICALL("UnityEngine.Rigidbody::get_" #name "_Injected(System.IntPtr)", type, rb_get_##name##_native,    \
                  (intptr_t self)) {                                                                               \
        auto* rb = object_cast<Rigidbody>(self);                                                                   \
        return rb ? rb->field : type{};                                                                            \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.Rigidbody::set_" #name "_Injected(System.IntPtr," managed_type ")", void,           \
                  rb_set_##name##_native, (intptr_t self, type v)) {                                               \
        if (auto* rb = object_cast<Rigidbody>(self)) {                                                             \
            const type next = (value);                                                                             \
            if (rb->field == next) return;                                                                         \
            rb->field = next;                                                                                      \
            note_body_dirty(rb);                                                                                   \
        }                                                                                                          \
    }                                                                                                              \
    RADICAL_DIRECT_GET("UnityEngine.Rigidbody::get_" #name "()", type, rb_get_##name, rb_get_##name##_native)      \
    RADICAL_DIRECT_SET("UnityEngine.Rigidbody::set_" #name "(" managed_type ")", rb_set_##name,                    \
                       rb_set_##name##_native, type)

PROPERTY_NATIVE(mass, float, "System.Single", dynamics.mass, v > 0 && std::isfinite(v) ? v : rb->dynamics.mass)
PROPERTY(drag, float, "System.Single", dynamics.drag, std::max(0.f, v))
PROPERTY(angularDrag, float, "System.Single", dynamics.angular_drag, std::max(0.f, v))
RADICAL_ICALL("UnityEngine.Rigidbody::get_linearDamping_Injected(System.IntPtr)", float, rb_get_linear_damping_native,
              (intptr_t self)) {
    auto* rb = object_cast<Rigidbody>(self);
    return rb ? rb->dynamics.drag : 0.f;
}
RADICAL_ICALL("UnityEngine.Rigidbody::set_linearDamping_Injected(System.IntPtr,System.Single)", void,
              rb_set_linear_damping_native, (intptr_t self, float v)) {
    if (auto* rb = object_cast<Rigidbody>(self)) {
        const float next = std::max(0.f, v);
        if (rb->dynamics.drag != next) {
            rb->dynamics.drag = next;
            note_body_dirty(rb);
        }
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody::get_angularDamping_Injected(System.IntPtr)", float, rb_get_angular_damping_native,
              (intptr_t self)) {
    auto* rb = object_cast<Rigidbody>(self);
    return rb ? rb->dynamics.angular_drag : 0.f;
}
RADICAL_ICALL("UnityEngine.Rigidbody::set_angularDamping_Injected(System.IntPtr,System.Single)", void,
              rb_set_angular_damping_native, (intptr_t self, float v)) {
    if (auto* rb = object_cast<Rigidbody>(self)) {
        const float next = std::max(0.f, v);
        if (rb->dynamics.angular_drag != next) {
            rb->dynamics.angular_drag = next;
            note_body_dirty(rb);
        }
    }
}
PROPERTY(maxAngularVelocity, float, "System.Single", dynamics.max_angular_velocity, std::max(0.f, v))
PROPERTY(maxDepenetrationVelocity, float, "System.Single", dynamics.max_depenetration_velocity,
         v > 0 && std::isfinite(v) ? v : rb->dynamics.max_depenetration_velocity)
PROPERTY(sleepThreshold, float, "System.Single", dynamics.sleep_threshold, std::max(0.f, v))
PROPERTY_NATIVE(useGravity, bool, "System.Boolean", dynamics.use_gravity, v)
PROPERTY(solverIterations, int32_t, "System.Int32", dynamics.iterations, std::clamp(v, 1, 255))
PROPERTY(solverVelocityIterations, int32_t, "System.Int32", dynamics.velocity_iterations, std::clamp(v, 1, 255))
PROPERTY(collisionDetectionMode, int32_t, "UnityEngine.CollisionDetectionMode", dynamics.collision_mode, v)
#undef PROPERTY_NATIVE
#undef PROPERTY

RADICAL_ICALL("UnityEngine.Rigidbody::get_interpolation()", int32_t, rb_get_interpolation, (Il2CppObject* self)) {
    auto* rb = body(self);
    return rb ? rb->interpolation : 0;
}
RADICAL_ICALL("UnityEngine.Rigidbody::set_interpolation(UnityEngine.RigidbodyInterpolation)", void, rb_set_interpolation,
              (Il2CppObject* self, int32_t v)) {
    if (auto* rb = body(self)) rb->interpolation = v;
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_collisionDetectionMode_Injected(System.IntPtr)", int32_t,
              rb_get_collision_mode_native, (intptr_t self)) {
    auto* rb = object_cast<Rigidbody>(self);
    return rb ? rb->dynamics.collision_mode : 0;
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_collisionDetectionMode_Injected(System.IntPtr,UnityEngine.CollisionDetectionMode)",
              void, rb_set_collision_mode_native, (intptr_t self, int32_t value)) {
    if (auto* rb = object_cast<Rigidbody>(self); rb && rb->dynamics.collision_mode != value) {
        rb->dynamics.collision_mode = value;
        note_body_dirty(rb);
    }
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_detectCollisions_Injected(System.IntPtr)", bool, rb_get_detection_native,
              (intptr_t self)) {
    auto* rb = object_cast<Rigidbody>(self);
    return rb && rb->detect_collisions;
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_detectCollisions_Injected(System.IntPtr,System.Boolean)", void,
              rb_set_detection_native, (intptr_t self, bool value)) {
    if (auto* rb = object_cast<Rigidbody>(self)) rb->set_detect_collisions(value);
}

RADICAL_DIRECT_GET("UnityEngine.Rigidbody::get_detectCollisions()", bool, rb_get_detection, rb_get_detection_native)
RADICAL_DIRECT_SET("UnityEngine.Rigidbody::set_detectCollisions(System.Boolean)", rb_set_detection,
                   rb_set_detection_native, bool)

void set_kinematic(Rigidbody* rb, bool value) {
    if (rb && rb->dynamics.kinematic != value) {
        rb->dynamics.kinematic = value;
        // Release inherits the last simulated move, never an unconsumed target.
        if (value) rb->velocity = {};
        rb->forces = {};
        rb->sleeping = value;
        rb->sleep_changed = !value;
        rb->move_position.reset();
        rb->move_rotation.reset();
        note_body_dirty(rb);
    }
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_isKinematic_Injected(System.IntPtr)", bool, rb_kinematic_native,
              (intptr_t self)) {
    auto* rb = object_cast<Rigidbody>(self);
    return rb && rb->dynamics.kinematic;
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_isKinematic_Injected(System.IntPtr,System.Boolean)", void,
              rb_set_kinematic_native, (intptr_t self, bool value)) {
    set_kinematic(object_cast<Rigidbody>(self), value);
}

RADICAL_DIRECT_GET("UnityEngine.Rigidbody::get_isKinematic()", bool, rb_kinematic, rb_kinematic_native)
RADICAL_DIRECT_SET("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)", rb_set_kinematic, rb_set_kinematic_native,
                   bool)

RADICAL_ICALL("UnityEngine.Rigidbody::Sleep_Injected(System.IntPtr)", void, rb_sleep_native, (intptr_t self)) {
    if (auto* rb = object_cast<Rigidbody>(self)) rb->set_sleeping(true);
}

RADICAL_ICALL("UnityEngine.Rigidbody::WakeUp_Injected(System.IntPtr)", void, rb_wake_native, (intptr_t self)) {
    if (auto* rb = object_cast<Rigidbody>(self)) rb->set_sleeping(false);
}

RADICAL_ICALL("UnityEngine.Rigidbody::IsSleeping_Injected(System.IntPtr)", bool, rb_sleeping_native, (intptr_t self)) {
    auto* rb = object_cast<Rigidbody>(self);
    return rb && rb->sleeping;
}

RADICAL_DIRECT_VOID0("UnityEngine.Rigidbody::Sleep()", rb_sleep, rb_sleep_native)
RADICAL_DIRECT_VOID0("UnityEngine.Rigidbody::WakeUp()", rb_wake, rb_wake_native)
RADICAL_DIRECT_CALL0("UnityEngine.Rigidbody::IsSleeping()", bool, rb_sleeping, rb_sleeping_native)

RADICAL_ICALL("UnityEngine.Rigidbody::AddForce_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)", void,
              rb_add_force, (Il2CppObject* self, const Vector3* force, ForceMode mode)) {
    if (auto* rb = body(self); rb && force) rb->add_force(mode, *force);
}

RADICAL_ICALL("UnityEngine.Rigidbody::AddRelativeForce_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)", void,
              rb_add_relative_force, (Il2CppObject* self, const Vector3* force, ForceMode mode)) {
    if (auto* rb = body(self); rb && force && rb->transform())
        rb->add_force(mode, rotate(rb->pose().rotation, *force));
}

RADICAL_ICALL("UnityEngine.Rigidbody::AddTorque_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)", void,
              rb_add_torque, (Il2CppObject* self, const Vector3* torque, ForceMode mode)) {
    if (auto* rb = body(self); rb && torque) rb->add_force(mode, {}, *torque);
}

RADICAL_ICALL("UnityEngine.Rigidbody::AddRelativeTorque_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)", void,
              rb_add_relative_torque, (Il2CppObject* self, const Vector3* torque, ForceMode mode)) {
    if (auto* rb = body(self); rb && torque && rb->transform())
        rb->add_force(mode, {}, rotate(rb->pose().rotation, *torque));
}

RADICAL_ICALL("UnityEngine.Rigidbody::AddForceAtPosition_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.ForceMode)",
              void, rb_add_at_position, (Il2CppObject* self, const Vector3* force, const Vector3* position, ForceMode mode)) {
    if (auto* rb = body(self); rb && force && position) rb->add_force(mode, *force, {}, position);
}

RADICAL_ICALL("UnityEngine.Rigidbody::AddExplosionForce_Injected(System.IntPtr,System.Single,UnityEngine.Vector3&,System.Single,System.Single,UnityEngine.ForceMode)",
              void, rb_add_explosion_force_native,
              (intptr_t self, float explosion_force, const Vector3* explosion_position, float explosion_radius,
               float upwards_modifier, ForceMode mode)) {
    if (auto* rb = object_cast<Rigidbody>(self); rb && explosion_position)
        rb->add_explosion_force(explosion_force, *explosion_position, explosion_radius, upwards_modifier, mode);
}

RADICAL_ICALL("UnityEngine.Rigidbody::AddExplosionForce_Injected(System.Single,UnityEngine.Vector3&,System.Single,System.Single,UnityEngine.ForceMode)",
              void, rb_add_explosion_force,
              (Il2CppObject* self, float explosion_force, const Vector3* explosion_position, float explosion_radius,
               float upwards_modifier, ForceMode mode)) {
    rb_add_explosion_force_native(managed::cached_ptr(self), explosion_force, explosion_position, explosion_radius,
                                  upwards_modifier, mode);
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_constraints()", int32_t, rb_get_constraints, (Il2CppObject* self)) {
    auto* rb = body(self);
    return rb ? rb->dynamics.constraints : 0;
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_constraints(UnityEngine.RigidbodyConstraints)", void, rb_set_constraints,
              (Il2CppObject* self, int32_t flags)) {
    if (auto* rb = body(self)) rb->set_constraints(flags);
}

constexpr int freeze_rotation = Dynamics::freeze_rotation;
RADICAL_ICALL("UnityEngine.Rigidbody::get_freezeRotation()", bool, rb_frozen, (Il2CppObject* self)) {
    auto* rb = body(self);
    return rb && (rb->dynamics.constraints & freeze_rotation) == freeze_rotation;
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_freezeRotation(System.Boolean)", void, rb_set_frozen,
              (Il2CppObject* self, bool value)) {
    if (auto* rb = body(self)) {
        const auto flags = rb->dynamics.constraints;
        rb->set_constraints(value ? flags | freeze_rotation : flags & ~freeze_rotation);
    }
}

#define VELOCITY(name, field, value)                                                                               \
    RADICAL_ICALL("UnityEngine.Rigidbody::get_" #name "_Injected(UnityEngine.Vector3&)", void, rb_get_##name,       \
                  (Il2CppObject* self, Vector3* out)) {                                                            \
        auto* rb = body(self);                                                                                     \
        if (out) *out = rb ? rb->velocity.field : Vector3{};                                                       \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.Rigidbody::set_" #name "_Injected(UnityEngine.Vector3&)", void, rb_set_##name,       \
                  (Il2CppObject* self, const Vector3* v)) {                                                        \
        if (auto* rb = body(self); rb && v && !rb->dynamics.kinematic) {                                          \
            rb->velocity.field = (value);                                                                          \
            rb->set_sleeping(false);                                                                               \
            mark_body_state_dirty(false);                                                                          \
        }                                                                                                          \
    }
VELOCITY(velocity, linear, *v)
// Unity 2020 masks explicit angularVelocity assignments in world coordinates.
VELOCITY(angularVelocity, angular, rb->dynamics.unlocked_rotation(*v))
#undef VELOCITY

RADICAL_ICALL("UnityEngine.Rigidbody::get_linearVelocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_get_linear_velocity_native, (intptr_t self, Vector3* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->velocity.linear : Vector3{};
}
RADICAL_ICALL("UnityEngine.Rigidbody::set_linearVelocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_set_linear_velocity_native, (intptr_t self, const Vector3* v)) {
    if (auto* rb = object_cast<Rigidbody>(self); rb && v && !rb->dynamics.kinematic) {
        rb->velocity.linear = *v;
        rb->set_sleeping(false);
        mark_body_state_dirty(false);
    }
}
RADICAL_ICALL("UnityEngine.Rigidbody::get_angularVelocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_get_angular_velocity_native, (intptr_t self, Vector3* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->velocity.angular : Vector3{};
}
RADICAL_ICALL("UnityEngine.Rigidbody::set_angularVelocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_set_angular_velocity_native, (intptr_t self, const Vector3* v)) {
    if (auto* rb = object_cast<Rigidbody>(self); rb && v && !rb->dynamics.kinematic) {
        rb->velocity.angular = rb->dynamics.unlocked_rotation(*v);
        rb->set_sleeping(false);
        mark_body_state_dirty(false);
    }
}

// Unity 6 passes the native body pointer for these pose and mass-property operations; Unity 2020 forwards to them.
RADICAL_ICALL("UnityEngine.Rigidbody::get_centerOfMass_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_center_of_mass_native, (intptr_t self, Vector3* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->mass_properties().center_of_mass : Vector3{};
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_worldCenterOfMass_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_world_center_of_mass_native, (intptr_t self, Vector3* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->world_center_of_mass() : Vector3{};
}

RADICAL_ICALL("UnityEngine.Rigidbody::GetPointVelocity_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, rb_get_point_velocity_native, (intptr_t self, const Vector3* world_point, Vector3* out)) {
    if (!out) return;
    auto* rb = object_cast<Rigidbody>(self);
    if (!rb || !world_point) {
        *out = {};
        return;
    }
    const Vector3 r = unity_math::sub(*world_point, rb->world_center_of_mass());
    *out = unity_math::add(rb->velocity.linear, unity_math::cross(rb->velocity.angular, r));
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_inertiaTensor_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_inertia_tensor_native, (intptr_t self, Vector3* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->mass_properties().inertia_tensor : Vector3{1, 1, 1};
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_inertiaTensorRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              rb_inertia_tensor_rotation_native, (intptr_t self, Quaternion* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->mass_properties().inertia_rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_position_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_position_native, (intptr_t self, Vector3* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->query_pose().position : Vector3{};
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_position_Injected(UnityEngine.Vector3&)", void, rb_set_position,
              (Il2CppObject* self, const Vector3* value)) {
    if (auto* rb = body(self); rb && value && rb->transform()) {
        rb->prepare_teleport();
        rb->transform()->set_position(*value);
        rb->set_sleeping(false);
        rb->move_position.reset();
    }
}

RADICAL_ICALL("UnityEngine.Rigidbody::get_rotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              rb_rotation_native, (intptr_t self, Quaternion* out)) {
    auto* rb = object_cast<Rigidbody>(self);
    if (out) *out = rb ? rb->query_pose().rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Rigidbody::set_rotation_Injected(UnityEngine.Quaternion&)", void, rb_set_rotation,
              (Il2CppObject* self, const Quaternion* value)) {
    if (auto* rb = body(self); rb && value && rb->transform()) {
        rb->prepare_teleport();
        rb->transform()->set_rotation(*value);
        rb->set_sleeping(false);
        rb->move_rotation.reset();
    }
}

RADICAL_ICALL("UnityEngine.Rigidbody::MovePosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              rb_move_position_native, (intptr_t self, const Vector3* value)) {
    if (auto* rb = object_cast<Rigidbody>(self); rb && value) {
        rb->move_position = *value;
        mark_body_state_dirty(!rb->dynamics.kinematic);
    }
}

RADICAL_ICALL("UnityEngine.Rigidbody::MoveRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              rb_move_rotation_native, (intptr_t self, const Quaternion* value)) {
    if (auto* rb = object_cast<Rigidbody>(self); rb && value) {
        rb->move_rotation = *value;
        mark_body_state_dirty(!rb->dynamics.kinematic);
    }
}

RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::get_centerOfMass_Injected(UnityEngine.Vector3&)", rb_center_of_mass,
                     rb_center_of_mass_native, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::get_worldCenterOfMass_Injected(UnityEngine.Vector3&)",
                     rb_world_center_of_mass, rb_world_center_of_mass_native, Vector3*)
RADICAL_DIRECT_VOID2("UnityEngine.Rigidbody::GetPointVelocity_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
                     rb_get_point_velocity, rb_get_point_velocity_native, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::get_inertiaTensor_Injected(UnityEngine.Vector3&)", rb_inertia_tensor,
                     rb_inertia_tensor_native, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::get_inertiaTensorRotation_Injected(UnityEngine.Quaternion&)",
                     rb_inertia_tensor_rotation, rb_inertia_tensor_rotation_native, Quaternion*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::get_position_Injected(UnityEngine.Vector3&)", rb_position,
                     rb_position_native, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::get_rotation_Injected(UnityEngine.Quaternion&)", rb_rotation,
                     rb_rotation_native, Quaternion*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)", rb_move_position,
                     rb_move_position_native, const Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Rigidbody::MoveRotation_Injected(UnityEngine.Quaternion&)", rb_move_rotation,
                     rb_move_rotation_native, const Quaternion*)

}  // namespace
}  // namespace radical::physics3d
