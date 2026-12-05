// BoxCollider (3D) as data (bindings/box_collider.cpp): a 2D game's 3D box shapes, read by scripts, not simulated.
#pragma once

#include "core/object.h"

namespace radical {

class BoxCollider final : public Behaviour {
public:
    BoxCollider() : Behaviour(ClassID::BoxCollider, DeferRegister{}) { register_object(); }
    ~BoxCollider() override { begin_destroy(); }
    bool is_trigger = false;
    Vector3 center{0, 0, 0};
    Vector3 size{1, 1, 1};
};

// Collider.ClosestPoint for a box: the point of the box nearest `world` (world space), or `world` itself inside.
Vector3 box_collider_closest_point(const BoxCollider* c, const Vector3& world);

}  // namespace radical
