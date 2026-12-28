// BoxCollider data shared by script accessors and the optional PhysX scene.
#pragma once

#include "core/object.h"
#ifdef RADICAL_PHYSICS3D
#include "physics3d/material.h"
#endif

namespace radical {

class BoxCollider final : public Behaviour {
public:
    BoxCollider() : Behaviour(ClassID::BoxCollider, DeferRegister{}) { register_object(); }
    ~BoxCollider() override;
#ifdef RADICAL_PHYSICS3D
    void on_retire() override;
#endif
    bool is_trigger = false;
    Vector3 center{0, 0, 0};
    Vector3 size{1, 1, 1};
#ifdef RADICAL_PHYSICS3D
    int32_t material_id = 0;
    bool material_instanced = false;
    mutable uint32_t physics3d_slot_ = ~0u;
#endif
};

// Whether the collider is in the physics scene, as Unity counts it: enabled, on an active GameObject.
bool box_collider_in_scene(const BoxCollider* c);
// Collider.ClosestPoint for a box: the point of the box nearest `world` (world space), or `world` itself inside. A
// collider out of the scene (disabled, or its GameObject inactive) answers `world`, as Unity does.
Vector3 box_collider_closest_point(const BoxCollider* c, const Vector3& world);
void collider_world_bounds(const Transform* t, Vector3 local_center, Vector3 size, Vector3& center, Vector3& extents);
// Collider.bounds: the world-space axis-aligned box around the collider's corners; an empty box (centre and extents
// 0) for a collider out of the scene, as Unity returns.
void box_collider_bounds(const BoxCollider* c, Vector3& center, Vector3& extents);

RADICAL_OBJECT_CAST_CLASS_ID(BoxCollider, ClassID::BoxCollider);

}  // namespace radical
