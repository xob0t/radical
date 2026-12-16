// Unity 2020 internal calls. Instance methods take a managed wrapper as their first argument.
#include <algorithm>
#include <cmath>

#include "bindings/box_collider.h"
#include "physics3d/scene.h"
#include "physics3d/world.h"
#include "player/active.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::physics3d {
namespace {

CharacterController* controller(Il2CppObject* self) {
    return object_cast<CharacterController>(managed::cached_ptr(self));
}

SphereCollider* sphere(Il2CppObject* self) {
    return object_cast<SphereCollider>(managed::cached_ptr(self));
}

CapsuleCollider* capsule(Il2CppObject* self) {
    return object_cast<CapsuleCollider>(managed::cached_ptr(self));
}

Behaviour* collider(Il2CppObject* self) {
    auto* obj = object_from_ptr(managed::cached_ptr(self));
    if (auto* c = fast_object_cast<CharacterController>(obj)) return c;
    if (auto* c = fast_object_cast<SphereCollider>(obj)) return c;
    if (auto* c = fast_object_cast<CapsuleCollider>(obj)) return c;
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

RADICAL_ICALL("UnityEngine.Collider::get_isTrigger()", bool, collider_get_trigger, (Il2CppObject* self)) {
    auto* flag = trigger_flag(object_from_ptr(managed::cached_ptr(self)));
    return flag && *flag;
}
RADICAL_ICALL("UnityEngine.Collider::set_isTrigger(System.Boolean)", void, collider_set_trigger,
              (Il2CppObject* self, bool value)) {
    if (auto* flag = trigger_flag(object_from_ptr(managed::cached_ptr(self)))) *flag = value;
}

struct WorldCapsule {
    Vector3 center, axis;
    float radius, half_segment;
};

// A sphere is the zero-segment case for both bounds and closest points.
std::optional<WorldCapsule> world_capsule(const Behaviour* c) {
    if (!c || c->is_destroyed() || !c->enabled || !c->game_object || !player::active_in_hierarchy(c->game_object))
        return {};
    const auto* t = c->game_object->transform();
    if (!t) return {};
    if (auto* sphere = fast_object_cast<SphereCollider>(c))
        return WorldCapsule{t->transform_point(sphere->shape.center), {}, scaled_radius(sphere->shape, t->lossy_scale()), 0};
    if (auto* cap = fast_object_cast<CapsuleCollider>(c)) {
        auto g = scaled_capsule(cap->shape, t->lossy_scale());
        return WorldCapsule{t->transform_point(cap->shape.center), rotate(t->rotation() * g.rotation, {0, 1, 0}),
                            g.radius, g.half_segment};
    }
    return {};
}

RADICAL_ICALL("UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)", void, collider_get_bounds,
              (Il2CppObject* self, Vector3* ret)) {
    if (!ret) return;
    if (auto c = world_capsule(collider(self))) {
        ret[0] = c->center;
        auto extent = [&](float axis) { return c->radius + c->half_segment * std::abs(axis); };
        ret[1] = {extent(c->axis.x), extent(c->axis.y), extent(c->axis.z)};
    } else {
        box_collider_bounds(object_cast<BoxCollider>(managed::cached_ptr(self)), ret[0], ret[1]);
    }
}

RADICAL_ICALL("UnityEngine.Collider::ClosestPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              collider_closest_point, (Il2CppObject* self, const Vector3* position, Vector3* ret)) {
    if (!ret || !position) return;
    auto c = world_capsule(collider(self));
    if (!c) {
        *ret = box_collider_closest_point(object_cast<BoxCollider>(managed::cached_ptr(self)), *position);
        return;
    }
    const auto a = c->axis;
    const Vector3 d{position->x - c->center.x, position->y - c->center.y, position->z - c->center.z};
    const float t = std::clamp(d.x * a.x + d.y * a.y + d.z * a.z, -c->half_segment, c->half_segment);
    const Vector3 v{d.x - t * a.x, d.y - t * a.y, d.z - t * a.z};
    const float distance = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (distance <= c->radius || !distance) {
        *ret = *position;
        return;
    }
    const float scale = c->radius / distance;
    *ret = {c->center.x + t * a.x + scale * v.x, c->center.y + t * a.y + scale * v.y,
            c->center.z + t * a.z + scale * v.z};
}

RADICAL_ICALL("UnityEngine.SphereCollider::get_center_Injected(UnityEngine.Vector3&)", void, sphere_get_center,
              (Il2CppObject* self, Vector3* ret)) {
    auto* c = sphere(self);
    if (ret) *ret = c ? c->shape.center : Vector3{};
}
RADICAL_ICALL("UnityEngine.SphereCollider::set_center_Injected(UnityEngine.Vector3&)", void, sphere_set_center,
              (Il2CppObject* self, const Vector3* value)) {
    if (auto* c = sphere(self); c && value) c->shape.center = *value;
}
RADICAL_ICALL("UnityEngine.SphereCollider::get_radius()", float, sphere_get_radius, (Il2CppObject* self)) {
    auto* c = sphere(self);
    return c ? c->shape.radius : 0.f;
}
RADICAL_ICALL("UnityEngine.SphereCollider::set_radius(System.Single)", void, sphere_set_radius,
              (Il2CppObject* self, float value)) {
    if (auto* c = sphere(self)) c->shape.radius = value;
}

RADICAL_ICALL("UnityEngine.CapsuleCollider::get_center_Injected(UnityEngine.Vector3&)", void, capsule_get_center,
              (Il2CppObject* self, Vector3* ret)) {
    auto* c = capsule(self);
    if (ret) *ret = c ? c->shape.center : Vector3{};
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_center_Injected(UnityEngine.Vector3&)", void, capsule_set_center,
              (Il2CppObject* self, const Vector3* value)) {
    if (auto* c = capsule(self); c && value) c->shape.center = *value;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::get_radius()", float, capsule_get_radius, (Il2CppObject* self)) {
    auto* c = capsule(self);
    return c ? c->shape.radius : 0.f;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_radius(System.Single)", void, capsule_set_radius,
              (Il2CppObject* self, float value)) {
    if (auto* c = capsule(self)) c->shape.radius = value;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::get_height()", float, capsule_get_height, (Il2CppObject* self)) {
    auto* c = capsule(self);
    return c ? c->shape.height : 0.f;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_height(System.Single)", void, capsule_set_height,
              (Il2CppObject* self, float value)) {
    if (auto* c = capsule(self)) c->shape.height = value;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::get_direction()", int32_t, capsule_get_direction, (Il2CppObject* self)) {
    auto* c = capsule(self);
    return c ? c->shape.direction : 0;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_direction(System.Int32)", void, capsule_set_direction,
              (Il2CppObject* self, int32_t value)) {
    if (auto* c = capsule(self); c && unsigned(value) < 3) c->shape.direction = value;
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
    if (value) set_gravity(*value);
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
