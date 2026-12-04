// What world.cpp shares with query.cpp: the Box2D world and the registries. Not for other areas.
#pragma once

#include <vector>

#include "physics2d/physics2d.h"

class b2World;
class b2Shape;

namespace radical::physics2d::detail {

b2World* world();  // null before the first physics object
Collider2D* collider_of(const b2Fixture* f);
const std::vector<Collider2D*>& colliders();
const std::vector<Rigidbody2D*>& bodies();
// The collider has shapes in the world and its body is simulated.
bool in_world(const Collider2D* c);
int32_t layer_of(const Collider2D* c);
float depth_of(const Collider2D* c);  // its Transform's world z

}  // namespace radical::physics2d::detail
