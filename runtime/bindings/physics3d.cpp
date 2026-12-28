// Unity 2020 instance methods take a managed wrapper. Unity 6 passes the native pointer.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "assets/assets.h"
#include "bindings/box_collider.h"
#include "bindings/direct.h"
#include "bindings/marshal.h"
#include "physics3d/scene.h"
#include "physics3d/world.h"
#include "player/active.h"
#include "player/player.h"
#include "render/objects.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::physics3d {
namespace {

CharacterController* controller(Il2CppObject* self) {
    return object_cast<CharacterController>(managed::cached_ptr(self));
}

Behaviour* native_collider(Object* obj) {
    if (auto* c = fast_object_cast<CharacterController>(obj)) return c;
    if (auto* c = fast_object_cast<MeshCollider>(obj)) return c;
    if (auto* c = fast_object_cast<SphereCollider>(obj)) return c;
    if (auto* c = fast_object_cast<CapsuleCollider>(obj)) return c;
    return fast_object_cast<BoxCollider>(obj);
}

Behaviour* collider(intptr_t self) { return native_collider(object_from_ptr(self)); }
Behaviour* collider(Il2CppObject* self) { return native_collider(object_from_ptr(managed::cached_ptr(self))); }

RADICAL_ICALL("UnityEngine.ContactPoint::GetColliderByInstanceID(System.Int32)", Il2CppObject*,
              contact_collider, (int32_t id)) {
    auto* c = native_collider(find_object(id));
    return c && !c->destroying ? managed::wrapper_of(c) : nullptr;
}

RADICAL_ICALL("UnityEngine.Collider::get_enabled_Injected(System.IntPtr)", bool, collider_enabled_native, (intptr_t self)) {
    auto* c = collider(self);
    return c && c->enabled;
}

RADICAL_ICALL("UnityEngine.Collider::set_enabled_Injected(System.IntPtr,System.Boolean)", void, collider_set_enabled_native,
              (intptr_t self, bool value)) {
    if (auto* c = collider(self)) {
        player::set_behaviour_enabled(c, value);
        if (auto* cc = fast_object_cast<CharacterController>(c); cc && !value) cc->collision_flags = 0;
    }
}

RADICAL_DIRECT_GET("UnityEngine.Collider::get_enabled()", bool, collider_enabled, collider_enabled_native)
RADICAL_DIRECT_SET("UnityEngine.Collider::set_enabled(System.Boolean)", collider_set_enabled,
                   collider_set_enabled_native, bool)

RADICAL_ICALL("UnityEngine.Collider::get_isTrigger_Injected(System.IntPtr)", bool, collider_get_trigger_native,
              (intptr_t self)) {
    auto* flag = trigger_flag(object_from_ptr(self));
    return flag && *flag;
}
RADICAL_ICALL("UnityEngine.Collider::set_isTrigger_Injected(System.IntPtr,System.Boolean)", void,
              collider_set_trigger_native, (intptr_t self, bool value)) {
    auto* obj = object_from_ptr(self);
    if (auto* flag = trigger_flag(obj); flag && *flag != value) {
        *flag = value;
        note_state_changed(static_cast<Component*>(obj));
    }
}
RADICAL_DIRECT_GET("UnityEngine.Collider::get_isTrigger()", bool, collider_get_trigger, collider_get_trigger_native)
RADICAL_DIRECT_SET("UnityEngine.Collider::set_isTrigger(System.Boolean)", collider_set_trigger,
                   collider_set_trigger_native, bool)

struct ColliderMaterialSlot {
    Behaviour* comp = nullptr;
    int32_t* material_id = nullptr;
    bool* instanced = nullptr;
};

ColliderMaterialSlot collider_material_slot(Object* obj) {
    if (auto* c = fast_object_cast<BoxCollider>(obj)) return {c, &c->material_id, &c->material_instanced};
    if (auto* c = fast_object_cast<SphereCollider>(obj)) return {c, &c->material_id, &c->material_instanced};
    if (auto* c = fast_object_cast<CapsuleCollider>(obj)) return {c, &c->material_id, &c->material_instanced};
    if (auto* c = fast_object_cast<MeshCollider>(obj)) return {c, &c->material_id, &c->material_instanced};
    return {};
}

PhysicsMaterial* collider_shared_material(intptr_t self) {
    auto slot = collider_material_slot(object_from_ptr(self));
    return slot.material_id ? physics_material(*slot.material_id) : nullptr;
}

void collider_set_material_impl(intptr_t self, intptr_t value) {
    auto slot = collider_material_slot(object_from_ptr(self));
    if (!slot.comp) return;
    auto* mat = object_cast<PhysicsMaterial>(value);
    const int32_t next = mat ? mat->instance_id : 0;
    *slot.instanced = false;
    if (*slot.material_id != next) {
        *slot.material_id = next;
        note_state_changed(slot.comp);
    }
}

PhysicsMaterial* collider_instanced_material(intptr_t self) {
    auto slot = collider_material_slot(object_from_ptr(self));
    if (!slot.comp) return nullptr;
    PhysicsMaterial* cur = physics_material(*slot.material_id);
    if (*slot.instanced && cur) return cur;
    auto* inst = new PhysicsMaterial();
    inst->managed_class = assets::engine_class(int32_t(ClassID::PhysicsMaterial));
    if (cur) {
        inst->name = cur->name + " (Instance)";
        inst->surface = cur->surface;
    } else {
        inst->name = "Default (Instance)";
        inst->surface = surface_of(0);
    }
    *slot.material_id = inst->instance_id;
    *slot.instanced = true;
    return inst;
}

RADICAL_ICALL("UnityEngine.Collider::get_sharedMaterial_Injected(System.IntPtr)", intptr_t,
              collider_get_shared_material_native, (intptr_t self)) {
    return managed::return_object(collider_shared_material(self));
}
RADICAL_ICALL("UnityEngine.Collider::set_sharedMaterial_Injected(System.IntPtr,System.IntPtr)", void,
              collider_set_shared_material_native, (intptr_t self, intptr_t value)) {
    collider_set_material_impl(self, value);
}
RADICAL_ICALL("UnityEngine.Collider::get_material_Injected(System.IntPtr)", intptr_t,
              collider_get_material_native, (intptr_t self)) {
    return managed::return_object(collider_instanced_material(self));
}
RADICAL_ICALL("UnityEngine.Collider::set_material_Injected(System.IntPtr,System.IntPtr)", void,
              collider_set_material_native, (intptr_t self, intptr_t value)) {
    collider_set_material_impl(self, value);
}
RADICAL_DIRECT_GET_OBJ("UnityEngine.Collider::get_sharedMaterial()", collider_get_shared_material,
                       collider_shared_material)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Collider::set_sharedMaterial(UnityEngine.PhysicMaterial)",
                       collider_set_shared_material, collider_set_shared_material_native)
RADICAL_DIRECT_GET_OBJ("UnityEngine.Collider::get_material()", collider_get_material, collider_instanced_material)
RADICAL_DIRECT_SET_OBJ("UnityEngine.Collider::set_material(UnityEngine.PhysicMaterial)",
                       collider_set_material, collider_set_material_native)

// --- PhysicsMaterial (Unity 6) / PhysicMaterial (Unity 2020) ------------------------------------

void create_dynamics_material(Il2CppObject* self, std::string name) {
    if (!self) return;
    auto* m = new PhysicsMaterial();
    m->name = std::move(name);
    m->managed_class = il2cpp::il2cpp_object_get_class(self);
    managed::bind_wrapper(m, self);
}

RADICAL_ICALL("UnityEngine.PhysicsMaterial::Internal_CreateDynamicsMaterial_Injected(UnityEngine.PhysicsMaterial,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, physics_material_create_native, (Il2CppObject* self, managed::ManagedSpanWrapper* name)) {
    create_dynamics_material(self, name ? managed::to_utf8(name) : std::string());
}

RADICAL_ICALL("UnityEngine.PhysicMaterial::Internal_CreateDynamicsMaterial(UnityEngine.PhysicMaterial,System.String)",
              void, physic_material_create_direct, (Il2CppObject* self, Il2CppString* name)) {
    create_dynamics_material(self, managed::to_utf8(name));
}

float clamp_friction(float v, float fallback) {
    if (std::isnan(v)) return fallback;
    return v > 0.f ? std::min(v, std::numeric_limits<float>::max()) : 0.f;
}

float clamp_bounciness(float v, float fallback) {
    if (!std::isfinite(v)) return fallback;
    return std::clamp(v, 0.f, 1.f);
}

Combine clamp_combine(int32_t v) {
    return (v >= 0 && v <= 3) ? Combine(v) : Combine::Average;
}

#define PMAT_PROP(name, type, cs6, cs2020, getter_expr, setter_expr)                                               \
    RADICAL_ICALL("UnityEngine.PhysicsMaterial::get_" #name "_Injected(System.IntPtr)", type,                      \
                  pmat_get_##name##_native, (intptr_t self)) {                                                     \
        auto* m = object_cast<PhysicsMaterial>(self);                                                              \
        return m ? type(getter_expr) : type{};                                                                     \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.PhysicsMaterial::set_" #name "_Injected(System.IntPtr," cs6 ")", void,              \
                  pmat_set_##name##_native, (intptr_t self, type v)) {                                             \
        if (auto* m = object_cast<PhysicsMaterial>(self)) {                                                        \
            const auto before = m->surface;                                                                        \
            setter_expr;                                                                                           \
            if (!(m->surface == before)) note_material_changed(m);                                                 \
        }                                                                                                          \
    }                                                                                                              \
    RADICAL_DIRECT_GET("UnityEngine.PhysicMaterial::get_" #name "()", type, pmat_get_##name,                       \
                       pmat_get_##name##_native)                                                                   \
    RADICAL_DIRECT_SET("UnityEngine.PhysicMaterial::set_" #name "(" cs2020 ")", pmat_set_##name,                   \
                       pmat_set_##name##_native, type)

PMAT_PROP(bounciness, float, "System.Single", "System.Single", m->surface.bounciness,
          m->surface.bounciness = clamp_bounciness(v, m->surface.bounciness))
PMAT_PROP(dynamicFriction, float, "System.Single", "System.Single", m->surface.dynamic_friction,
          m->surface.dynamic_friction = clamp_friction(v, m->surface.dynamic_friction))
PMAT_PROP(staticFriction, float, "System.Single", "System.Single", m->surface.static_friction,
          m->surface.static_friction = clamp_friction(v, m->surface.static_friction))
PMAT_PROP(frictionCombine, int32_t, "UnityEngine.PhysicsMaterialCombine", "UnityEngine.PhysicMaterialCombine",
          m->surface.friction_combine, m->surface.friction_combine = clamp_combine(v))
PMAT_PROP(bounceCombine, int32_t, "UnityEngine.PhysicsMaterialCombine", "UnityEngine.PhysicMaterialCombine",
          m->surface.bounce_combine, m->surface.bounce_combine = clamp_combine(v))
#undef PMAT_PROP

render::Mesh* shared_mesh(intptr_t self) {
    auto* c = object_cast<MeshCollider>(self);
    return c ? fast_object_cast<render::Mesh>(find_object(c->mesh_id)) : nullptr;
}

RADICAL_ICALL("UnityEngine.MeshCollider::get_sharedMesh_Injected(System.IntPtr)", intptr_t, mesh_get_shared_native,
              (intptr_t self)) {
    return managed::return_object(shared_mesh(self));
}

RADICAL_ICALL("UnityEngine.MeshCollider::set_sharedMesh_Injected(System.IntPtr,System.IntPtr)", void,
              mesh_set_shared_native, (intptr_t self, intptr_t value)) {
    if (auto* c = object_cast<MeshCollider>(self)) {
        auto* mesh = object_cast<render::Mesh>(value);
        const int32_t next = mesh ? mesh->instance_id : 0;
        if (c->mesh_id != next) {
            c->mesh_id = next;
            note_state_changed(c);
        }
    }
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.MeshCollider::get_sharedMesh()", mesh_get_shared, shared_mesh)
RADICAL_DIRECT_SET_OBJ("UnityEngine.MeshCollider::set_sharedMesh(UnityEngine.Mesh)", mesh_set_shared,
                       mesh_set_shared_native)

RADICAL_ICALL("UnityEngine.MeshCollider::get_convex_Injected(System.IntPtr)", bool, mesh_get_convex_native,
              (intptr_t self)) {
    auto* c = object_cast<MeshCollider>(self);
    return c && c->convex;
}

RADICAL_ICALL("UnityEngine.MeshCollider::set_convex_Injected(System.IntPtr,System.Boolean)", void,
              mesh_set_convex_native, (intptr_t self, bool value)) {
    if (auto* c = object_cast<MeshCollider>(self); c && c->convex != value) {
        c->convex = value;
        note_state_changed(c);
    }
}

RADICAL_DIRECT_GET("UnityEngine.MeshCollider::get_convex()", bool, mesh_get_convex, mesh_get_convex_native)
RADICAL_DIRECT_SET("UnityEngine.MeshCollider::set_convex(System.Boolean)", mesh_set_convex, mesh_set_convex_native, bool)

RADICAL_ICALL("UnityEngine.MeshCollider::get_cookingOptions_Injected(System.IntPtr)", int32_t,
              mesh_get_cooking_native, (intptr_t self)) {
    auto* c = object_cast<MeshCollider>(self);
    return c ? c->cooking_options : 0;
}

RADICAL_ICALL("UnityEngine.MeshCollider::set_cookingOptions_Injected(System.IntPtr,UnityEngine.MeshColliderCookingOptions)",
              void, mesh_set_cooking_native, (intptr_t self, int32_t value)) {
    if (auto* c = object_cast<MeshCollider>(self)) {
        const bool fast = c->fast_midphase();
        c->cooking_options = value;
        if (!c->convex && supports_fast_midphase() && c->fast_midphase() != fast) note_state_changed(c);
    }
}

RADICAL_DIRECT_GET("UnityEngine.MeshCollider::get_cookingOptions()", int32_t, mesh_get_cooking, mesh_get_cooking_native)
RADICAL_DIRECT_SET("UnityEngine.MeshCollider::set_cookingOptions(UnityEngine.MeshColliderCookingOptions)",
                   mesh_set_cooking, mesh_set_cooking_native, int32_t)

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
        // Rotate the actual capsule axis once. Composing an extra quarter
        // turn introduces rounding into the world-space endpoints.
        const auto axis = cap->shape.direction == 0 ? Vector3{1, 0, 0} :
                          cap->shape.direction == 2 ? Vector3{0, 0, 1} : Vector3{0, 1, 0};
        return WorldCapsule{t->transform_point(cap->shape.center), rotate(t->rotation(), axis),
                            g.radius, g.half_segment};
    }
    return {};
}

RADICAL_ICALL("UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)", void, collider_get_bounds,
              (Il2CppObject* self, Vector3* ret)) {
    if (!ret) return;
    sync_transforms_if_needed();
    if (auto* c = object_cast<MeshCollider>(managed::cached_ptr(self))) {
        ret[0] = ret[1] = {};
        auto* mesh = shared_mesh(managed::cached_ptr(self));
        if (mesh && c->enabled && c->game_object && player::active_in_hierarchy(c->game_object)) {
            const auto e = mesh->extents;
            collider_world_bounds(c->game_object->transform(), mesh->center, {2 * e.x, 2 * e.y, 2 * e.z}, ret[0], ret[1]);
        }
    } else if (auto c = world_capsule(collider(self))) {
        // PhysX stores the minimum and maximum. Unity's Bounds converts
        // those rounded endpoints back to a center and half extents.
        auto bounds = [&](float position, float axis, float& center, float& extent) {
            const float span = c->radius + c->half_segment * std::abs(axis);
            const float lo = position - span, hi = position + span;
            center = (lo + hi) * 0.5f;
            extent = (hi - lo) * 0.5f;
        };
        bounds(c->center.x, c->axis.x, ret[0].x, ret[1].x);
        bounds(c->center.y, c->axis.y, ret[0].y, ret[1].y);
        bounds(c->center.z, c->axis.z, ret[0].z, ret[1].z);
    } else {
        box_collider_bounds(object_cast<BoxCollider>(managed::cached_ptr(self)), ret[0], ret[1]);
    }
}

RADICAL_ICALL("UnityEngine.Collider::ClosestPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              collider_closest_point, (Il2CppObject* self, const Vector3* position, Vector3* ret)) {
    if (!ret || !position) return;
    sync_transforms_if_needed();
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

RADICAL_ICALL("UnityEngine.SphereCollider::get_center_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              sphere_get_center_native, (intptr_t self, Vector3* ret)) {
    auto* c = object_cast<SphereCollider>(self);
    if (ret) *ret = c ? c->shape.center : Vector3{};
}
RADICAL_ICALL("UnityEngine.SphereCollider::set_center_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              sphere_set_center_native, (intptr_t self, const Vector3* value)) {
    if (auto* c = object_cast<SphereCollider>(self); c && value &&
        (c->shape.center.x != value->x || c->shape.center.y != value->y || c->shape.center.z != value->z)) {
        c->shape.center = *value;
        note_state_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.SphereCollider::get_radius_Injected(System.IntPtr)", float, sphere_get_radius_native,
              (intptr_t self)) {
    auto* c = object_cast<SphereCollider>(self);
    return c ? c->shape.radius : 0.f;
}
RADICAL_ICALL("UnityEngine.SphereCollider::set_radius_Injected(System.IntPtr,System.Single)", void,
              sphere_set_radius_native, (intptr_t self, float value)) {
    if (auto* c = object_cast<SphereCollider>(self); c && c->shape.radius != value) {
        c->shape.radius = value;
        note_state_changed(c);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.SphereCollider::get_center_Injected(UnityEngine.Vector3&)", sphere_get_center,
                     sphere_get_center_native, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.SphereCollider::set_center_Injected(UnityEngine.Vector3&)", sphere_set_center,
                     sphere_set_center_native, const Vector3*)
RADICAL_DIRECT_GET("UnityEngine.SphereCollider::get_radius()", float, sphere_get_radius, sphere_get_radius_native)
RADICAL_DIRECT_SET("UnityEngine.SphereCollider::set_radius(System.Single)", sphere_set_radius,
                   sphere_set_radius_native, float)

RADICAL_ICALL("UnityEngine.CapsuleCollider::get_center_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              capsule_get_center_native, (intptr_t self, Vector3* ret)) {
    auto* c = object_cast<CapsuleCollider>(self);
    if (ret) *ret = c ? c->shape.center : Vector3{};
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_center_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              capsule_set_center_native, (intptr_t self, const Vector3* value)) {
    if (auto* c = object_cast<CapsuleCollider>(self); c && value &&
        (c->shape.center.x != value->x || c->shape.center.y != value->y || c->shape.center.z != value->z)) {
        c->shape.center = *value;
        note_state_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::get_radius_Injected(System.IntPtr)", float, capsule_get_radius_native,
              (intptr_t self)) {
    auto* c = object_cast<CapsuleCollider>(self);
    return c ? c->shape.radius : 0.f;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_radius_Injected(System.IntPtr,System.Single)", void,
              capsule_set_radius_native, (intptr_t self, float value)) {
    if (auto* c = object_cast<CapsuleCollider>(self); c && c->shape.radius != value) {
        c->shape.radius = value;
        note_state_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::get_height_Injected(System.IntPtr)", float, capsule_get_height_native,
              (intptr_t self)) {
    auto* c = object_cast<CapsuleCollider>(self);
    return c ? c->shape.height : 0.f;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_height_Injected(System.IntPtr,System.Single)", void,
              capsule_set_height_native, (intptr_t self, float value)) {
    if (auto* c = object_cast<CapsuleCollider>(self); c && c->shape.height != value) {
        c->shape.height = value;
        note_state_changed(c);
    }
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::get_direction_Injected(System.IntPtr)", int32_t,
              capsule_get_direction_native, (intptr_t self)) {
    auto* c = object_cast<CapsuleCollider>(self);
    return c ? c->shape.direction : 0;
}
RADICAL_ICALL("UnityEngine.CapsuleCollider::set_direction_Injected(System.IntPtr,System.Int32)", void,
              capsule_set_direction_native, (intptr_t self, int32_t value)) {
    if (auto* c = object_cast<CapsuleCollider>(self); c && unsigned(value) < 3 && c->shape.direction != value) {
        c->shape.direction = value;
        note_state_changed(c);
    }
}
RADICAL_DIRECT_VOID1("UnityEngine.CapsuleCollider::get_center_Injected(UnityEngine.Vector3&)", capsule_get_center,
                     capsule_get_center_native, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.CapsuleCollider::set_center_Injected(UnityEngine.Vector3&)", capsule_set_center,
                     capsule_set_center_native, const Vector3*)
RADICAL_DIRECT_GET("UnityEngine.CapsuleCollider::get_radius()", float, capsule_get_radius, capsule_get_radius_native)
RADICAL_DIRECT_SET("UnityEngine.CapsuleCollider::set_radius(System.Single)", capsule_set_radius,
                   capsule_set_radius_native, float)
RADICAL_DIRECT_GET("UnityEngine.CapsuleCollider::get_height()", float, capsule_get_height, capsule_get_height_native)
RADICAL_DIRECT_SET("UnityEngine.CapsuleCollider::set_height(System.Single)", capsule_set_height,
                   capsule_set_height_native, float)
RADICAL_DIRECT_GET("UnityEngine.CapsuleCollider::get_direction()", int32_t, capsule_get_direction,
                   capsule_get_direction_native)
RADICAL_DIRECT_SET("UnityEngine.CapsuleCollider::set_direction(System.Int32)", capsule_set_direction,
                   capsule_set_direction_native, int32_t)

#define CONTROLLER_FLOAT(name, field)                                                                              \
    RADICAL_ICALL("UnityEngine.CharacterController::get_" #name "()", float, cc_get_##name, (Il2CppObject* self)) { \
        auto* c = controller(self);                                                                                \
        return c ? c->shape.field : 0.f;                                                                           \
    }                                                                                                              \
    RADICAL_ICALL("UnityEngine.CharacterController::set_" #name "(System.Single)", void, cc_set_##name,             \
                  (Il2CppObject* self, float value)) {                                                             \
        if (auto* c = controller(self); c && c->shape.field != value) {                                            \
            c->shape.field = value;                                                                                \
            note_state_changed(c);                                                                                 \
        }                                                                                                          \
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
    if (auto* c = controller(self); c && value &&
        (c->shape.center.x != value->x || c->shape.center.y != value->y || c->shape.center.z != value->z)) {
        c->shape.center = *value;
        note_state_changed(c);
    }
}

RADICAL_ICALL("UnityEngine.CharacterController::Move_Injected(System.IntPtr,UnityEngine.Vector3&)", int32_t,
              cc_move_native, (intptr_t self, const Vector3* motion)) {
    return motion ? move(object_cast<CharacterController>(self), *motion) : 0;
}

RADICAL_DIRECT_CALL1("UnityEngine.CharacterController::Move_Injected(UnityEngine.Vector3&)", int32_t, cc_move,
                     cc_move_native, const Vector3*)

RADICAL_ICALL("UnityEngine.CharacterController::SimpleMove_Injected(System.IntPtr,UnityEngine.Vector3&)", bool,
              cc_simple_move_native, (intptr_t self, const Vector3* speed)) {
    auto* c = object_cast<CharacterController>(self);
    if (!c || !speed) return false;
    const auto& time = player::state;
    const float dt = time.in_fixed_update ? time.fixed_step_delta_time : time.delta_time;
    if (!(dt > 0.f) || !std::isfinite(dt)) return (c->collision_flags & ControllerMove::Below) != 0;
    const bool was_grounded = (c->collision_flags & ControllerMove::Below) != 0;
    const Vector3 g = settings().gravity;
    const Vector3 vel{
        speed->x + g.x * dt,
        (was_grounded ? 0.f : c->velocity.y) + g.y * dt,
        speed->z + g.z * dt,
    };
    const int32_t flags = move(c, {vel.x * dt, vel.y * dt, vel.z * dt});
    return (flags & ControllerMove::Below) != 0;
}

RADICAL_DIRECT_CALL1("UnityEngine.CharacterController::SimpleMove_Injected(UnityEngine.Vector3&)", bool,
                     cc_simple_move, cc_simple_move_native, const Vector3*)

RADICAL_ICALL("UnityEngine.CharacterController::get_velocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              cc_get_velocity_native, (intptr_t self, Vector3* ret)) {
    auto* c = object_cast<CharacterController>(self);
    if (ret) *ret = c ? c->velocity : Vector3{};
}

RADICAL_DIRECT_VOID1("UnityEngine.CharacterController::get_velocity_Injected(UnityEngine.Vector3&)", cc_get_velocity,
                     cc_get_velocity_native, Vector3*)

RADICAL_ICALL("UnityEngine.CharacterController::set_radius_Injected(System.IntPtr,System.Single)", void,
              cc_set_radius_native, (intptr_t self, float value)) {
    if (auto* c = object_cast<CharacterController>(self); c && c->shape.radius != value) {
        c->shape.radius = value;
        note_state_changed(c);
    }
}

RADICAL_ICALL("UnityEngine.CharacterController::set_height_Injected(System.IntPtr,System.Single)", void,
              cc_set_height_native, (intptr_t self, float value)) {
    if (auto* c = object_cast<CharacterController>(self); c && c->shape.height != value) {
        c->shape.height = value;
        note_state_changed(c);
    }
}

RADICAL_ICALL("UnityEngine.CharacterController::get_collisionFlags()", int32_t, cc_flags, (Il2CppObject* self)) {
    auto* c = controller(self);
    return c ? c->collision_flags : 0;
}

RADICAL_ICALL("UnityEngine.CharacterController::get_isGrounded()", bool, cc_grounded, (Il2CppObject* self)) {
    return (cc_flags(self) & ControllerMove::Below) != 0;
}

RADICAL_ICALL("UnityEngine.Physics::get_defaultContactOffset()", float, default_contact_offset, ()) {
    return settings().contact_offset;
}

RADICAL_ICALL("UnityEngine.Physics::get_bounceThreshold()", float, physics_get_bounce_threshold, ()) {
    return settings().bounce_threshold;
}

RADICAL_ICALL("UnityEngine.Physics::set_bounceThreshold(System.Single)", void, physics_set_bounce_threshold,
              (float value)) {
    if (std::isfinite(value)) set_bounce_threshold(std::max(0.f, value));
}

RADICAL_ICALL("UnityEngine.Physics::get_sleepThreshold()", float, physics_get_sleep_threshold, ()) {
    return settings().body_defaults.sleep_threshold;
}

RADICAL_ICALL("UnityEngine.Physics::set_sleepThreshold(System.Single)", void, physics_set_sleep_threshold,
              (float value)) {
    if (std::isfinite(value)) settings().body_defaults.sleep_threshold = std::max(0.f, value);
}

RADICAL_ICALL("UnityEngine.Physics::get_defaultMaxAngularSpeed()", float, default_max_angular_speed, ()) {
    return settings().body_defaults.max_angular_velocity;
}

RADICAL_ICALL("UnityEngine.Physics::set_defaultMaxAngularSpeed(System.Single)", void, set_default_max_angular_speed,
              (float value)) {
    if (std::isfinite(value)) settings().body_defaults.max_angular_velocity = std::max(0.f, value);
}

RADICAL_ICALL("UnityEngine.Physics::get_defaultMaxDepenetrationVelocity()", float, default_depenetration, ()) {
    return settings().body_defaults.max_depenetration_velocity;
}

RADICAL_ICALL("UnityEngine.Physics::get_defaultSolverIterations()", int32_t, default_iterations, ()) {
    return settings().body_defaults.iterations;
}

RADICAL_ICALL("UnityEngine.Physics::get_defaultSolverVelocityIterations()", int32_t, default_velocity_iterations, ()) {
    return settings().body_defaults.velocity_iterations;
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
    const uint32_t old_a = rows[a], old_b = rows[b];
    if (ignore) {
        rows[a] &= ~(1u << b);
        rows[b] &= ~(1u << a);
    } else {
        rows[a] |= 1u << b;
        rows[b] |= 1u << a;
    }
    if (rows[a] != old_a || rows[b] != old_b) mark_dirty();
}

RADICAL_ICALL("UnityEngine.Physics::GetIgnoreLayerCollision(System.Int32,System.Int32)", bool,
              get_ignore_layers, (int32_t a, int32_t b)) {
    if (unsigned(a) >= 32 || unsigned(b) >= 32) return false;
    const auto& rows = settings().layers;
    return !(rows[a] & (1u << b)) || !(rows[b] & (1u << a));
}

RADICAL_ICALL("UnityEngine.Physics::IgnoreCollision_Injected(System.IntPtr,System.IntPtr,System.Boolean)", void,
              physics_ignore_collision_native, (intptr_t a, intptr_t b, bool ignore)) {
    set_ignore_collision(collider(a), collider(b), ignore);
}

RADICAL_ICALL("UnityEngine.Physics::GetIgnoreCollision_Injected(System.IntPtr,System.IntPtr)", bool,
              physics_get_ignore_collision_native, (intptr_t a, intptr_t b)) {
    return get_ignore_collision(collider(a), collider(b));
}

RADICAL_ICALL("UnityEngine.Physics::IgnoreCollision(UnityEngine.Collider,UnityEngine.Collider,System.Boolean)", void,
              physics_ignore_collision, (Il2CppObject* a, Il2CppObject* b, bool ignore)) {
    set_ignore_collision(collider(a), collider(b), ignore);
}

RADICAL_ICALL("UnityEngine.Physics::GetIgnoreCollision(UnityEngine.Collider,UnityEngine.Collider)", bool,
              physics_get_ignore_collision, (Il2CppObject* a, Il2CppObject* b)) {
    return get_ignore_collision(collider(a), collider(b));
}

RADICAL_ICALL("UnityEngine.Physics::get_autoSyncTransforms()", bool, physics_get_auto_sync, ()) {
    return settings().auto_sync_transforms;
}

RADICAL_ICALL("UnityEngine.Physics::set_autoSyncTransforms(System.Boolean)", void, physics_set_auto_sync, (bool value)) {
    settings().auto_sync_transforms = value;
}

RADICAL_ICALL("UnityEngine.Physics::SyncTransforms()", void, physics_sync, ()) { sync_transforms(); }

// Unity 2020 ContactPoint is a sequential value type. Collision itself is a
// managed class, so look up its reference and value fields independently.
struct ContactPoint {
    Vector3 point, normal;
    int32_t self, other;
    float separation;
};
static_assert(sizeof(ContactPoint) == 36);

struct CollisionLayout {
    Il2CppClass* collision = managed::find_class("UnityEngine", "Collision");
    Il2CppClass* point = managed::find_class("UnityEngine", "ContactPoint");
    size_t offset(const char* name) const {
        auto* field = collision ? il2cpp::il2cpp_class_get_field_from_name(collision, name) : nullptr;
        return field ? il2cpp::il2cpp_field_get_offset(field) : 0;
    }
    size_t impulse = offset("m_Impulse"), relative = offset("m_RelativeVelocity");
    size_t body = offset("m_Body"), collider = offset("m_Collider");
    size_t count = offset("m_ContactCount"), contacts = offset("m_ReusedContacts");
    // Newer Unity players use a different, native contact-stream ABI.
    bool supported = impulse && relative && body && collider && count && contacts && point &&
                     il2cpp::il2cpp_class_array_element_size(point) == sizeof(ContactPoint);
};

}  // namespace

Il2CppObject* collision_argument(const ContactReport& report, bool flip, Behaviour* self,
                                 Behaviour* other, Component* other_body) {
    static const CollisionLayout layout;
    if (!layout.supported) return nullptr;
    auto* obj = il2cpp::il2cpp_object_new(layout.collision);
    if (!obj) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(obj);
    managed::store_ref(obj, base + layout.body, other_body ? managed::wrapper_of(other_body) : nullptr);
    managed::store_ref(obj, base + layout.collider, managed::wrapper_of(other));
    auto oriented = [flip](Vector3 v) { return flip ? Vector3{-v.x, -v.y, -v.z} : v; };
    // Unity exposes the pair impulse unchanged to both recipients.
    const auto relative = oriented(report.relative_velocity);
    std::memcpy(base + layout.impulse, &report.impulse, sizeof report.impulse);
    std::memcpy(base + layout.relative, &relative, sizeof relative);
    const auto count = int32_t(report.contacts.size());
    std::memcpy(base + layout.count, &count, sizeof count);
    // Keep m_LegacyContacts null for the managed contacts getter's lazy copy.
    auto* array = il2cpp::il2cpp_array_new(layout.point, count);
    if (!array) return nullptr;
    managed::store_ref(obj, base + layout.contacts, reinterpret_cast<Il2CppObject*>(array));
    auto* points = static_cast<ContactPoint*>(managed::array_data(array));
    for (int32_t i = 0; i < count; ++i) {
        const auto& p = report.contacts[i];
        points[i] = {p.point, oriented(p.normal), self->instance_id, other->instance_id, p.separation};
    }
    return obj;
}

}  // namespace radical::physics3d
