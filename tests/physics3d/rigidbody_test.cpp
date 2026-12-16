#include <cstdlib>

#include "bindings/box_collider.h"
#include "physics3d/character_joint.h"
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

void joint_anchors() {
    auto* support = component<Rigidbody>(player::create_game_object("Pivot"));
    support->dynamics.kinematic = true;
    support->transform()->set_position({30, 0, 0});
    support->transform()->local_scale = {2, 2, 2};
    support->transform()->set_rotation({0, 0, 0.70710678f, 0.70710678f});
    auto* go = player::create_game_object("Link");
    auto* body = component<Rigidbody>(go);
    body->transform()->set_position({30, 2, 0});
    body->transform()->local_scale = {3, 3, 3};
    auto* j = component<CharacterJoint>(go);
    j->auto_anchor = false;
    j->settings.anchor = {0, 1, 0};
    j->settings.connected_anchor = {1, 0, 0};
    j->settings.low.limit = j->settings.high.limit = 0;
    j->settings.swing1.limit = j->settings.swing2.limit = 0;
    j->connect(support);
    for (int i = 0; i < 40; ++i) fixed_update(dt);
    expect_near(body->transform()->position().y, -1, 0.01, "manual anchors use both scales and support rotation");
    support->move_position = {32, 0, 0};
    for (int i = 0; i < 20; ++i) fixed_update(dt);
    expect_near(body->transform()->position().x, 32, 0.01, "connected body motion moves the anchor");
    go->set_active_self(false);
    support->game_object->set_active_self(false);
}

void joint_lifetime() {
    using Obj = Il2CppObject*;
    auto connect = test_icall<void (*)(Obj, Obj)>("UnityEngine.Joint::set_connectedBody(UnityEngine.Rigidbody)");
    auto connected = test_icall<Obj (*)(Obj)>("UnityEngine.Joint::get_connectedBody()");
    auto anchor = test_icall<void (*)(Obj, Vector3*)>("UnityEngine.Joint::get_connectedAnchor_Injected(UnityEngine.Vector3&)");
    auto low = test_icall<void (*)(Obj, const JointLimit*)>(
        "UnityEngine.CharacterJoint::set_lowTwistLimit_Injected(UnityEngine.SoftJointLimit&)");
    auto high = test_icall<void (*)(Obj, const JointLimit*)>(
        "UnityEngine.CharacterJoint::set_highTwistLimit_Injected(UnityEngine.SoftJointLimit&)");
    if (g_failures) return;
    il2cpp::il2cpp_object_get_class = [](Obj) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Obj, void** p, void* v) { *p = v; };

    auto* support = component<Rigidbody>(player::create_game_object("Support"));
    support->dynamics.kinematic = true;
    support->transform()->set_position({60, 20, 0});
    support->transform()->local_scale = {2, 2, 2};
    auto* go = player::create_game_object("Joint owner");
    auto* body = component<Rigidbody>(go);
    body->transform()->set_position({64, 20, 0});
    body->transform()->set_rotation({0, 0, 0.70710678f, 0.70710678f});
    auto* j = component<CharacterJoint>(go);
    auto self = reinterpret_cast<Obj>(&j);
    intptr_t wrapper = 0;
    auto target = reinterpret_cast<Obj>(&wrapper);
    managed::bind_wrapper(support, target);
    connect(self, target);
    Vector3 out{};
    anchor(self, &out);
    expect(connected(self) == target && out.x == 2 && out.y == 0, "connected wrapper and scaled auto anchor");
    JointLimit lo{-10}, hi{60};
    low(self, &lo);
    high(self, &hi);
    for (int i = 0; i < 30; ++i) {
        if (i == 10) body->dynamics.mass = 2;
        if (i == 20) support->dynamics.mass = 2;
        body->velocity.angular = {0, 3, 0};  // local X is world Y
        fixed_update(dt);
    }
    auto forward = body->transform()->transform_direction({0, 0, 1});
    expect_near(forward.x, std::sin(10.f * 0.017453293f), 0.05, "actor replacements preserve the rest rotation");
    expect_near(body->transform()->position().y, 20, 0.01, "joint still holds against gravity after both rebuilds");
    retire_object(support);
    expect(!connected(self), "retired connected body has no wrapper");
    for (int i = 0; i < 12; ++i) fixed_update(dt);
    expect(body->transform()->position().y < 19.8f, "missing actor does not become a world connection");
    connect(self, nullptr);
    float y = body->transform()->position().y;
    for (int i = 0; i < 12; ++i) fixed_update(dt);
    expect_near(body->transform()->position().y, y, 0.01, "explicit null anchors to the world");
    retire_object(j);
    for (int i = 0; i < 12; ++i) fixed_update(dt);
    expect(body->transform()->position().y < y - 0.2f, "component removal releases constraint");
    go->set_active_self(false);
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

    static int character_class, joint_class;
    auto* character = reinterpret_cast<Il2CppClass*>(&character_class);
    auto* base_joint = reinterpret_cast<Il2CppClass*>(&joint_class);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* c) {
        return c == reinterpret_cast<Il2CppClass*>(&character_class) ? "CharacterJoint" : "Rigidbody";
    };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* c, Il2CppClass* base, bool) {
        return base == managed::classes.component || (c == reinterpret_cast<Il2CppClass*>(&character_class) &&
               base == reinterpret_cast<Il2CppClass*>(&joint_class));
    };
    auto* child = player::create_game_object("Child");
    child->transform()->set_parent(go->transform(), false);
    player::add_component(child, type);
    auto* j = fast_object_cast<CharacterJoint>(player::add_component(child, character));
    expect(j && player::get_component(child, base_joint) == j, "GetComponent<Joint> finds a CharacterJoint");
    if (!j) return;
    j->connect(rb);
    j->settings.swing1.limit = 45;
    auto* copy = fast_object_cast<Rigidbody>(player::instantiate(rb));
    auto* nested = copy ? fast_object_cast<CharacterJoint>(
        player::get_component_in_children(copy->game_object, base_joint, true)) : nullptr;
    expect(nested && nested != j && nested->connected_body() == copy && nested->settings.swing1.limit == 45,
           "Instantiate remaps the connected body inside the cloned hierarchy");
}

}  // namespace

int main() {
    simulate();
    capsule_contacts();
    hierarchy();
    joint_anchors();
    joint_lifetime();
    creation();
    physics3d::shutdown();
    return summary("physics3d_rigidbody");
}
