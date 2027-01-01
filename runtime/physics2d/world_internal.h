// What world.cpp shares with query.cpp: the Box2D world and the registries. Not for other areas.
#pragma once

#include <vector>

#include "box2d/b2_fixture.h"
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
// Before a query reads fixture_layer: every fixture's layer as its collider's GameObject has it now.
void sync_fixture_layers();
// A fixture's collider's layer (kept in its filter's groupIndex), read without touching the collider.
inline int32_t fixture_layer(const b2Fixture* f) { return f->GetFilterData().groupIndex & 31; }
// Live colliders currently in a trigger pair with `c` at the last step (appends to `out`).
void touching_trigger_colliders(const Collider2D* c, SmallBuf<Collider2D*, 32>& out);
// Bitmasks of layers that currently contain at least one live in-world multi-fixture solid or sensor collider.
void multi_fixture_layers(uint32_t& solid, uint32_t& sensor);
// TEST-ONLY: increments the counter for start-in multi-fixture exclusion AABB walks in query.cpp.
void note_start_in_aabb_walk_for_test();

}  // namespace radical::physics2d::detail
