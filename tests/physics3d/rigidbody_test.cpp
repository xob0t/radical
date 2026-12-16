#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::physics3d;
using namespace radical::test;

namespace {

constexpr float dt = 0.02f;

template<class T>
T* component(GameObject* go) {
    auto* c = new T();
    go->add_component(c);
    return c;
}

void simulate() {
    using SetVec = void (*)(Il2CppObject*, const Vector3*);
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    using SetBool = void (*)(Il2CppObject*, bool);
    using SetInt = void (*)(Il2CppObject*, int32_t);
    using SetFloat = void (*)(Il2CppObject*, float);
    auto velocity = test_icall<SetVec>("UnityEngine.Rigidbody::set_velocity_Injected(UnityEngine.Vector3&)");
    auto angular = test_icall<SetVec>("UnityEngine.Rigidbody::set_angularVelocity_Injected(UnityEngine.Vector3&)");
    auto read = test_icall<GetVec>("UnityEngine.Rigidbody::get_velocity_Injected(UnityEngine.Vector3&)");
    auto position = test_icall<GetVec>("UnityEngine.Rigidbody::get_position_Injected(UnityEngine.Vector3&)");
    auto gravity = test_icall<SetBool>("UnityEngine.Rigidbody::set_useGravity(System.Boolean)");
    auto frozen = test_icall<SetBool>("UnityEngine.Rigidbody::set_freezeRotation(System.Boolean)");
    auto kinematic = test_icall<SetBool>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    auto is_kinematic = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Rigidbody::get_isKinematic()");
    auto collide = test_icall<SetBool>("UnityEngine.Rigidbody::set_detectCollisions(System.Boolean)");
    auto mass = test_icall<SetFloat>("UnityEngine.Rigidbody::set_mass(System.Single)");
    auto drag = test_icall<SetFloat>("UnityEngine.Rigidbody::set_drag(System.Single)");
    auto angular_drag = test_icall<SetFloat>("UnityEngine.Rigidbody::set_angularDrag(System.Single)");
    auto iterations = test_icall<SetInt>("UnityEngine.Rigidbody::set_solverIterations(System.Int32)");
    auto interpolation = test_icall<SetInt>("UnityEngine.Rigidbody::set_interpolation(UnityEngine.RigidbodyInterpolation)");
    auto mode = test_icall<SetInt>("UnityEngine.Rigidbody::set_collisionDetectionMode(UnityEngine.CollisionDetectionMode)");
    auto move = test_icall<SetVec>("UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)");
    if (g_failures) return;

    auto* parent = player::create_game_object("Parent")->transform();
    parent->local_scale = {2, 2, 2};
    parent->set_position({4, 2, 3});
    parent->set_rotation({0, 0.70710678f, 0, 0.70710678f});
    auto* go = player::create_game_object("Body");
    auto* t = go->transform();
    t->set_parent(parent, true);
    t->set_position({0, 5, 0});
    auto* rb = component<Rigidbody>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);
    mass(self, 3);
    drag(self, 0.5f);
    angular_drag(self, 0);
    iterations(self, 8);
    interpolation(self, 1);
    mode(self, 2);
    gravity(self, false);
    expect(rb->dynamics.mass == 3 && rb->dynamics.iterations == 8 && rb->interpolation == 1 &&
           rb->dynamics.collision_mode == 2 && !is_kinematic(self), "managed scalar properties");
    Vector3 v{2, 0, 0}, spin{0, 0, 1}, out{};
    velocity(self, &v);
    angular(self, &spin);
    fixed_update(dt);
    position(self, &out);
    expect_near(out.x, 1.98f * dt, 0.0001, "world pose under scaled rotated parent without a collider");
    expect_near(out.y, 5, 0.0001, "gravity disabled");
    expect_near(t->rotation().z, 0.01, 0.0001, "angular velocity writes back to Transform");
    read(self, &out);
    expect_near(out.x, 1.98, 0.0001, "velocity reflected after damping");
    t->set_position({3, 4, 0});
    set_gravity({0, -10, 0});
    gravity(self, true);
    frozen(self, true);
    fixed_update(dt);
    expect_near(t->position().x, 3 + 1.98 * 0.99 * dt, 0.0001, "teleport and property edits retain motion");
    expect_near(t->rotation().z, 0.01, 0.0001, "rotation lock");
    expect(rb->velocity.linear.y < -0.19f, "changed gravity reaches the existing scene");
    kinematic(self, true);
    v = {0, 4, 0};
    move(self, &v);
    sync_transforms();
    expect(is_kinematic(self) && t->position().x > 3, "kinematic target waits for fixed step");
    fixed_update(dt);
    expect_near(t->position().x, 0, 0.0001, "kinematic target in world space");
    fixed_update(dt);
    expect_near(t->position().y, 4, 0.0001, "kinematic body ignores gravity");

    // The lower child box should stop the parent before its own box touches the platform.
    auto* platform = player::create_game_object("Platform");
    auto* floor = component<BoxCollider>(platform);
    floor->size = {10, 1, 10};
    floor->center.y = -0.5f;
    auto* support = component<Rigidbody>(platform);
    support->dynamics.kinematic = true;
    auto* child = player::create_game_object("Child");
    child->transform()->set_parent(t, false);
    child->transform()->set_local_position({0, -1, 0});
    auto* lower = component<BoxCollider>(child);
    component<BoxCollider>(go);
    expect(attached_rigidbody(child->transform()) == rb, "child belongs to nearest body");
    t->set_rotation({0, 0, 0, 1});
    kinematic(self, false);
    for (int i = 0; i < 100; ++i) fixed_update(dt);
    expect_near(t->position().y, 1.5, 0.025, "compound body settles on kinematic box");
    lower->enabled = false;
    for (int i = 0; i < 70; ++i) fixed_update(dt);
    expect_near(t->position().y, 0.5, 0.025, "disabled child leaves only root shape");
    collide(self, false);
    for (int i = 0; i < 50; ++i) fixed_update(dt);
    expect(t->position().y < -3, "detectCollisions false still integrates gravity");
    go->set_active_self(false);
    auto y = t->position().y;
    fixed_update(dt);
    expect_near(t->position().y, y, 0.0001, "inactive body no longer simulated");
    retire_object(rb);
    fixed_update(dt);
    expect(!attached_rigidbody(child->transform()), "retired body detached");
}

void capsule_contacts() {
    auto* floor = component<CapsuleCollider>(player::create_game_object("Horizontal"));
    floor->shape = {{20, -0.5f, 0}, 0.5f, 12, 0};
    auto* root = player::create_game_object("Compound");
    root->transform()->set_position({23, 5, 0});
    component<Rigidbody>(root)->dynamics.constraints = 112;  // freeze rotation
    component<BoxCollider>(root);
    auto* child = player::create_game_object("Vertical");
    child->transform()->set_parent(root->transform(), false);
    child->transform()->set_local_position({0, -0.75f, 0});
    auto* cap = component<CapsuleCollider>(child);
    cap->shape.center.y = -0.25f;
    for (int i = 0; i < 100; ++i) fixed_update(dt);
    expect_near(root->transform()->position().y, 2, 0.025, "Y capsule child rests on static X capsule");
    cap->enabled = false;
    for (int i = 0; i < 80; ++i) fixed_update(dt);
    expect_near(root->transform()->position().y, 0.5, 0.025, "disabling capsule leaves root box in contact");
    retire_object(floor);
    root->set_active_self(false);
}

void sphere_contacts() {
    auto* floor = component<BoxCollider>(player::create_game_object("Platform"));
    floor->center = {40, -0.5f, 0};
    floor->size = {10, 1, 10};
    auto* root = player::create_game_object("Compound");
    root->transform()->set_position({40, 5, 0});
    auto* body = component<Rigidbody>(root);
    body->dynamics.constraints = 112;
    component<BoxCollider>(root);
    auto* child = player::create_game_object("Sphere");
    child->transform()->set_parent(root->transform(), false);
    child->transform()->local_scale = {1, -2, 3};
    auto* ball = component<SphereCollider>(child);
    ball->shape.center.y = 0.5f;
    expect(attached_rigidbody(child->transform()) == body, "sphere belongs to ancestor body");
    for (int i = 0; i < 100; ++i) fixed_update(dt);
    expect_near(root->transform()->position().y, 2.5, 0.025, "scaled child sphere supports compound body");
    ball->is_trigger = true;
    for (int i = 0; i < 80; ++i) fixed_update(dt);
    expect_near(root->transform()->position().y, 0.5, 0.025, "sphere trigger leaves only root box solid");
    retire_object(floor);
    root->set_active_self(false);
}

void hierarchy() {
    auto* child = player::create_game_object("Inner");
    auto* inner = component<Rigidbody>(child);
    auto* box = component<BoxCollider>(child);
    auto* parent = player::create_game_object("Outer");
    auto* outer = component<Rigidbody>(parent);
    parent->transform()->set_position({10, 0, 0});
    child->transform()->set_parent(parent->transform(), false);
    inner->dynamics.use_gravity = outer->dynamics.use_gravity = false;
    inner->velocity.linear = {0, 0, 3};
    outer->velocity.linear = {2, 0, 0};
    fixed_update(dt);
    expect(attached_rigidbody(child->transform()) == inner, "nested Rigidbody owns its box");
    expect_near(parent->transform()->position().x, 10 + 2 * dt, 0.0001, "parent advances");
    expect_near(child->transform()->position().x, 10, 0.0001, "child keeps independent world pose");
    expect_near(child->transform()->position().z, 3 * dt, 0.0001, "nested child advances");
    retire_object(inner);
    fixed_update(dt);
    expect(attached_rigidbody(child->transform()) == outer, "removed body transfers box to ancestor");
    child->transform()->set_parent(nullptr, true);
    fixed_update(dt);
    expect(!attached_rigidbody(box->game_object->transform()), "detached box becomes static");
}

void creation() {
    static int component_class, rigidbody_class;
    managed::classes.component = reinterpret_cast<Il2CppClass*>(&component_class);
    auto* type = reinterpret_cast<Il2CppClass*>(&rigidbody_class);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "Rigidbody"; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) { return "UnityEngine"; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass*, Il2CppClass* base, bool) {
        return base == managed::classes.component;
    };
    auto* go = player::create_game_object("Runtime");
    auto* rb = fast_object_cast<Rigidbody>(player::add_component(go, type));
    expect(rb && rb->game_object == go && rb->dynamics.mass == 1 && rb->dynamics.use_gravity,
           "AddComponent creates a typed body");
    if (!rb) return;
    rb->dynamics.mass = 7;
    rb->velocity.linear.x = 10;
    auto* clone = fast_object_cast<Rigidbody>(player::instantiate(rb));
    expect(clone && clone != rb && clone->dynamics.mass == 7 && clone->velocity.linear.x == 0,
           "Instantiate copies authored properties without simulation state");
}

}  // namespace

int main() {
    simulate();
    capsule_contacts();
    sphere_contacts();
    hierarchy();
    creation();
    physics3d::shutdown();
    return summary("physics3d_rigidbody");
}
