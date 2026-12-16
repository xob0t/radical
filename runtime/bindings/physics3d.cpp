// Unity 2020 internal calls. Instance methods take a managed wrapper as their first argument.
#include "bindings/box_collider.h"
#include "physics3d/scene.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::physics3d {
namespace {

CharacterController* controller(Il2CppObject* self) {
    return object_cast<CharacterController>(managed::cached_ptr(self));
}

Behaviour* collider(Il2CppObject* self) {
    auto* obj = object_from_ptr(managed::cached_ptr(self));
    if (auto* c = fast_object_cast<CharacterController>(obj)) return c;
    return fast_object_cast<BoxCollider>(obj);
}

RADICAL_ICALL("UnityEngine.Collider::get_enabled()", bool, collider_enabled, (Il2CppObject* self)) {
    auto* c = collider(self);
    return c && c->enabled;
}

RADICAL_ICALL("UnityEngine.Collider::set_enabled(System.Boolean)", void, collider_set_enabled,
              (Il2CppObject* self, bool value)) {
    if (auto* c = collider(self)) {
        player::set_behaviour_enabled(c, value);
        if (auto* cc = fast_object_cast<CharacterController>(c); cc && !value) cc->collision_flags = 0;
    }
}

#define CONTROLLER_FLOAT(name, field)                                                                              \
    RADICAL_ICALL("UnityEngine.CharacterController::get_" #name "()", float, cc_get_##name, (Il2CppObject* self)) { \
        auto* c = controller(self);                                                                                \
        return c ? c->shape.field : 0.f;                                                                           \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.CharacterController::set_" #name "(System.Single)", void, cc_set_##name,             \
                  (Il2CppObject* self, float value)) {                                                             \
        if (auto* c = controller(self)) c->shape.field = value;                                                    \
    }

CONTROLLER_FLOAT(radius, radius)
CONTROLLER_FLOAT(height, height)
CONTROLLER_FLOAT(slopeLimit, slope_limit)
CONTROLLER_FLOAT(stepOffset, step_offset)
CONTROLLER_FLOAT(skinWidth, skin_width)
CONTROLLER_FLOAT(minMoveDistance, min_move_distance)
#undef CONTROLLER_FLOAT

RADICAL_ICALL("UnityEngine.CharacterController::get_center_Injected(UnityEngine.Vector3&)", void, cc_get_center,
              (Il2CppObject* self, Vector3* ret)) {
    auto* c = controller(self);
    if (ret) *ret = c ? c->shape.center : Vector3{};
}

RADICAL_ICALL("UnityEngine.CharacterController::set_center_Injected(UnityEngine.Vector3&)", void, cc_set_center,
              (Il2CppObject* self, const Vector3* value)) {
    if (auto* c = controller(self); c && value) c->shape.center = *value;
}

RADICAL_ICALL("UnityEngine.CharacterController::Move_Injected(UnityEngine.Vector3&)", int32_t, cc_move,
              (Il2CppObject* self, const Vector3* motion)) {
    return motion ? move(controller(self), *motion) : 0;
}

RADICAL_ICALL("UnityEngine.CharacterController::get_collisionFlags()", int32_t, cc_flags, (Il2CppObject* self)) {
    auto* c = controller(self);
    return c ? c->collision_flags : 0;
}

RADICAL_ICALL("UnityEngine.CharacterController::get_isGrounded()", bool, cc_grounded, (Il2CppObject* self)) {
    return (cc_flags(self) & ControllerMove::Below) != 0;
}

RADICAL_ICALL("UnityEngine.Physics::get_gravity_Injected(UnityEngine.Vector3&)", void, physics_gravity, (Vector3* ret)) {
    if (ret) *ret = settings().gravity;
}

RADICAL_ICALL("UnityEngine.Physics::set_gravity_Injected(UnityEngine.Vector3&)", void, physics_set_gravity,
              (const Vector3* value)) {
    if (value) settings().gravity = *value;
}

RADICAL_ICALL("UnityEngine.Physics::IgnoreLayerCollision(System.Int32,System.Int32,System.Boolean)", void,
              ignore_layers, (int32_t a, int32_t b, bool ignore)) {
    if (unsigned(a) >= 32 || unsigned(b) >= 32) return;
    auto& rows = settings().layers;
    if (ignore) {
        rows[a] &= ~(1u << b);
        rows[b] &= ~(1u << a);
    } else {
        rows[a] |= 1u << b;
        rows[b] |= 1u << a;
    }
}

RADICAL_ICALL("UnityEngine.Physics::GetIgnoreLayerCollision(System.Int32,System.Int32)", bool,
              get_ignore_layers, (int32_t a, int32_t b)) {
    if (unsigned(a) >= 32 || unsigned(b) >= 32) return false;
    const auto& rows = settings().layers;
    return !(rows[a] & (1u << b)) || !(rows[b] & (1u << a));
}

RADICAL_ICALL("UnityEngine.Physics::SyncTransforms()", void, physics_sync, ()) { sync_transforms(); }

}  // namespace
}  // namespace radical::physics3d
