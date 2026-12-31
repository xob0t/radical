#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include "bindings/box_collider.h"
#include "core/unity_math.h"
#include "physics2d/physics2d.h"
#include "physics3d/character_joint.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "render/objects.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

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

enum class Removal { Destroy, DestroyParent, DestroyPairs, Deactivate, Parent, Collider, Mixed };

void removal_order(Removal how, int count, int gaps, bool reverse = false) {
    physics3d::shutdown();
    settings().contact_offset = .01f;
    auto box = [](Vector3 position, bool moving) {
        auto* go = player::create_game_object("Box");
        go->transform()->set_position(position);
        if (moving) component<Rigidbody>(go);
        component<BoxCollider>(go);
        return go;
    };
    auto* floor = box({0, -.5f, 0}, false);
    floor->transform()->local_scale = {60, 1, 60};
    auto* root = player::create_game_object("Root");
    std::vector<GameObject*> temporary;
    for (int i = 0; i < count; ++i) {
        if (i == 2) {
            for (int j = 0; j < gaps; ++j) player::destroy_immediate(player::create_game_object("Empty"));
        }
        // Statics enter the scene first, then moving bodies.
        const bool moving = how == Removal::Mixed ? i >= count / 2 : count != 6;
        temporary.push_back(box({100.f + 2 * i, 1, 0}, moving));
    }
    if (reverse) std::reverse(temporary.begin(), temporary.end());
    const bool destroy_parent = how == Removal::DestroyParent || how == Removal::DestroyPairs;
    if (how == Removal::Parent || destroy_parent) {
        for (int i = 0; i < count; ++i) {
            auto* parent = how == Removal::DestroyPairs && i % 2 ? temporary[i - 1] : root;
            player::set_parent(temporary[i]->transform(), parent->transform(), true);
        }
    }
    sync_transforms();
    fixed_update(dt);
    if (destroy_parent) {
        player::destroy_immediate(root);
    } else if (how == Removal::Parent) {
        player::set_active(root, false);
    } else {
        for (auto* go : temporary) {
            if (how == Removal::Destroy) player::destroy_immediate(go);
            else if (how == Removal::Collider)
                player::set_behaviour_enabled(static_cast<BoxCollider*>(go->components.back()), false);
            else player::set_active(go, false);
        }
    }
    fixed_update(dt);

    // Unity 2020.3.49f1 and Unity 6 reuse the released shape slots on the next step.
    // A different release order changes the later stack even though it is far away.
    GameObject* stack[8];
    for (int i = 0; i < 8; ++i) stack[i] = box({.01f * i, .55f + 1.01f * i, 0}, true);
    for (int i = 0; i < 40; ++i) fixed_update(dt);
    auto top = stack[7]->transform()->position();
    Vector3 expected = count == 6 ? Vector3{.10419f, 7.470605f, .01838f} : Vector3{.109238f, 7.471886f, -.076014f};
    if (reverse) expected = {.164520f, 7.47209f, .118183f};
    // ReleaseStackProbe.cs, Unity 2020.3.49f1. Each child leaves before its parent.
    if (how == Removal::DestroyPairs) expected = {.1833f, 7.4717f, -.0690f};
    expect_near(top.x, expected.x, 1e-4, "stack after ordered removal, x");
    expect_near(top.y, expected.y, 1e-4, "stack after ordered removal, y");
    expect_near(top.z, expected.z, 1e-4, "stack after ordered removal, z");
    for (auto* go : stack) player::destroy_immediate(go);
    player::destroy_immediate(floor);
    if (destroy_parent) return;
    if (how != Removal::Destroy && how != Removal::Parent)
        for (auto* go : temporary) player::destroy_immediate(go);
    player::destroy_immediate(root);
}

void reactivated_before_sync() {
    physics3d::shutdown();
    auto* go = player::create_game_object("Box");
    component<BoxCollider>(go);
    component<Rigidbody>(go);
    sync_transforms();
    auto hit = [] { return query_scene()->raycast({0, 0, -2}, {0, 0, 1}, 4); };
    const auto before = hit();
    player::set_active(go, false);
    player::set_active(go, true);
    sync_transforms();
    const auto after = hit();
    expect(before && after && before->body == after->body, "a pending disable alone cannot retire a live actor");
    player::destroy_immediate(go);
}

// JointLifetimeProbe.cs, Unity 2020.3.49f1. Re-enabling the group in the same step
// releases its old constraint slots even though the actors can stay in place.
void reactivated_joints() {
    physics3d::shutdown();
    auto body = [](GameObject* group, Vector3 position) {
        auto* go = player::create_game_object("Link");
        player::set_parent(go->transform(), group->transform(), false);
        go->transform()->set_position(position);
        component<SphereCollider>(go)->shape.radius = .125f;
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.use_gravity = false;
        return rb;
    };
    auto* root = player::create_game_object("Root");
    auto* group = player::create_game_object("Temporary");
    player::set_parent(group->transform(), root->transform(), false);
    for (int i = 0; i < 5; ++i) {
        auto* marker = body(i == 4 ? root : group, {10.f + i, 0, 0});
        component<CharacterJoint>(marker->game_object);
        sync_transforms();
    }
    fixed_update(dt);
    player::set_active(group, false);
    player::set_active(group, true);
    fixed_update(dt);

    constexpr int parent[] = {-1, 0, 1, 1, 2};
    constexpr Vector3 rest[] = {{}, {0, 1, 0}, {1, 1, 0}, {-1, 1, 0}, {1, 2, 0}};
    Rigidbody* links[5];
    for (int i = 0; i < 5; ++i) {
        links[i] = body(root, rest[i]);
        if (!i) continue;
        auto* j = component<CharacterJoint>(links[i]->game_object);
        j->settings.low.limit = j->settings.high.limit = 0;
        j->settings.swing1.limit = j->settings.swing2.limit = 0;
        j->connect(links[parent[i]]);
    }
    fixed_update(dt);
    links[4]->transform()->set_position({1, 2.125f, 0});
    sync_transforms();
    fixed_update(dt);
    expect_near(links[0]->transform()->position().x, .0001, .0001, "first solve after joint reactivation, root");
    expect_near(links[3]->transform()->position().y, .998, .0001, "first solve after joint reactivation, branch");
    player::destroy_immediate(root);
}

// JointLifetimeProbe.cs (multi-destroy), Unity 2020.3.49f1. Destroying a shared
// connected body before its joints in the same step still retires the joints in
// their lifecycle order rather than the scene map's hash order.
void shared_body_destroy_order() {
    physics3d::shutdown();
    auto body = [](GameObject* parent, Vector3 position) {
        auto* go = player::create_game_object("Link");
        if (parent) player::set_parent(go->transform(), parent->transform(), false);
        go->transform()->set_position(position);
        component<SphereCollider>(go)->shape.radius = .125f;
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.use_gravity = false;
        return rb;
    };
    auto* root = player::create_game_object("Root");
    auto* shared = body(nullptr, {10, 0, 0});
    sync_transforms();
    GameObject* conn[4];
    for (int i = 0; i < 4; ++i) {
        auto* rb = body(nullptr, {11.f + i, 0, 0});
        component<CharacterJoint>(rb->game_object)->connect(shared);
        conn[i] = rb->game_object;
        sync_transforms();
    }
    fixed_update(dt);
    auto* survivor = body(root, {20, 0, 0});
    component<CharacterJoint>(survivor->game_object);
    fixed_update(dt);

    player::destroy_immediate(shared->game_object);
    for (auto* go : conn) player::destroy_immediate(go);
    fixed_update(dt);
    fixed_update(dt);

    constexpr int parent[] = {-1, 0, 1, 1, 2};
    constexpr Vector3 rest[] = {{}, {0, 1, 0}, {1, 1, 0}, {-1, 1, 0}, {1, 2, 0}};
    Rigidbody* links[5];
    for (int i = 0; i < 5; ++i) {
        links[i] = body(root, rest[i]);
        if (!i) continue;
        auto* j = component<CharacterJoint>(links[i]->game_object);
        j->settings.low.limit = j->settings.high.limit = 0;
        j->settings.swing1.limit = j->settings.swing2.limit = 0;
        j->connect(links[parent[i]]);
    }
    fixed_update(dt);
    links[4]->transform()->set_position({1, 2.125f, 0});
    sync_transforms();
    fixed_update(dt);
    expect_near(links[0]->transform()->position().x, .0001, .0001, "shared-body multi-destroy, root x");
    expect_near(links[0]->transform()->position().y, .0027, .0001, "shared-body multi-destroy, root y");
    expect_near(links[3]->transform()->position().y, .9980, .0001, "shared-body multi-destroy, branch y");
    player::destroy_immediate(root);
}

void forces() {
    using Add = void (*)(Il2CppObject*, const Vector3*, ForceMode);
    using At = void (*)(Il2CppObject*, const Vector3*, const Vector3*, ForceMode);
    using Action = void (*)(Il2CppObject*);
    auto force = test_icall<Add>("UnityEngine.Rigidbody::AddForce_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)");
    auto torque = test_icall<Add>("UnityEngine.Rigidbody::AddTorque_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)");
    auto local_force = test_icall<Add>("UnityEngine.Rigidbody::AddRelativeForce_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)");
    auto local_torque = test_icall<Add>("UnityEngine.Rigidbody::AddRelativeTorque_Injected(UnityEngine.Vector3&,UnityEngine.ForceMode)");
    auto at = test_icall<At>("UnityEngine.Rigidbody::AddForceAtPosition_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.ForceMode)");
    auto wake = test_icall<Action>("UnityEngine.Rigidbody::WakeUp()");
    auto sleep = test_icall<Action>("UnityEngine.Rigidbody::Sleep()");
    auto asleep = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Rigidbody::IsSleeping()");
    auto kinematic = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    if (g_failures) return;

    auto* go = player::create_game_object("Offset box");
    auto* box = component<BoxCollider>(go);
    box->size = {1, 2, 3};
    box->center = {1, 0, 0};
    auto* rb = component<Rigidbody>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);
    rb->dynamics.mass = 3;
    rb->dynamics.use_gravity = false;
    rb->dynamics.angular_drag = 0;
    rb->dynamics.max_angular_velocity = 100;
    auto* t = go->transform();
    auto reset = [&] {
        t->set_position({10, 0, 0});
        t->set_rotation({0, 0, 0, 1});
        sleep(self);
    };
    const Vector3 y{0, 3, 0}, z{0, 0, 6}, point{13, 0, 0}, zero{};
    // Unity 2020 ForceProbe.cs. Izz = 1.25, lever arm = 2 from the offset centre of mass.
    struct Result { int mode; float linear, direct_spin, point_spin; };
    constexpr Result results[] = {{0, .02f, .096f, .096f}, {1, 1, 4.8f, 4.8f},
                                  {2, 3, 6, 14.4f}, {5, .06f, .12f, .288f}};
    for (auto result : results) {
        auto mode = ForceMode(result.mode);
        reset();
        at(self, &y, &point, mode);
        expect(!asleep(self), "point force wakes immediately, even before first sync");
        sync_transforms();
        expect(rb->velocity.linear.y == 0 && rb->velocity.angular.z == 0, "sync does not integrate forces");
        fixed_update(dt);
        expect_near(rb->velocity.linear.y, result.linear, 1e-5, "point force linear speed");
        expect_near(rb->velocity.angular.z, result.point_spin, 1e-5, "point force spin");
        reset();
        force(self, &y, mode);
        torque(self, &z, mode);
        fixed_update(dt);
        expect_near(rb->velocity.linear.y, result.linear, 1e-5, "direct linear speed");
        expect_near(rb->velocity.angular.z, result.direct_spin, 1e-5, "direct spin");
    }

    reset();
    force(self, &y, ForceMode::Impulse);
    torque(self, &z, ForceMode::Impulse);
    rb->dynamics.mass = 6;
    sync_transforms();
    force(self, &y, ForceMode::Impulse);
    force(self, &y, ForceMode::Acceleration);
    torque(self, &z, ForceMode::VelocityChange);
    sync_transforms();
    fixed_update(.01f);
    expect_near(rb->velocity.linear.y, 1.53, 1e-5, "mixed modes retain call-time mass through actor rebuild");
    expect_near(rb->velocity.angular.z, 10.8, 1e-5, "accumulated spin retains original inertia");
    fixed_update(dt);
    expect_near(rb->velocity.linear.y, 1.53, 1e-5, "no second impulse");
    expect_near(rb->velocity.angular.z, 10.8, 1e-5, "no second torque");

    reset();
    t->set_rotation({0, .70710678f, 0, .70710678f});
    local_force(self, &z, ForceMode::Impulse);
    local_torque(self, &z, ForceMode::Impulse);
    t->set_rotation({0, 0, 0, 1});
    fixed_update(dt);
    expect_near(rb->velocity.linear.x, 1, 1e-5, "local force uses rotation at call time");
    expect_near(rb->velocity.angular.x, 2.4, 1e-5, "rotated principal inertia acts in world space");
    expect_near(rb->velocity.angular.z, 0, 1e-5, "local torque rotated once");

    force(self, &y, ForceMode::Impulse);
    sleep(self);
    force(self, &zero, ForceMode::Impulse);
    torque(self, &zero, ForceMode::Acceleration);
    expect(asleep(self) && rb->velocity.linear.x == 0 && rb->velocity.angular.x == 0, "sleep and zero inputs");
    fixed_update(dt);
    expect(asleep(self) && rb->velocity.linear.y == 0, "sleep discards pending impulse");
    rb->dynamics.mass = 3;
    sync_transforms();
    expect(asleep(self), "mass edit preserves sleep");
    wake(self);
    expect(!asleep(self), "wake before sync");
    fixed_update(dt);
    expect(!asleep(self), "wake reaches actor");
    for (int i = 0; i < 60; ++i) fixed_update(dt);
    expect(asleep(self), "PhysX automatic sleep reflected to script");
    torque(self, &z, ForceMode::VelocityChange);
    expect(!asleep(self), "torque wakes sleeping actor");
    kinematic(self, true);
    wake(self);
    at(self, &y, &point, ForceMode::Impulse);
    fixed_update(dt);
    expect(asleep(self), "stationary kinematic ignores wake and forces");
    kinematic(self, false);
    go->set_active_self(false);
    force(self, &y, ForceMode::Impulse);
    go->set_active_self(true);
    fixed_update(dt);
    expect(rb->velocity.linear.y == 0 && rb->velocity.angular.z == 0, "no stale forces after reactivation");
    reset();
    const Vector3 center{11, 0, 0};
    at(self, &y, &center, ForceMode::Impulse);
    fixed_update(dt);
    expect_near(rb->velocity.angular.z, 0, 1e-5, "force through offset centre has no moment");
    expect_near(rb->velocity.linear.y, 1, 1e-5, "reactivated body takes new forces");
    reset();
    box->enabled = false;
    sync_transforms();
    torque(self, &z, ForceMode::Impulse);
    fixed_update(dt);
    expect_near(rb->velocity.angular.z, 6, 1e-5, "body without shapes has unit inertia");
    go->set_active_self(false);
}

void nested_forces() {
    auto* parent = player::create_game_object("Rotated parent")->transform();
    auto* child = player::create_game_object("Rotated child");
    child->transform()->set_parent(parent, false);
    parent->set_local_rotation({.10259783f, .20519567f, .3077935f, .9233805f});
    child->transform()->set_local_rotation({.35634834f, .4454354f, .5345225f, .62360954f});
    component<BoxCollider>(child);
    auto* rb = component<Rigidbody>(child);
    rb->dynamics.use_gravity = false;
    sync_transforms();
    reset_sync_stats_for_test();
    const Vector3 point{1, 0, 0};
    rb->add_force(ForceMode::Impulse, {0, 1, 0}, {}, &point);
    rb->add_force(ForceMode::VelocityChange, {}, {0, 0, 1});
    expect_near(rb->forces.velocity_change.linear.y, 1, 1e-5, "nested body receives point impulse");
    expect_near(rb->forces.velocity_change.angular.z, 7, 1e-4, "nested body accumulates both moments");
    expect(sync_stats_for_test().full_syncs == 0, "nested forces do not resync the world");
    parent->set_position(point);
    rb->forces = {};
    rb->add_force(ForceMode::Impulse, {0, 1, 0}, {}, &point);
    expect_near(rb->forces.velocity_change.linear.y, 1, 1e-5, "nested impulse after parent edit");
    expect_near(rb->forces.velocity_change.angular.z, 0, 1e-4, "parent edit moves the centre of mass");
    parent->game_object->set_active_self(false);
}

void rotation_locks() {
    using Set = void (*)(Il2CppObject*, const Vector3*);
    using Constraints = void (*)(Il2CppObject*, int32_t);
    auto angular = test_icall<Set>("UnityEngine.Rigidbody::set_angularVelocity_Injected(UnityEngine.Vector3&)");
    auto constrain = test_icall<Constraints>("UnityEngine.Rigidbody::set_constraints(UnityEngine.RigidbodyConstraints)");
    auto frozen = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_freezeRotation(System.Boolean)");
    if (g_failures) return;
    auto* go = player::create_game_object("Rotated body");
    auto* child = player::create_game_object("Box");
    child->transform()->set_parent(go->transform(), false);
    component<BoxCollider>(child)->size = {1, 2, 3};
    child->transform()->set_local_rotation({0, 0, 0.25881905f, 0.96592583f});
    sync_transforms(); // Add the body to an already synchronized static collider.
    auto* rb = component<Rigidbody>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);
    rb->dynamics.mass = 3;
    rb->dynamics.use_gravity = false;
    rb->dynamics.angular_drag = 0;
    auto& spin = rb->velocity.angular;
    const Vector3 v{1, 2, 3};
    go->transform()->set_rotation({0, 0, 0.5f, 0.8660254f}); // 60 + 30 degrees about Z
    angular(self, &v);
    constrain(self, 16);
    expect_near(spin.x, 1, 1e-5, "changing X lock retains world X on a rotated body");
    expect_near(spin.y, 0, 1e-5, "changing X lock removes existing principal X spin");
    angular(self, &v);
    expect(spin.x == 0 && spin.y == 2 && spin.z == 3, "direct spin assignment masks world X immediately");
    constrain(self, 16);
    expect(spin.y == 2, "repeating a lock does not project spin again");
    fixed_update(dt);
    expect_near(spin.y, 2, 1e-5, "explicit spin persists across the step");

    frozen(self, true);
    expect(spin.x == 0 && spin.y == 0 && spin.z == 0, "freezeRotation clears existing spin immediately");
    frozen(self, false);
    go->transform()->set_rotation({0, 0, 0, 1});
    sync_transforms();
    angular(self, &v);
    constrain(self, 16);
    expect_near(spin.x, -0.61602, 1e-5, "compound spin follows rotated principal axes");
    expect_near(spin.y, 1.06699, 1e-5, "compound spin preserves unlocked component");
    rb->set_sleeping(true);
    rb->add_force(ForceMode::Impulse, {}, v);
    frozen(self, true);
    rb->add_force(ForceMode::Impulse, {}, v);
    fixed_update(dt);
    expect_near(spin.x, -0.24641, 1e-5, "queued impulse uses partial lock at call time");
    expect_near(spin.z, 2.4, 1e-5, "full lock blocks the second impulse");
    rb->set_sleeping(true);
    rb->add_force(ForceMode::VelocityChange, {}, v);
    rb->add_force(ForceMode::Acceleration, {}, v);
    fixed_update(dt);
    expect_near(spin.y, 2.04, 1e-5, "direct mass-independent torque bypasses frozen inertia");
    rb->set_sleeping(true);
    frozen(self, false);
    go->transform()->set_rotation({0, 0, 0, 1});
    rb->add_force(ForceMode::Impulse, {}, v);
    fixed_update(dt);
    expect_near(spin.z, 2.4, 1e-5, "unlock restores original moment without explicit sync");
    go->set_active_self(false);
}

void constant_forces() {
    auto* go = player::create_game_object("Driven box");
    component<BoxCollider>(go)->size = {1, 2, 3};
    auto* rb = component<Rigidbody>(go);
    rb->dynamics.mass = 2;
    rb->dynamics.use_gravity = false;
    rb->dynamics.angular_drag = 0;
    auto* c = component<ConstantForce>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&c);
    auto enabled = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Behaviour::set_enabled(System.Boolean)");
    using Set = void (*)(Il2CppObject*, const Vector3*);
    using Get = void (*)(Il2CppObject*, Vector3*);
    auto set = [&](std::string name, Vector3 v) {
        const auto suffix = name + "_Injected(UnityEngine.Vector3&)";
        auto write = test_icall<Set>(("UnityEngine.ConstantForce::set_" + suffix).c_str());
        auto read = test_icall<Get>(("UnityEngine.ConstantForce::get_" + suffix).c_str());
        if (!write || !read) return;
        write(self, &v);
        Vector3 result{};
        read(self, &result);
        expect(result.x == v.x && result.y == v.y && result.z == v.z, "ConstantForce vector round trip");
    };
    if (!enabled) return;
    auto submit = [] { if (prepare_constant_forces()) apply_constant_forces(); };
    auto step = [&] { submit(); fixed_update(dt); };

    // ConstantForceProbe.cs in Unity 2020.3.49f1. Default-order scripts run between submit and simulation.
    sync_transforms();
    rb->set_sleeping(true);
    submit();
    set("force", {0, 4, 0});
    expect(rb->sleeping, "setter and zero vectors leave the body asleep");
    fixed_update(dt);
    submit();
    expect(!rb->sleeping && rb->velocity.linear.y == 0, "next pass wakes before integration");
    go->transform()->set_rotation({0, .70710678f, 0, .70710678f});
    set("relativeForce", {0, 0, 6});
    set("torque", {0, 2, 0});
    set("relativeTorque", {0, 0, 3});
    sync_transforms();
    sync_transforms();
    fixed_update(dt);
    expect_near(rb->velocity.linear.y, .04, 1e-5, "sync does not repeat constant force");
    expect(rb->velocity.linear.x == 0 && rb->velocity.angular.y == 0, "late edits wait for next pass");
    submit();
    enabled(self, false);
    fixed_update(dt);
    expect_near(rb->velocity.linear.x, .06, 1e-5, "relative force follows new rotation");
    expect_near(rb->velocity.linear.y, .08, 1e-5, "world force repeats and survives disable after submission");
    expect_near(rb->velocity.angular.x, .072, 1e-5, "relative torque uses rotated box inertia");
    expect_near(rb->velocity.angular.y, .024, 1e-5, "world torque uses principal inertia");
    rb->set_sleeping(true);
    step();
    expect(rb->sleeping, "disabled component stops applying");
    enabled(self, true);
    submit();
    rb->set_sleeping(true);
    fixed_update(dt);
    expect(rb->sleeping && rb->velocity.linear.y == 0, "Sleep clears this step's submission");
    submit();
    expect(!rb->sleeping, "constant force wakes again next step");
    fixed_update(dt);

    rb->set_sleeping(true);
    prepare_constant_forces();
    enabled(self, false);
    enabled(self, true);
    apply_constant_forces();
    expect(rb->sleeping, "re-enable during early script waits until next pass");
    prepare_constant_forces();
    go->set_active_self(false);
    go->set_active_self(true);
    apply_constant_forces();
    expect(rb->sleeping, "reactivation skips the current pass");
    go->set_active_self(false);
    step();
    go->set_active_self(true);
    c->persistent_asset = true;
    step();
    expect(rb->velocity.linear.y == 0, "inactive and prefab forces stay out of simulation");
    c->persistent_asset = false;
    rb->dynamics.kinematic = true;
    step();
    rb->dynamics.kinematic = false;
    rb->add_force(ForceMode::Impulse, {0, 2, 0});
    step();
    expect_near(rb->velocity.linear.y, 1.04, 1e-5, "resumes once with script impulse and no kinematic backlog");
    go->transform()->set_rotation({0, 0, 0, 1});
    rb->set_sleeping(true);
    c->values = {{1, 0, 0}, {-1, 0, 0}, {}, {}};
    step();
    expect(!rb->sleeping && rb->velocity.linear.x == 0, "opposing nonzero forces wake even when they cancel");
    c->values = {{0, 4, 0}, {}, {}, {}};
    prepare_constant_forces();
    retire_object(c);
    apply_constant_forces();
    fixed_update(dt);
    expect(rb->velocity.linear.y == 0, "removal before submission cancels the pass");
    auto* child = player::create_game_object("No body");
    child->transform()->set_parent(go->transform(), false);
    component<ConstantForce>(child)->values.force = {0, 10, 0};
    step();
    expect(rb->velocity.linear.y == 0, "no force on ancestor body");
    go->set_active_self(false);
}

void interpolation() {
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    using GetQuat = void (*)(Il2CppObject*, Quaternion*);
    using SetVec = void (*)(Il2CppObject*, const Vector3*);
    auto position = test_icall<GetVec>("UnityEngine.Rigidbody::get_position_Injected(UnityEngine.Vector3&)");
    auto rotation = test_icall<GetQuat>("UnityEngine.Rigidbody::get_rotation_Injected(UnityEngine.Quaternion&)");
    auto teleport = test_icall<SetVec>("UnityEngine.Rigidbody::set_position_Injected(UnityEngine.Vector3&)");
    auto kinematic = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    if (g_failures) return;

    auto* child = player::create_game_object("Independent child");
    auto* inner = component<Rigidbody>(child);
    inner->dynamics.use_gravity = false;
    auto* go = player::create_game_object("Interpolated");
    auto* t = go->transform();
    t->set_position({100, 0, 0});
    child->transform()->set_parent(t, false);
    auto* rb = component<Rigidbody>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);
    component<BoxCollider>(go);
    rb->interpolation = 1;
    kinematic(self, true);
    rb->move_position = {104, 0, 0};
    rb->move_rotation = {0, 1, 0, 0};
    fixed_update(dt);
    interpolate(0.25f);
    expect_near(t->position().x, 101, 1e-4, "quarter-step presentation");
    expect_near(std::abs(t->rotation().y), 0.3826834, 1e-4, "shortest arc at quarter step");
    expect_near(child->transform()->position().x, 100, 1e-4, "noninterpolated child remains independent");
    Vector3 p{};
    Quaternion q{};
    position(self, &p);
    rotation(self, &q);
    expect_near(p.x, 104, 1e-4, "managed position reads actual actor");
    expect_near(std::abs(q.y), 1, 1e-4, "managed rotation reads actual actor");
    settings().auto_sync_transforms = true;
    expect(query_scene()->raycast({104, 2, 0}, {0, -1, 0}, 4).has_value() &&
           !query_scene()->raycast({101, 2, 0}, {0, -1, 0}, 4), "auto-sync queries ignore interpolation");
    settings().auto_sync_transforms = false;
    go->layer = 8;
    sync_transforms();
    expect(!query_scene()->raycast({104, 2, 0}, {0, -1, 0}, 4, {1, 0}) &&
           query_scene()->raycast({104, 2, 0}, {0, -1, 0}, 4, {1u << 8, 0}),
           "layer change updates query filters at the fixed pose");
    expect(query_scene()->raycast({104, 2, 0}, {0, -1, 0}, 4).has_value(), "sync preserves fixed collider");
    expect(!query_scene()->raycast({101, 2, 0}, {0, -1, 0}, 4), "no collider at displayed position");
    reset_interpolation();
    expect_near(t->position().x, 104, 1e-4, "EarlyUpdate restores fixed pose");
    interpolate(0.75f);
    expect_near(t->position().x, 103, 1e-4, "layer change keeps interpolation across render-only frames");
    const Vector3 displayed = t->position();
    teleport(self, &displayed);
    position(self, &p);
    expect_near(p.x, 103, 1e-4, "explicit teleport to displayed pose");
    const Vector3 to{110, 0, 0};
    teleport(self, &to);
    reset_interpolation();
    expect_near(t->position().x, 110, 1e-4, "script teleport survives reset");
    expect_near(std::abs(t->rotation().y), 1, 1e-4, "position edit does not bake displayed rotation");
    fixed_update(dt);
    expect_near(t->position().x, 110, 1e-4, "script teleport reaches actor");
    // The public setter also wakes a stationary kinematic actor on release.
    kinematic(self, false);
    rb->velocity.linear = {5, 0, 0};
    fixed_update(dt);
    fixed_update(dt);
    interpolate(0.5f);
    expect_near(t->position().x, 110.15, 1e-4, "only last catch-up interval participates");
    rb->dynamics.mass = 2;
    sync_transforms();
    reset_interpolation();
    expect_near(t->position().x, 110.2, 1e-4, "actor rebuild uses completed pose");
    fixed_update(dt);
    interpolate(0.25f);
    t->set_position({115, 0, 0});
    sync_transforms();
    reset_interpolation();
    interpolate(0.75f);
    expect_near(t->position().x, 115, 1e-4, "sync of explicit Transform edit discards old interval");
    t->set_position({120, 0, 0});
    position(self, &p);
    expect_near(p.x, 115, 1e-4, "body read waits for sync while automatic sync is disabled");
    settings().auto_sync_transforms = true;
    position(self, &p);
    settings().auto_sync_transforms = false;
    expect_near(p.x, 120, 1e-4, "body read publishes a pending Transform edit");
    expect(query_scene()->raycast({120, 2, 0}, {0, -1, 0}, 4).has_value(),
           "automatic body read also updates the query actor");
    teleport(self, &to);
    position(self, &p);
    expect_near(p.x, 110, 1e-4, "non-interpolated direct teleport remains immediately readable");
    go->set_active_self(false);
    sync_transforms();
    reset_interpolation();
}

void interpolation_flat_and_nested() {
    physics3d::shutdown();

    // 1. Flat (all depth == 0) multiple interpolated bodies + non-interpolated root.
    // Exercises the non-nested fast path (no sort) and scratch-buffer reuse across calls.
    auto* flat_a = player::create_game_object("FlatA");
    auto* flat_b = player::create_game_object("FlatB");
    auto* flat_plain = player::create_game_object("FlatPlain");
    flat_a->transform()->set_position({0, 0, 0});
    flat_b->transform()->set_position({10, 0, 0});
    flat_plain->transform()->set_position({20, 0, 0});
    auto* rba = component<Rigidbody>(flat_a);
    auto* rbb = component<Rigidbody>(flat_b);
    auto* rbp = component<Rigidbody>(flat_plain);
    for (auto* rb : {rba, rbb, rbp}) {
        rb->dynamics.use_gravity = false;
        rb->dynamics.kinematic = true;
    }
    rba->interpolation = 1;
    rbb->interpolation = 1;
    rbp->interpolation = 0;

    // Small turn (<36 deg, nlerp) on FlatA, large turn (90 deg, slerp) on FlatB.
    const Quaternion rot_small = unity_math::from_euler_rad({0, 20.f * unity_math::kDeg2Rad, 0});
    const Quaternion rot_large = unity_math::from_euler_rad({0, 90.f * unity_math::kDeg2Rad, 0});
    rba->move_position = {4, 0, 0};
    rba->move_rotation = rot_small;
    rbb->move_position = {10, 8, 0};
    rbb->move_rotation = rot_large;
    rbp->move_position = {24, 0, 0};
    fixed_update(dt);

    interpolate(0.25f);
    expect_near(flat_a->transform()->position().x, 1.0f, 1e-4, "flat A quarter-step x");
    expect_near(flat_b->transform()->position().y, 2.0f, 1e-4, "flat B quarter-step y");
    expect_near(flat_plain->transform()->position().x, 24.0f, 1e-4, "flat non-interpolated stays at fixed");
    // 25% of 90 degrees about Y = 22.5 degrees -> sin(11.25 deg) ~= 0.1950903
    expect_near(std::abs(flat_b->transform()->rotation().y), 0.1950903f, 1e-4, "flat B slerp quarter-step");

    reset_interpolation();
    expect_near(flat_a->transform()->position().x, 4.0f, 1e-4, "flat A restored x");
    expect_near(flat_b->transform()->position().y, 8.0f, 1e-4, "flat B restored y");
    expect_near(std::abs(unity_math::qdot(flat_b->transform()->rotation(), rot_large)), 1.0f, 1e-4,
                "flat B restored rotation");

    // Repeat at a second fraction to exercise scratch buffer reuse; deactivate FlatA mid-display
    // and verify reset_interpolation() still restores its fixed Transform pose.
    interpolate(0.75f);
    expect_near(flat_a->transform()->position().x, 3.0f, 1e-4, "flat A 3/4-step x");
    expect_near(flat_b->transform()->position().y, 6.0f, 1e-4, "flat B 3/4-step y");
    flat_a->set_active_self(false);
    reset_interpolation();
    expect_near(flat_a->transform()->position().x, 4.0f, 1e-4, "deactivated interpolated body restored on reset");
    expect_near(flat_b->transform()->position().y, 8.0f, 1e-4, "active body restored alongside deactivated body");

    // 2. Nested 3-level hierarchy created in reverse order (child -> mid -> root) so bodies.view()
    // visits depth 2, 1, 0 unless sorted by hierarchy depth.
    auto* child = player::create_game_object("NestedChild");
    auto* child_rb = component<Rigidbody>(child);
    auto* mid = player::create_game_object("NestedMid");
    auto* mid_rb = component<Rigidbody>(mid);
    auto* root = player::create_game_object("NestedRoot");
    auto* root_rb = component<Rigidbody>(root);
    root->transform()->set_position({100, 0, 0});
    mid->transform()->set_parent(root->transform(), false);
    mid->transform()->set_local_position({0, 5, 0});
    child->transform()->set_parent(mid->transform(), false);
    child->transform()->set_local_position({0, 0, 2});

    for (auto* rb : {root_rb, mid_rb, child_rb}) {
        rb->dynamics.use_gravity = false;
        rb->dynamics.kinematic = true;
    }
    root_rb->interpolation = 1;
    mid_rb->interpolation = 0;    // non-interpolated child stays at its fixed world pose
    child_rb->interpolation = 1;  // interpolated grandchild interpolates its own world pose

    root_rb->move_position = {104, 0, 0};
    mid_rb->move_position = {100, 9, 0};
    child_rb->move_position = {100, 5, 10};
    fixed_update(dt);

    interpolate(0.5f);
    expect_near(root->transform()->position().x, 102.0f, 1e-4, "nested root midpoint x");
    expect_near(mid->transform()->position().x, 100.0f, 1e-4, "nested non-interpolated mid keeps world x");
    expect_near(mid->transform()->position().y, 9.0f, 1e-4, "nested non-interpolated mid keeps fixed world y");
    expect_near(child->transform()->position().x, 100.0f, 1e-4, "nested child keeps independent world x");
    expect_near(child->transform()->position().y, 5.0f, 1e-4, "nested child keeps independent world y");
    expect_near(child->transform()->position().z, 6.0f, 1e-4, "nested child midpoint world z");

    // Destroying a body while displayed must be ignored safely on reset.
    retire_object(rbb);
    reset_interpolation();
    expect_near(root->transform()->position().x, 104.0f, 1e-4, "nested root restored x");
    expect_near(mid->transform()->position().x, 100.0f, 1e-4, "nested mid restored x");
    expect_near(mid->transform()->position().y, 9.0f, 1e-4, "nested mid restored y");
    expect_near(child->transform()->position().x, 100.0f, 1e-4, "nested child restored x");
    expect_near(child->transform()->position().z, 10.0f, 1e-4, "nested child restored z");

    player::destroy_immediate(root);
    player::destroy_immediate(flat_a);
    player::destroy_immediate(flat_b);
    player::destroy_immediate(flat_plain);
    physics3d::shutdown();
}

void interpolation_matching_parent_motion() {
    physics3d::shutdown();
    auto* leaf = component<Rigidbody>(player::create_game_object("Stationary leaf"));
    auto* child = component<Rigidbody>(player::create_game_object("Moving child"));
    auto* root = component<Rigidbody>(player::create_game_object("Moving root"));
    for (auto* rb : {root, child, leaf}) {
        rb->dynamics.kinematic = true;
        rb->interpolation = 1;
    }
    auto* t = child->transform();
    t->set_parent(root->transform(), false);
    t->set_local_position({2, 0, 0});
    leaf->transform()->set_parent(t, false);
    leaf->transform()->set_local_position({6, 0, 0});
    fixed_update(dt);
    const auto version = t->transform_version;
    t->set_has_changed(false);
    auto move = [&] {
        root->move_position = {4, 0, 0};
        child->move_position = {6, 0, 0};
        leaf->move_position = {8, 0, 0};
        fixed_update(dt);
    };
    move();
    expect(t->transform_version == version && t->has_changed(), "child inherits motion without local write");
    expect(leaf->transform()->position().x == 8, "unchanged target compensates for moving ancestors");
    interpolate(.5f);
    expect(t->position().x == 4 && t->transform_version == version, "matching interpolated pose needs no write");
    expect(leaf->transform()->position().x == 8, "matching child still protects its stationary descendant");
    reset_interpolation();
    expect(t->position().x == 6 && t->transform_version == version, "matching restore needs no write");
    const auto leaf_version = leaf->transform()->transform_version;
    t->set_has_changed(false);
    move();
    interpolate(.25f);
    reset_interpolation();
    expect(!t->has_changed() && leaf->transform()->transform_version == leaf_version,
           "identical targets clear history without invalidating descendants");
    expect(!child->move_position && !leaf->move_position, "identical targets are consumed");
    root->move_position = {8, 0, 0};
    child->move_position = {10, 0, 0};
    fixed_update(dt);
    interpolate(.5f);
    t->set_position({12, 0, 0});
    reset_interpolation();
    expect(t->position().x == 12, "script edit on a matching child survives the parent restore");
    sync_transforms();
    expect(child->query_pose().position.x == 12, "edited child reaches the actor");
    player::destroy_immediate(root->game_object);
    physics3d::shutdown();
}

// Three moving rigs present 42 independent poses by default. Each also has two non-interpolated
// actors. The remaining rigs share the same root but must not be touched.
template<int bones = 14>
void interpolation_rigs(int count, bool benchmark, int moving = 3) {
    physics3d::shutdown();
    auto* root = player::create_game_object("Rig group");
    constexpr int stride = bones + 2;
    std::vector<Rigidbody*> actors;
    for (int r = 0; r < count; ++r) {
        Rigidbody* rig[stride];
        for (int i = stride - 1; i >= 0; --i) {
            auto* rb = rig[i] = component<Rigidbody>(player::create_game_object("Bone"));
            rb->dynamics.kinematic = true;
            rb->interpolation = i < bones;
        }
        for (int i = 0; i < stride; ++i) {
            // Branching tree, built leaf-first, with plain Transforms between actors.
            auto* link = player::create_game_object("Link")->transform();
            const int parent = i == bones + 1 ? bones : (i - 1) / 2;
            link->set_parent(i ? rig[parent]->transform() : root->transform(), false);
            rig[i]->transform()->set_parent(link, false);
            rig[i]->transform()->set_position({float(stride * r), float(i), 0});
            actors.push_back(rig[i]);
        }
    }
    auto move = [&](bool forward) {
        for (int r = 0; r < moving; ++r) {
            for (int i = 0; i < stride; ++i) {
                auto* rb = actors[r * stride + i];
                rb->move_position = {float(stride * r + (forward ? 4 : 0)), float(i), 0};
                rb->move_rotation = forward && i % 2 == 0 ? Quaternion{0, 0, 1, 0} : Quaternion{0, 0, 0, 1};
            }
        }
    };
    move(true);
    fixed_update(dt);
    auto check = [&](float fraction) {
        for (int r = 0; r < count; ++r) {
            for (int i = 0; i < stride; ++i) {
                auto* t = actors[r * stride + i]->transform();
                const float f = r >= moving ? 0 : (i < bones ? fraction : 1);
                expect_near(t->position().x, stride * r + 4 * f, 1e-4, "rig world x");
                expect_near(t->position().y, i, 1e-4, "rig world y");
                expect_near(std::abs(t->rotation().z), i % 2 ? 0 : std::sin(f * 1.57079633f),
                            1e-4, "rig independent world rotation");
            }
        }
    };
    check(1);
    for (float fraction : {.25f, .5f, .75f}) {
        interpolate(fraction);
        check(fraction);
        reset_interpolation();
        check(1);
    }
    if (benchmark) {
        using Clock = std::chrono::steady_clock;
        Clock::duration step{}, display{}, restore{};
        constexpr int n = 2000;
        for (int i = -100; i < n; ++i) {
            move(i % 2 != 0);
            auto start = Clock::now();
            fixed_update(dt);
            auto fixed = Clock::now();
            interpolate(.5f);
            auto shown = Clock::now();
            reset_interpolation();
            auto end = Clock::now();
            if (i < 0) continue;
            step += fixed - start;
            display += shown - fixed;
            restore += end - shown;
        }
        auto us = [](Clock::duration d) { return std::chrono::duration<double, std::micro>(d).count() / n; };
        std::printf("%zu active, %d interpolated: fixed %.3f us, interpolate %.3f us, reset %.3f us\n",
                    actors.size(), moving * bones, us(step), us(display), us(restore));
        check(1);
        // Repeat the same render-only frame with unrelated changes after the
        // step. Time only presentation, excluding the changes and restoration.
        if (moving < count) {
            auto* spare = player::create_game_object("Spare");
            for (bool registry : {false, true}) {
                Clock::duration elapsed{};
                for (int i = -100; i < n; ++i) {
                    Rigidbody* added = nullptr;
                    if (registry) added = component<Rigidbody>(spare);
                    else player::set_active(actors.back()->game_object, i % 2 != 0);
                    auto start = Clock::now();
                    interpolate(.5f);
                    auto end = Clock::now();
                    if (i >= 0) elapsed += end - start;
                    if (i == n - 1) check(.5f);
                    reset_interpolation();
                    if (added) player::destroy_immediate(added);
                }
                std::printf("%zu actors, %d interpolated, %s churn: interpolate %.3f us\n",
                            actors.size(), moving * bones, registry ? "registry" : "activity", us(elapsed));
                check(1);
            }
            player::destroy_immediate(spare);
        }
        Clock::duration repeated{};
        for (int i = -100; i < n; ++i) {
            move(true);
            auto start = Clock::now();
            fixed_update(dt);
            auto end = Clock::now();
            if (i >= 0) repeated += end - start;
        }
        std::printf("%zu active, %d identical targets: fixed %.3f us\n",
                    actors.size(), moving * stride, us(repeated));
        check(1);
    }
    player::destroy_immediate(root);
    physics3d::shutdown();
}

void interpolation_reparent_after_step() {
    physics3d::shutdown();
    auto* leaf = component<Rigidbody>(player::create_game_object("Leaf"));
    auto* middle = component<Rigidbody>(player::create_game_object("Middle"));
    auto* root = component<Rigidbody>(player::create_game_object("Root"));
    for (auto* rb : {leaf, middle, root}) rb->dynamics.kinematic = true;
    auto* link = player::create_game_object("Link")->transform();
    middle->transform()->set_parent(link, false);
    leaf->transform()->set_parent(middle->transform(), false);
    leaf->transform()->set_position({12, 0, 0});
    root->interpolation = 1;
    root->move_position = {4, 0, 0};
    fixed_update(dt);

    // Only the plain link is reparented. A pending teleport excludes the middle
    // actor from presentation, but the leaf still needs its own world target.
    link->set_parent(root->transform(), true);
    middle->prepare_teleport();
    interpolate(.5f);
    expect_near(root->transform()->position().x, 2, 1e-5, "root interpolates after hierarchy edit");
    expect_near(middle->transform()->position().x, -2, 1e-5, "dirty middle follows its link");
    expect_near(leaf->transform()->position().x, 12, 1e-5, "leaf stays independent across skipped body");
    leaf->transform()->set_position({15, 0, 0});
    reset_interpolation();
    expect_near(root->transform()->position().x, 4, 1e-5, "root restores after hierarchy edit");
    expect_near(leaf->transform()->position().x, 15, 1e-5, "leaf edit survives parent restoration");
    player::destroy_immediate(root->game_object);
    physics3d::shutdown();
}

void interpolation_membership_changes() {
    physics3d::shutdown();
    auto add = [](Transform* parent) {
        auto* rb = component<Rigidbody>(player::create_game_object("Body"));
        rb->dynamics.kinematic = true;
        if (parent) rb->transform()->set_parent(parent, false);
        return rb;
    };
    auto* root = add(nullptr);
    auto* link = player::create_game_object("Link")->transform();
    link->set_parent(root->transform(), false);
    auto* child = add(link);
    auto* leaf = add(child->transform());
    auto* retired = add(root->transform());
    auto* inactive = add(link);
    root->interpolation = child->interpolation = retired->interpolation = 1;
    root->move_position = {4, 0, 0};
    child->move_position = {8, 0, 0};
    leaf->move_position = {12, 0, 0};
    retired->move_position = {16, 0, 0};
    inactive->move_position = {20, 0, 0};
    fixed_update(dt);

    player::set_active(inactive->game_object, false);
    interpolate(.25f);
    expect_near(root->transform()->position().x, 1, 1e-5, "activity change preserves root history");
    expect_near(child->transform()->position().x, 2, 1e-5, "nested target interpolates independently");
    expect_near(leaf->transform()->position().x, 12, 1e-5, "nested target protects its own descendants");
    expect_near(inactive->transform()->position().x, 17, 1e-5, "inactive body follows the hierarchy");
    player::destroy_immediate(retired->game_object);
    flush_graveyard();
    reset_interpolation();
    expect_near(inactive->transform()->position().x, 20, 1e-5, "inactive body follows restoration");

    // A new, unsynced actor between targets must not hide the synced leaf.
    component<Rigidbody>(link->game_object);
    child->interpolation = 0;
    interpolate(.5f);
    expect_near(root->transform()->position().x, 2, 1e-5, "surviving history after retirement");
    expect_near(child->transform()->position().x, 8, 1e-5, "former target holds its world pose");
    expect_near(leaf->transform()->position().x, 12, 1e-5, "leaf holds across unsynced ancestor");
    leaf->transform()->set_position({15, 0, 0});
    reset_interpolation();
    expect_near(root->transform()->position().x, 4, 1e-5, "root restores after membership changes");
    expect_near(leaf->transform()->position().x, 15, 1e-5, "leaf edit survives restore");
    player::destroy_immediate(root->game_object);
    physics3d::shutdown();
}

void check_reparented_poses(Rigidbody* parent_rb, Rigidbody* child_rb) {
    auto* parent = parent_rb->game_object;
    auto* child = child_rb->game_object;
    child_rb->move_position = {8, 2, 3};
    child_rb->move_rotation = {1, 0, 0, 0};
    parent_rb->move_position = {4, 0, 0};
    parent_rb->move_rotation = {0, 1, 0, 0};
    fixed_update(dt);
    auto check_child = [&] {
        const auto p = child->transform()->position();
        expect_near(p.x, 8, 1e-4, "reparented child world x");
        expect_near(p.y, 2, 1e-4, "reparented child world y");
        expect_near(p.z, 3, 1e-4, "reparented child world z");
        expect_near(std::abs(child->transform()->rotation().x), 1, 1e-4, "reparented child world rotation");
    };
    check_child();
    interpolate(0.5f);
    expect_near(parent->transform()->position().x, 2, 1e-4, "reparented hierarchy interpolates the parent");
    check_child();
    reset_interpolation();
    expect_near(parent->transform()->position().x, 4, 1e-4, "parent returns to its fixed pose");
    check_child();
}

void reparent_active_bodies(bool intermediate) {
    physics3d::shutdown();
    // Warm the flat cache in child-first order, then change only the hierarchy.
    auto* child = player::create_game_object("Child");
    auto* child_rb = component<Rigidbody>(child);
    auto* moved = child->transform();
    if (intermediate) {
        moved = player::create_game_object("Intermediate")->transform();
        child->transform()->set_parent(moved, false);
    }
    auto* parent = player::create_game_object("Parent");
    auto* parent_rb = component<Rigidbody>(parent);
    child_rb->dynamics.kinematic = parent_rb->dynamics.kinematic = true;
    parent_rb->interpolation = 1;
    fixed_update(dt);
    fixed_update(dt);

    moved->set_parent(parent->transform(), true);
    check_reparented_poses(parent_rb, child_rb);
    player::destroy_immediate(parent);
    physics3d::shutdown();
}

void reparent_before_full_sync() {
    physics3d::shutdown();
    auto* parent = player::create_game_object("Parent");
    parent->transform()->set_position({-4, 0, 0});
    auto* parent_rb = component<Rigidbody>(parent);
    parent_rb->dynamics.kinematic = true;
    parent_rb->interpolation = 1;
    fixed_update(dt);
    parent_rb->move_position = {0, 0, 0};
    fixed_update(dt);

    mark_dirty();
    auto* moved = player::create_game_object("Intermediate")->transform();
    auto* child = player::create_game_object("Child");
    child->transform()->set_parent(moved, false);
    auto* child_rb = component<Rigidbody>(child);
    child_rb->dynamics.kinematic = true;

    // Presentation must leave the unrelated, unsynced branch alone.
    interpolate(0.5f);
    expect_near(parent->transform()->position().x, -2, 1e-4, "parent interpolates before full sync");
    expect(!moved->physics3d_watched, "interpolation does not rebuild the global body hierarchy");
    reset_interpolation();
    moved->set_parent(parent->transform(), true);
    check_reparented_poses(parent_rb, child_rb);
    player::destroy_immediate(parent);
    physics3d::shutdown();
}

void queued_pose_inputs() {
    physics3d::shutdown();
    using SetVec = void (*)(Il2CppObject*, const Vector3*);
    using SetQuat = void (*)(Il2CppObject*, const Quaternion*);
    auto position = test_icall<SetVec>("UnityEngine.Rigidbody::set_position_Injected(UnityEngine.Vector3&)");
    auto rotation = test_icall<SetQuat>("UnityEngine.Rigidbody::set_rotation_Injected(UnityEngine.Quaternion&)");
    auto move = test_icall<SetVec>("UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)");
    auto set_interp = test_icall<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Rigidbody::set_interpolation(UnityEngine.RigidbodyInterpolation)");
    if (!position || !rotation || !move || !set_interp) return;
    Dynamics d;
    d.kinematic = true;
    auto* go = player::create_game_object("Body");
    auto* rb = Rigidbody::create_managed(d);
    go->add_component(rb);
    component<BoxCollider>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);
    fixed_update(dt);
    fixed_update(dt);
    auto check_idle = [] {
        reset_sync_stats_for_test();
        fixed_update(dt);
        expect(!sync_stats_for_test().step_body_visits, "managed pose input queue drained");
    };
    check_idle();
    Vector3 target{2, 0, 0};
    position(self, &target);
    fixed_update(dt);
    expect(sync_stats_for_test().step_body_visits == 1, "position teleport queues an idle body");
    expect_near(rb->query_pose().position.x, 2, 1e-4, "queued position reaches the fixed pose");
    check_idle();
    Quaternion q{0, 1, 0, 0};
    rotation(self, &q);
    fixed_update(dt);
    expect(sync_stats_for_test().step_body_visits == 1, "rotation teleport queues an idle body");
    expect_near(std::abs(rb->query_pose().rotation.y), 1, 1e-4, "queued rotation reaches the fixed pose");
    for (int mode : {1, 0}) {
        check_idle();
        set_interp(self, mode);
        fixed_update(dt);
        expect(sync_stats_for_test().step_body_visits == 1, "interpolation toggle queues an idle body");
        target.x += 4;
        move(self, &target);
        fixed_update(dt);
        interpolate(0.5f);
        expect_near(go->transform()->position().x, target.x - 2 * mode, 1e-4, "queued interpolation mode");
        reset_interpolation();
        fixed_update(dt);
    }

    player::destroy_immediate(go);
    physics3d::shutdown();
}

void rejected_fixed_steps() {
    physics3d::shutdown();
    auto move = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)");
    auto turn = test_icall<void (*)(Il2CppObject*, const Quaternion*)>(
        "UnityEngine.Rigidbody::MoveRotation_Injected(UnityEngine.Quaternion&)");
    if (!move || !turn) return;
    Dynamics d;
    d.use_gravity = false;
    auto* go = player::create_game_object("Body");
    auto* rb = Rigidbody::create_managed(d);
    go->add_component(rb);
    component<BoxCollider>(go);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);
    fixed_update(dt);
    fixed_update(dt);
    Vector3 target{};
    const Quaternion q{0, 1, 0, 0};
    for (float seconds : {0.f, -1.f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        reset_sync_stats_for_test();
        target.x += 2;
        move(self, &target);
        turn(self, &q);
        fixed_update(seconds);
        expect(sync_stats_for_test().step_body_visits == 1 && rb->move_position && rb->move_rotation,
               "rejected step synchronizes inputs without consuming targets");
        // Overwrite the actor pose during transform sync so only a retried move can reach its target.
        go->transform()->set_position({-target.x, 0, 0});
        go->transform()->set_rotation({0, 0, 0, 1});
        reset_sync_stats_for_test();
        fixed_update(dt);
        expect(sync_stats_for_test().step_body_visits == 1 && !rb->move_position && !rb->move_rotation,
               "next valid step retries and consumes pending targets");
        expect_near(go->transform()->position().x, target.x, 1e-4, "retried position");
        expect_near(std::abs(unity_math::qdot(go->transform()->rotation(), q)), 1, 1e-4, "retried rotation");
    }
    player::destroy_immediate(go);
    physics3d::shutdown();
}

void nested_layer_changes() {
    physics3d::shutdown();
    const bool saved_auto_sync = settings().auto_sync_transforms;
    settings().auto_sync_transforms = true;
    auto set_layer = [](GameObject* go, int layer) {
        go->layer = layer;
        bump_layer_generation_for(go);
    };
    auto hits = [](float x, int layer, Component* c) {
        const uint32_t mask = 1u << layer;
        auto hit = query_scene(mask)->raycast({x, 0, -2}, {0, 0, 1}, 4, mask);
        return c ? hit && hit->collider == c->creation : !hit;
    };

    // An outer body with no local shape, a compound and independent nested bodies.
    Dynamics d;
    d.kinematic = true;
    d.use_gravity = false;
    auto* root = player::create_game_object("Root");
    root->add_component(Rigidbody::create_managed(d));
    auto* parent = root;
    constexpr int count = 22;
    BoxCollider* boxes[count];
    Rigidbody* sleeper = nullptr;
    for (int i = 0; i < 2 * count; ++i) {
        auto* go = player::create_game_object("Link");
        go->transform()->set_parent(parent->transform(), false);
        go->transform()->set_local_position({3, 0, 0});
        go->layer = 8;
        d.kinematic = i != count - 1;
        auto* rb = Rigidbody::create_managed(d);
        go->add_component(rb);
        if (!d.kinematic) sleeper = rb;
        auto* box = component<BoxCollider>(go);
        if (i < count) boxes[i] = box;
        if (i == count) player::set_active(go, false);
        parent = go;
    }
    auto* first = boxes[0]->game_object;
    auto* child = player::create_game_object("Attached");
    child->transform()->set_parent(first->transform(), false);
    child->transform()->set_local_position({-3, 0, 0});
    child->layer = 9;
    auto* sphere = component<SphereCollider>(child);
    fixed_update(dt);
    sleeper->set_sleeping(true);
    fixed_update(dt);

    reset_sync_stats_for_test();
    set_layer(root, 10);
    fixed_update(dt);
    expect_eq(sync_stats_for_test().step_body_visits, 0u, "a body without local colliders queues no layer work");

    reset_sync_stats_for_test();
    set_layer(first, 10);
    expect(hits(3, 10, boxes[0]) && hits(3, 8, nullptr) && hits(0, 9, sphere) && hits(6, 8, boxes[1]),
           "changing a body layer leaves compound children and nested bodies on their own layers");
    fixed_update(dt);
    expect_eq(sync_stats_for_test().step_body_visits, 1u, "a layer edit visits only the changed body");
    expect(sleeper->sleeping, "an unrelated nested body stays asleep");

    reset_sync_stats_for_test();
    set_layer(child, 11);
    expect(hits(0, 11, sphere) && hits(0, 9, nullptr) && hits(3, 10, boxes[0]) && hits(6, 8, boxes[1]),
           "changing a child layer updates the attached shape independently");
    fixed_update(dt);
    expect_eq(sync_stats_for_test().step_body_visits, 1u, "a child edit visits its nearest body");

    // Recursively enqueuing the inactive tail for every edit overflows the structural queue.
    reset_sync_stats_for_test();
    for (auto* box : boxes) set_layer(box->game_object, 12);
    fixed_update(dt);
    expect_eq(sync_stats_for_test().full_syncs, 0u, "nested layer edits stay incremental");
    expect_eq(sync_stats_for_test().step_body_visits, unsigned(count), "one visit per changed body");
    expect(hits(3 * count, 12, boxes[count - 1]) && hits(0, 11, sphere), "bulk edits preserve independent layers");
    player::destroy_immediate(root);
    settings().auto_sync_transforms = saved_auto_sync;
    physics3d::shutdown();
}

// Rebuilding an actor or changing the live set must preserve queued inputs
// without resubmitting every idle actor in an unrelated hierarchy.
void membership_churn(bool benchmark) {
    physics3d::shutdown();
    const int count = benchmark ? 512 : 64;
    Dynamics d;
    d.kinematic = true;
    d.use_gravity = false;
    auto* root = player::create_game_object("Root");
    auto add = [&](int i) {
        auto* go = player::create_game_object("Body");
        go->transform()->set_parent(root->transform(), false);
        go->transform()->set_local_position({3.f * i, 0, 0});
        auto* body = Rigidbody::create_managed(d);
        go->add_component(body);
        return body;
    };
    auto* toggled = add(0);
    auto* removed = add(1);
    for (int i = 2; i < count; ++i) add(i);
    auto* moved = add(count);
    fixed_update(dt);
    fixed_update(dt);
    auto move = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)");
    if (!move) return;
    const Vector3 target{3.f * count, 2, 0};
    move(reinterpret_cast<Il2CppObject*>(&moved), &target);
    reset_sync_stats_for_test();
    player::destroy_immediate(removed->game_object);
    auto* added = add(count + 1);
    move(reinterpret_cast<Il2CppObject*>(&added), &target);
    fixed_update(dt);
    expect_eq(sync_stats_for_test().step_body_visits, 2u, "spawn and retirement preserve only pending inputs");
    expect_near(moved->transform()->position().y, 2, 1e-5, "registry swap preserves a pending move");
    expect_near(added->transform()->position().y, 2, 1e-5, "new actor consumes its initial move");
    reset_sync_stats_for_test();
    player::set_active(toggled->game_object, false);
    fixed_update(dt);
    expect_eq(sync_stats_for_test().step_body_visits, 0u, "disable leaves idle bodies alone");
    expect_near(moved->velocity.linear.y, 0, 1e-5, "membership churn retains kinematic velocity cleanup");
    reset_sync_stats_for_test();
    player::set_active(toggled->game_object, true);
    fixed_update(dt);
    expect_eq(sync_stats_for_test().step_body_visits, 1u, "reactivate visits one actor");
    if (benchmark) {
        using Clock = std::chrono::steady_clock;
        constexpr int n = 2000;
        auto start = Clock::now();
        for (int i = 0; i < n; ++i) {
            player::set_active(toggled->game_object, (i & 1) != 0);
            fixed_update(dt);
        }
        auto elapsed = std::chrono::duration<double, std::micro>(Clock::now() - start);
        std::printf("%d idle actors, one toggle per step: %.3f us\n", count, elapsed.count() / n);
    }
    player::destroy_immediate(root);
    physics3d::shutdown();
}

void query_during_membership_change() {
    physics3d::shutdown();
    auto move = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)");
    if (!move) return;
    const bool saved = settings().auto_sync_transforms;
    settings().auto_sync_transforms = false;
    Dynamics d;
    d.kinematic = true;
    d.use_gravity = false;
    auto* a = player::create_game_object("Toggled");
    auto* rb = Rigidbody::create_managed(d);
    a->add_component(rb);
    auto* b = player::create_game_object("Queried");
    d.kinematic = false;
    auto* dynamic = Rigidbody::create_managed(d);
    b->add_component(dynamic);
    auto* box = component<BoxCollider>(b);
    fixed_update(dt);
    fixed_update(dt);
    auto move_and_query = [&](float x) {
        Vector3 target{x, 0, 0};
        move(reinterpret_cast<Il2CppObject*>(&dynamic), &target);
        auto hit = query_scene()->raycast({x, 0, -3}, {0, 0, 1}, 6);
        expect(hit && hit->collider == box->creation, "query publishes dynamic move despite partial membership");
    };
    player::set_active(a, false);
    move_and_query(5);
    player::set_active(a, true);
    Vector3 pos{0, 2, 0};
    move(reinterpret_cast<Il2CppObject*>(&rb), &pos);
    fixed_update(dt);
    expect_near(a->transform()->position().y, 2, 1e-5, "reactivation after query keeps the surviving actor bound");
    expect(!rb->move_position && rb->velocity.linear.y > 0, "surviving kinematic target consumed once");
    player::set_active(a, false);
    fixed_update(dt);
    player::set_active(a, true);
    move_and_query(10);
    fixed_update(dt);
    reset_sync_stats_for_test();
    fixed_update(dt);
    expect(!sync_stats_for_test().full_syncs, "partial query slots recover without repeated full sync");
    pos.y = 4;
    move(reinterpret_cast<Il2CppObject*>(&rb), &pos);
    fixed_update(dt);
    expect(rb->velocity.linear.y > 0, "moving before deactivation");
    player::set_active(a, false);
    fixed_update(dt);
    player::set_active(a, true);
    fixed_update(dt);
    expect_near(rb->velocity.linear.y, 0, 1e-5, "fresh kinematic actor clears velocity after reactivation");
    player::destroy_immediate(b);
    player::destroy_immediate(a);
    settings().auto_sync_transforms = saved;
    physics3d::shutdown();
}

void queued_fixed_inputs() {
    physics3d::shutdown();
    auto move = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.Rigidbody::MovePosition_Injected(UnityEngine.Vector3&)");
    auto velocity = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.Rigidbody::set_velocity_Injected(UnityEngine.Vector3&)");
    auto kinematic = test_icall<void (*)(Il2CppObject*, bool)>(
        "UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    if (!move || !velocity || !kinematic) return;
    Dynamics d;
    d.kinematic = true;
    d.use_gravity = false;
    auto* root = player::create_game_object("Parent");
    Rigidbody* bodies[32];
    for (int i = 0; i < 32; ++i) {
        auto* go = player::create_game_object("Body");
        go->transform()->set_parent(root->transform(), false);
        go->transform()->set_position({float(i * 3), 0, 0});
        go->add_component(bodies[i] = Rigidbody::create_managed(d));
        component<BoxCollider>(go);
    }
    fixed_update(dt);
    fixed_update(dt);
    reset_sync_stats_for_test();
    fixed_update(dt);
    expect(!sync_stats_for_test().step_body_visits && !sync_stats_for_test().full_syncs,
           "idle managed bodies skip the fixed input walk");
    auto* self = reinterpret_cast<Il2CppObject*>(&bodies[0]);
    auto* last = reinterpret_cast<Il2CppObject*>(&bodies[31]);
    Vector3 target{0, 2, 0}, other{93, 3, 0};
    move(last, &other);
    move(self, &other);
    move(self, &target);
    fixed_update(dt);
    expect(sync_stats_for_test().step_body_visits == 2 && bodies[0]->transform()->position().y == 2 &&
               bodies[31]->transform()->position().y == 3, "out-of-order repeated moves visit each body once");
    fixed_update(dt);
    expect(bodies[0]->velocity.linear.y == 0, "stationary kinematic velocity clears after a queued move");
    kinematic(self, false);
    fixed_update(dt);
    bodies[0]->set_sleeping(true);
    fixed_update(dt);
    expect(bodies[0]->sleeping && !bodies[0]->sleep_changed, "queued sleep reaches the actor");
    Vector3 speed{1, 0, 0};
    velocity(self, &speed);
    fixed_update(dt);
    expect_near(bodies[0]->transform()->position().x, dt, 1e-4, "velocity wakes a sleeping managed body");
    bodies[0]->add_force(ForceMode::VelocityChange, speed);
    fixed_update(dt);
    expect_near(bodies[0]->velocity.linear.x, 2, 1e-4, "queued velocity change is applied exactly once");
    target = {1, 2, 0};
    move(self, &target);
    auto hit = query_scene()->raycast({1, 2, -2}, {0, 0, 1}, 4);
    expect(hit && !bodies[0]->dynamics.kinematic, "a query publishes a queued dynamic move before stepping");
    move(last, &other);
    player::destroy_immediate(bodies[31]->game_object);
    fixed_update(dt);
    expect_near(bodies[0]->transform()->position().x, 1 + 2 * dt, 1e-4,
                "retiring a queued body preserves the surviving move");
    player::destroy_immediate(root);
    physics3d::shutdown();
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
    auto* rb = Rigidbody::create_managed();
    go->add_component(rb);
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
    player::set_behaviour_enabled(lower, false);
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
    player::set_behaviour_enabled(cap, false);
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
    mark_dirty();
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

// DetectionProbe.cs, Unity 2020.3. A disabled shape still contributes to the centre of mass
// and inertia. Toggling detection hides the actor immediately, without flushing Transform edits.
void collision_detection() {
    auto detection = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_detectCollisions(System.Boolean)");
    if (!detection) return;
    auto* go = player::create_game_object("Offset sphere");
    component<SphereCollider>(go)->shape = {{0, .1f, 0}, .12f};
    auto* rb = component<Rigidbody>(go);
    rb->dynamics.use_gravity = false;
    rb->dynamics.mass = 3;
    sync_transforms();
    auto hit = [] { return query_scene()->raycast({0, 0, -1}, {0, 0, 1}, 2); };
    const auto first = hit();
    for (bool on : {true, false, true}) {
        detection(reinterpret_cast<Il2CppObject*>(&rb), on);
        const auto now = hit();
        expect(on ? first && now && first->body == now->body : !now, "immediate detection on the same actor");
        sync_transforms();
        rb->add_force(ForceMode::Impulse, {}, {.1f, 0, 0});
        fixed_update(1.f / 60);
        expect_near(rb->velocity.angular.x, 5.782216, 1e-4, "collision detection preserves rotational inertia");
        rb->set_sleeping(true);
    }
    fixed_update(dt);
    detection(reinterpret_cast<Il2CppObject*>(&rb), false);
    fixed_update(dt);
    expect(rb->sleeping, "toggling detection on an isolated body preserves sleep");
    rb->dynamics.mass = 6;
    sync_transforms();
    expect(!hit(), "a rebuilt actor still has detection off");
    rb->add_force(ForceMode::Impulse, {}, {.2f, 0, 0});
    fixed_update(1.f / 60);
    expect_near(rb->velocity.angular.x, 5.782217, 1e-4, "rebuild uses the new mass and the hidden shape");
    rb->transform()->set_position({3, 0, 0});
    detection(reinterpret_cast<Il2CppObject*>(&rb), true);
    expect(bool(hit()), "detection does not synchronize an unrelated teleport");
    go->set_active_self(false);
    fixed_update(dt);
}

// Unity 2020.3.49f1. Recreating the hub changes the solve order of its four joints
// relative to the outer links. Compare the very first step, before the errors settle.
void joint_switch(bool prefab, bool change_filters = false, bool change_solver = false) {
    auto change = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    if (!change) return;
    constexpr int parent[] = {-1, 0, 1, 2, 2, 2, 3, 4, 5};
    constexpr float mass[] = {6, 2, 9, 1, 1, 2, 2, 3, 1};
    constexpr Vector3 rest[] = {{}, {0, .5f, 0}, {0, 1, 0}, {-.5f, 1, 0}, {.5f, 1, 0},
                                {0, 1.5f, 0}, {-1, 1, 0}, {1, 1, 0}, {0, 2, 0}};
    Rigidbody* links[9];
    for (int i = 0; i < 9; ++i) {
        auto* go = player::create_game_object("Link");
        go->transform()->set_position(rest[i]);
        component<SphereCollider>(go)->shape = {{0, .0625f, 0}, .125f};
        auto& d = (links[i] = component<Rigidbody>(go))->dynamics;
        d.kinematic = i == 2;
        d.use_gravity = false;
        d.mass = mass[i];
        d.iterations = change_solver ? 2 : 7;
    }
    // A prefab's hierarchy can visit the branches in a different order from the
    // serialized joints. Both orders must reproduce the same first correction.
    constexpr int hierarchy[] = {1, 2, 5, 8, 4, 7, 3, 6};
    for (int k = 0; k < 8; ++k) {
        const int i = prefab ? hierarchy[k] : k + 1;
        auto* joint = component<CharacterJoint>(links[i]->game_object);
        if (prefab) {
            joint->source_order = 100 + i;
            joint->group_creation = links[0]->game_object->creation;
        }
        joint->settings.low.limit = joint->settings.high.limit = 0;
        joint->settings.swing1.limit = joint->settings.swing2.limit = 0;
        joint->connect(links[parent[i]]);
    }
    fixed_update(1.f / 60);
    auto hub = [] { return query_scene()->raycast({0, 1, -1}, {0, 0, 1}, 2); };
    const auto pinned = hub();
    for (int i = 0; i < 9; ++i) {
        links[i]->transform()->set_position({rest[i].x + (7 * i % 5 - 2) / 64.f,
                                             rest[i].y + (3 * i % 7 - 3) / 128.f, (i % 3 - 1) / 64.f});
    }
    sync_transforms();
    if (change_filters) links[2]->game_object->layer = 2;
    change(reinterpret_cast<Il2CppObject*>(&links[2]), false);
    if (change_solver) {
        for (auto* link : links) {
            link->dynamics.sleep_threshold = .12f;
            link->dynamics.iterations = 7;
        }
    }
    if (change_filters) {
        auto set_mode = test_icall<void (*)(intptr_t, int32_t)>(
            "UnityEngine.Rigidbody::set_collisionDetectionMode_Injected(System.IntPtr,UnityEngine.CollisionDetectionMode)");
        auto get_mode = test_icall<int32_t (*)(intptr_t)>(
            "UnityEngine.Rigidbody::get_collisionDetectionMode_Injected(System.IntPtr)");
        if (!set_mode || !get_mode) return;
        const auto native = reinterpret_cast<intptr_t>(links[2]);
        set_mode(native, 2);
        expect(get_mode(native) == 2 && links[2]->dynamics.collision_mode == 2, "native CCD accessors");
    }
    for (int i = 0; i < 9; ++i) {
        links[i]->velocity.linear = {float(i % 2 * 2 - 1), float(i % 3 - 1), (7 * i % 5 - 2) * .5f};
        links[i]->velocity.angular = {float(i % 2 * 4 - 2), float(i % 3 - 1), (7 * i % 5 - 2) * 1.5f};
    }
    fixed_update(1.f / 60);
    const auto released = hub();
    expect(pinned && released && pinned->body == released->body, "release preserves the jointed actor");
    expect_near(links[0]->transform()->position().x, -.05027627, 1e-5, "released fork root");
    expect_near(links[2]->velocity.linear.x, -.766019, 1e-4, "released hub velocity");
    expect_near(links[5]->velocity.angular.z, -4.288027, 1e-4, "released branch spin");
    expect_near(links[8]->transform()->position().z, .00821706, 1e-5, "released fork tip");
    if (change_filters) {
        auto cast = [](uint32_t mask) { return query_scene()->raycast({0, 1, -1}, {0, 0, 1}, 2, {mask, 0}); };
        expect(!cast(1) && cast(4), "layer changes reach queries on release");
        links[2]->dynamics.collision_mode = 0;
        sync_transforms();
        const auto discrete = hub();
        expect(discrete && released && discrete->body == released->body, "changing CCD alone retains the actor");
        links[2]->game_object->layer = 0;
        sync_transforms();
        const auto original = cast(1);
        expect(original && released && original->body == released->body && !cast(4),
               "layer changes alone keep the actor and restore its original mask");
    }
    change(reinterpret_cast<Il2CppObject*>(&links[2]), true);
    sync_transforms();
    const auto repinned = hub();
    expect(released && repinned && released->body == repinned->body, "repin preserves the jointed actor");
    if (change_solver) {
        links[2]->dynamics.velocity_iterations = 3;
        sync_transforms();
        const auto retuned = hub();
        expect(retuned && repinned && retuned->body == repinned->body, "solver edit keeps the pinned actor");
    }
    for (auto* link : links) link->game_object->set_active_self(false);
    fixed_update(dt);
}

void kinematic_motion() {
    using Obj = Il2CppObject*;
    auto change = test_icall<void (*)(Obj, bool)>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    auto set = test_icall<void (*)(Obj, const Vector3*)>("UnityEngine.Rigidbody::set_velocity_Injected(UnityEngine.Vector3&)");
    auto spin = test_icall<void (*)(Obj, const Vector3*)>("UnityEngine.Rigidbody::set_angularVelocity_Injected(UnityEngine.Vector3&)");
    if (!change || !set || !spin) return;
    auto* go = player::create_game_object("Moving sphere");
    auto* rb = component<Rigidbody>(go);
    component<SphereCollider>(go);
    rb->dynamics.use_gravity = false;
    rb->dynamics.kinematic = true;
    rb->dynamics.collision_mode = 2;
    rb->dynamics.constraints = 64;
    auto self = reinterpret_cast<Obj>(&rb);
    auto hit = [] { return query_scene()->raycast({0, 0, -2}, {0, 0, 1}, 4); };
    sync_transforms();
    const auto first = hit();
    rb->move_position = {.1f, 0, 0};
    rb->move_rotation = unity_math::from_euler_rad({0, .08f, 0});
    fixed_update(dt);
    rb->move_position = {2, 0, 0};
    rb->move_rotation = {0, 0, 0, 1};
    sync_transforms();
    change(self, false);
    expect_near(rb->velocity.linear.x, 5, 1e-4, "release keeps completed kinematic translation");
    expect_near(rb->velocity.angular.y, 4, 1e-4, "release keeps completed kinematic spin");
    rb->add_force(ForceMode::Impulse, {}, rotate(rb->transform()->rotation(), {0, 0, 1}));
    fixed_update(dt);
    expect_near(rb->velocity.angular.x, 0, 1e-5, "released local Z lock blocks tilt");
    expect_near(rb->velocity.angular.z, 0, 1e-5, "release applies the principal Z lock before an impulse");
    const auto released = hit();
    expect(first && released && first->collider == released->collider && first->body != released->body,
           "an isolated sphere rebuilds the actor and keeps its collider identity on release");
    expect_near(rb->transform()->position().x, .2, 1e-5, "pending kinematic target discarded");
    expect_near(rb->velocity.angular.y, 3.996, 1e-4, "completed rotation continues with angular damping");
    change(self, true);
    expect(rb->velocity.linear.x == 0 && rb->velocity.angular.y == 0, "entering kinematic clears dynamic motion");
    rb->move_position = {.3f, 0, 0};
    rb->move_rotation = {0, 0, 0, 1};
    fixed_update(dt);
    rb->set_detect_collisions(false);
    change(self, false);
    const Vector3 zero{}, rise{0, 1, 0};
    set(self, &rise);
    spin(self, &zero);
    fixed_update(dt);
    expect(!hit(), "switch keeps detection disabled");
    expect_near(rb->transform()->position().x, .3, 1e-5, "user velocity replaces inherited translation");
    expect_near(rb->transform()->position().y, dt, 1e-5, "new velocity integrates immediately");
    expect_near(rb->velocity.angular.y, 0, 1e-5, "explicit zero clears inherited spin");
    rb->set_detect_collisions(true);
    change(self, true);
    rb->transform()->set_position({0, 0, 0});
    sync_transforms();
    const auto pinned = hit();
    expect(first && pinned && first->collider == pinned->collider, "repin applies pose edits to the same collider");
    rb->move_position = {5, 0, 0};
    sync_transforms();
    change(self, false);
    change(self, true);
    fixed_update(dt);
    expect_near(rb->transform()->position().x, 0, 1e-5, "repin cannot revive a canceled target");
    go->set_active_self(false);
    fixed_update(dt);
}

// Unity 2020.3, four links at rest along Y. Move the kinematic chain between connecting
// the joints and its first physics step. Each limit is relative to the original link pose.
void joint_chain() {
    Rigidbody* links[4];
    CharacterJoint* joints[4]{};
    for (int i = 0; i < 4; ++i) {
        auto* go = player::create_game_object("Link");
        if (i) {
            go->transform()->set_parent(links[i - 1]->transform(), false);
            go->transform()->set_local_position({0, .4f, 0});
        }
        auto* sphere = component<SphereCollider>(go);
        sphere->shape = {{0, .1f, 0}, .12f};
        auto* rb = links[i] = component<Rigidbody>(go);
        auto& d = rb->dynamics;
        d.kinematic = true;
        d.use_gravity = false;
        d.mass = float(4 - i);
        d.iterations = 7;
        d.max_angular_velocity = 50;
        if (i) {
            auto* j = joints[i] = component<CharacterJoint>(go);
            j->settings.high.limit = 40;
            j->settings.swing1.limit = 22;
            j->settings.swing2.limit = 0;
            j->connect(links[i - 1]);
        }
    }
    for (int i = 1; i < 4; ++i) {
        auto* t = links[i]->transform();
        t->set_local_position({.035f, .4f, 0});
        constexpr float rad = unity_math::kDeg2Rad;
        t->set_local_rotation(unity_math::from_euler_rad(
            {(i == 1 ? 35 : -5) * rad, (i == 2 ? -27 : 3) * rad, (i == 3 ? 23 : -10) * rad}));
    }
    joints[1]->connect(links[0]);
    expect_near(joints[1]->settings.connected_anchor.x, 0, 1e-6, "same body assignment keeps the original anchor");
    for (auto* rb : links) rb->dynamics.kinematic = false;
    fixed_update(1.f / 60);
    expect_near(joints[2]->settings.connected_anchor.x, 0, 1e-6, "initial sync keeps the original anchor");
    expect_near(links[0]->velocity.angular.y, 12.53119, .001, "first step reacts to the initial twist error");
    expect_near(links[3]->transform()->position().x, .287762, .0001, "first step corrects the last link");
    for (int i = 1; i < 8; ++i) fixed_update(1.f / 60);
    expect_near(links[0]->transform()->position().z, -.077901, .0001, "chain follows Unity after eight steps");
    expect_near(links[3]->transform()->rotation().w, .869991, .0001, "limits preserve the connected rest frame");
    // Disabling detection partway through the swing must not discard the links' mass properties.
    for (auto* rb : links) rb->set_detect_collisions(false);
    for (int i = 8; i < 24; ++i) fixed_update(1.f / 60);
    expect_near(links[0]->transform()->position().z, -.132998, .0001, "joint root follows Unity with detection off");
    expect_near(links[3]->transform()->position().x, .197553, .0001, "tip retains its swing after 24 steps");
    links[0]->game_object->set_active_self(false);
}

// Unity 2020.3.49f1, repeated with and without SyncTransforms before writing the axis.
void joint_axis() {
    using Obj = Il2CppObject*;
    using Set = void (*)(Obj, const Vector3*);
    auto axis = test_icall<Set>("UnityEngine.Joint::set_axis_Injected(UnityEngine.Vector3&)");
    auto swing = test_icall<Set>("UnityEngine.CharacterJoint::set_swingAxis_Injected(UnityEngine.Vector3&)");
    auto set_auto = test_icall<void (*)(Obj, bool)>("UnityEngine.Joint::set_autoConfigureConnectedAnchor(System.Boolean)");
    auto get_anchor = test_icall<void (*)(Obj, Vector3*)>("UnityEngine.Joint::get_connectedAnchor_Injected(UnityEngine.Vector3&)");
    auto set_anchor = test_icall<Set>("UnityEngine.Joint::set_connectedAnchor_Injected(UnityEngine.Vector3&)");
    auto kinematic = test_icall<void (*)(Obj, bool)>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    if (!axis || !swing || !set_auto || !get_anchor || !set_anchor || !kinematic) return;
    auto* pivot = component<Rigidbody>(player::create_game_object("Pivot"));
    pivot->dynamics.kinematic = true;
    const Vector3 right{1, 0, 0}, up{0, 1, 0}, forward{0, 0, 1}, manual{.125f, 0, 0};
    enum Edit { Axis, Swing, DisableAuto, World, Manual, Both, FreezeAnchor, RepeatAuto };
    struct Case { Edit edit; float reported, physical; };
    constexpr Case cases[] = {{Axis, .25f, 0}, {Swing, .25f, 0}, {DisableAuto, 0, 0}, {World, .25f, 0},
                              {Manual, .125f, .125f}, {Both, .25f, 0}, {FreezeAnchor, .25f, .25f}, {RepeatAuto, 0, 0}};
    for (const auto& c : cases) {
        auto* go = player::create_game_object("Link");
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.kinematic = true;
        rb->dynamics.use_gravity = false;
        auto* joint = component<CharacterJoint>(go);
        joint->settings.low.limit = joint->settings.high.limit = 0;
        joint->settings.swing1.limit = joint->settings.swing2.limit = 0;
        joint->connect(c.edit == World ? nullptr : pivot);
        auto self = reinterpret_cast<Obj>(&joint);
        if (c.edit == Manual || c.edit == RepeatAuto) set_auto(self, false);
        fixed_update(dt);
        go->transform()->set_position({.25f, 0, 0});
        const auto pose = unity_math::from_euler_rad({60 * unity_math::kDeg2Rad, 0, 0});
        go->transform()->set_rotation(pose);
        if (c.edit == Swing) sync_transforms();
        switch (c.edit) {
            case Axis: axis(self, &right); break;
            case Swing: swing(self, &up); break;
            case DisableAuto:
            case RepeatAuto: set_auto(self, false); break;
            case World: axis(self, &forward); break;
            case Manual: set_anchor(self, &manual); swing(self, &up); break;
            case Both: axis(self, &right); swing(self, &up); break;
            case FreezeAnchor: axis(self, &right); set_auto(self, false); break;
        }
        Vector3 reported{};
        get_anchor(self, &reported);
        expect_near(reported.x, c.reported, 1e-5, "joint reports configured anchor");
        sync_transforms();
        kinematic(reinterpret_cast<Obj>(&rb), false);
        for (int k = 0; k < 26; ++k) fixed_update(dt);
        expect_near(go->transform()->position().x, c.physical, 1e-4,
                    "axis edits preserve the solver anchor until an anchor edit");
        expect_near(std::abs(unity_math::qdot(go->transform()->rotation(), pose)), 1, 1e-5,
                    "axis or automatic mode writes take the current orientation as rest");
        go->set_active_self(false);
    }
    pivot->game_object->set_active_self(false);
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

void mass_properties() {
    physics3d::shutdown();
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    using GetQuat = void (*)(Il2CppObject*, Quaternion*);
    using GetVecNative = void (*)(intptr_t, Vector3*);
    using GetQuatNative = void (*)(intptr_t, Quaternion*);
    auto com = test_icall<GetVec>("UnityEngine.Rigidbody::get_centerOfMass_Injected(UnityEngine.Vector3&)");
    auto wcom = test_icall<GetVec>("UnityEngine.Rigidbody::get_worldCenterOfMass_Injected(UnityEngine.Vector3&)");
    auto inertia = test_icall<GetVec>("UnityEngine.Rigidbody::get_inertiaTensor_Injected(UnityEngine.Vector3&)");
    auto inertia_rot = test_icall<GetQuat>(
        "UnityEngine.Rigidbody::get_inertiaTensorRotation_Injected(UnityEngine.Quaternion&)");
    auto com_n = test_icall<GetVecNative>(
        "UnityEngine.Rigidbody::get_centerOfMass_Injected(System.IntPtr,UnityEngine.Vector3&)");
    auto wcom_n = test_icall<GetVecNative>(
        "UnityEngine.Rigidbody::get_worldCenterOfMass_Injected(System.IntPtr,UnityEngine.Vector3&)");
    auto inertia_n = test_icall<GetVecNative>(
        "UnityEngine.Rigidbody::get_inertiaTensor_Injected(System.IntPtr,UnityEngine.Vector3&)");
    auto inertia_rot_n = test_icall<GetQuatNative>(
        "UnityEngine.Rigidbody::get_inertiaTensorRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)");
    if (g_failures) return;

    // Offset, rotated child box collider (ColliderlessChainSetup geometry), read before any fixed step.
    auto* foot = player::create_game_object("Foot");
    foot->transform()->set_position({0, 6.045f, 0});
    auto* foot_rb = component<Rigidbody>(foot);
    foot_rb->dynamics.mass = 1.0f;
    auto* child = player::create_game_object("FootBox");
    player::set_parent(child->transform(), foot->transform(), false);
    child->transform()->local_position = {0, 0.0989f, -0.0298f};
    const float qlen = std::hypot(-0.2766f, 0.9610f);
    child->transform()->local_rotation = {-0.2766f / qlen, 0, 0, 0.9610f / qlen};
    auto* bc = component<BoxCollider>(child);
    bc->size = {0.1162f, 0.2904f, 0.1162f};

    auto* foot_self = reinterpret_cast<Il2CppObject*>(&foot_rb);
    Vector3 c{}, wc{}, it{};
    Quaternion ir{};
    com(foot_self, &c);
    wcom(foot_self, &wc);
    inertia(foot_self, &it);
    inertia_rot(foot_self, &ir);
    expect_near(c.x, 0, 1e-6, "offset child box com.x");
    expect_near(c.y, 0.0989, 1e-5, "offset child box com.y");
    expect_near(c.z, -0.0298, 1e-6, "offset child box com.z");
    expect_near(wc.y, 6.1439, 1e-4, "worldCenterOfMass includes body position");
    expect_near(it.x, 0.00815288, 1e-6, "box inertia.x");
    expect_near(it.y, 0.00225041, 1e-6, "box inertia.y");
    expect_near(it.z, 0.00815288, 1e-6, "box inertia.z");
    const float qdot = std::abs(ir.x * child->transform()->local_rotation.x + ir.w * child->transform()->local_rotation.w);
    expect_near(qdot, 1.0, 1e-5, "inertiaTensorRotation matches rotated child box");

    // Unity 6 native-pointer bindings return the same values.
    Vector3 cn{}, wcn{}, itn{};
    Quaternion irn{};
    com_n(intptr_t(foot_rb), &cn);
    wcom_n(intptr_t(foot_rb), &wcn);
    inertia_n(intptr_t(foot_rb), &itn);
    inertia_rot_n(intptr_t(foot_rb), &irn);
    expect(cn.y == c.y && wcn.y == wc.y && itn.x == it.x && irn.x == ir.x && irn.w == ir.w,
           "native-pointer mass property getters match managed receivers");

    // Mass edit refreshes inertia on the next getter read without waiting for a step.
    foot_rb->dynamics.mass = 2.0f;
    inertia(foot_self, &it);
    expect_near(it.y, 2.0 * 0.00225041, 1e-6, "inertiaTensor updates after mass change");

    // Colliderless body keeps PhysX default unit inertia and zero centerOfMass.
    auto* toe = player::create_game_object("Toe");
    auto* toe_rb = component<Rigidbody>(toe);
    auto* toe_self = reinterpret_cast<Il2CppObject*>(&toe_rb);
    com(toe_self, &c);
    inertia(toe_self, &it);
    inertia_rot(toe_self, &ir);
    expect(c.x == 0 && c.y == 0 && c.z == 0, "colliderless com is zero");
    expect(it.x == 1 && it.y == 1 && it.z == 1, "colliderless inertia is unit");
    expect(ir.x == 0 && ir.y == 0 && ir.z == 0 && ir.w == 1, "colliderless inertiaRot is identity");

    player::destroy_immediate(foot);
    player::destroy_immediate(toe);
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

    static int force_class, character_class, joint_class;
    auto* force_type = reinterpret_cast<Il2CppClass*>(&force_class);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* c) {
        if (c == reinterpret_cast<Il2CppClass*>(&force_class)) return "ConstantForce";
        return c == reinterpret_cast<Il2CppClass*>(&character_class) ? "CharacterJoint" : "Rigidbody";
    };
    auto* force = fast_object_cast<ConstantForce>(player::add_component(go, force_type));
    expect(force && force->enabled && force->values.force.x == 0 && player::get_component(go, force_type) == force,
           "AddComponent and GetComponent find the enabled ConstantForce");
    expect(go->components.size() == 3, "existing Rigidbody satisfies ConstantForce requirement");
    if (!force) return;
    force->enabled = false;
    force->values = {{1, 0, 0}, {0, 2, 0}, {0, 0, 3}, {4, 0, 0}};
    auto* cloned_force = fast_object_cast<ConstantForce>(player::instantiate(force));
    expect(cloned_force && cloned_force != force && !cloned_force->enabled && cloned_force->values.force.x == 1 &&
           cloned_force->values.relative_force.y == 2 && cloned_force->values.torque.z == 3 &&
           cloned_force->values.relative_torque.x == 4, "Instantiate copies enabled state and independent force vectors");

    auto* character = reinterpret_cast<Il2CppClass*>(&character_class);
    auto* base_joint = reinterpret_cast<Il2CppClass*>(&joint_class);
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
    j->source_order = 123;
    auto* copy = fast_object_cast<Rigidbody>(player::instantiate(rb));
    auto* nested = copy ? fast_object_cast<CharacterJoint>(
        player::get_component_in_children(copy->game_object, base_joint, true)) : nullptr;
    expect(nested && nested != j && nested->connected_body() == copy && nested->settings.swing1.limit == 45,
           "Instantiate remaps the connected body inside the cloned hierarchy");
    expect(nested && nested->source_order == 123 && nested->group_creation == copy->game_object->creation,
           "Instantiate groups the original joint order under the new root");

    auto* driven = player::create_game_object("Requires a body");
    driven->transform()->set_parent(go->transform(), false);
    player::add_component(driven, force_type);
    auto* required = attached_rigidbody(driven->transform());
    expect(required && required->game_object == driven, "ConstantForce adds its own body without attribute metadata");
}

void targeted_body_dirty_and_query_pose() {
    auto sleep = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Rigidbody::Sleep()");
    auto wake = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Rigidbody::WakeUp()");
    auto set_kinematic = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_isKinematic(System.Boolean)");
    auto set_gravity = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Rigidbody::set_useGravity(System.Boolean)");
    auto set_mass = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.Rigidbody::set_mass(System.Single)");
    auto set_interp = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Rigidbody::set_interpolation(UnityEngine.RigidbodyInterpolation)");
    auto get_pos = test_icall<void (*)(Il2CppObject*, Vector3*)>("UnityEngine.Rigidbody::get_position_Injected(UnityEngine.Vector3&)");
    if (g_failures) return;

    auto* go = player::create_game_object("TargetedBody");
    go->transform()->set_position({50, 10, 0});
    auto* box = new BoxCollider();
    box->size = {1, 1, 1};
    go->add_component(box);
    auto* rb = new Rigidbody();
    go->add_component(rb);
    auto* self = reinterpret_cast<Il2CppObject*>(&rb);

    auto* other = player::create_game_object("UnrelatedStatic");
    other->transform()->set_position({-50, 0, 0});
    auto* other_box = new BoxCollider();
    other->add_component(other_box);

    settings().auto_sync_transforms = true;
    sync_transforms();
    reset_sync_stats_for_test();

    // Dynamics edits, sleep/wake, and interpolation stay off the full-scene sync path.
    sleep(self);
    wake(self);
    set_interp(self, 1);
    set_gravity(self, false);
    set_mass(self, 3.0f);
    set_kinematic(self, true);
    expect(query_scene() != nullptr && sync_stats_for_test().full_syncs == 0,
           "body dynamics edits do not trigger a full query sync");
    fixed_update(1.f / 60.f);
    expect(sync_stats_for_test().full_syncs == 0,
           "body dynamics edits flush incrementally on fixed_update");
    expect_near(rb->mass_properties().inertia_tensor.x, 0.5f, 1e-4, "targeted mass update reaches PhysX");

    // Unrelated static collider edit does not force Rigidbody.position into a full sync.
    other_box->enabled = false;
    note_disabled(other_box);
    Vector3 p{};
    get_pos(self, &p);
    expect(sync_stats_for_test().full_syncs == 0 && std::abs(p.x - 50.f) < 1e-4f,
           "Rigidbody.position skips full sync when its own pose is current");

    // Pending Transform edit on this body is published to its query actor without a full sync.
    go->transform()->set_position({55, 10, 0});
    get_pos(self, &p);
    expect(sync_stats_for_test().full_syncs == 0 && std::abs(p.x - 55.f) < 1e-4f,
           "Rigidbody.position publishes own Transform edit without a full sync");

    // Targeted layer change updates raycast masks without a full-scene sync.
    go->layer = 9;
    bump_layer_generation_for(go);
    const auto hit_old = query_scene(1u << 0)->raycast({55, 10, -5}, {0, 0, 1}, 10, 1u << 0);
    const auto hit_new = query_scene(1u << 9)->raycast({55, 10, -5}, {0, 0, 1}, 10, 1u << 9);
    expect(sync_stats_for_test().full_syncs == 0 && !hit_old && hit_new && hit_new->collider == box->creation,
           "targeted GameObject layer change updates Physics3D queries without full sync");

    // Attaching and destroying a CharacterJoint stays off the full-scene sync path.
    auto* j = new CharacterJoint();
    go->add_component(j);
    fixed_update(1.f / 60.f);
    expect(sync_stats_for_test().full_syncs == 0, "CharacterJoint attach syncs incrementally");
    player::destroy_immediate(j);
    fixed_update(1.f / 60.f);
    expect(sync_stats_for_test().full_syncs == 0, "CharacterJoint destroy syncs incrementally");

    settings().auto_sync_transforms = false;
    player::destroy_immediate(go);
    player::destroy_immediate(other);
    sync_transforms();
}

void explosion_force_and_materials() {
    physics3d::shutdown();
    set_gravity({0, 0, 0});
    auto exp_native = test_icall<void (*)(intptr_t, float, const Vector3*, float, float, ForceMode)>(
        "UnityEngine.Rigidbody::AddExplosionForce_Injected(System.IntPtr,System.Single,UnityEngine.Vector3&,System.Single,System.Single,UnityEngine.ForceMode)");
    auto exp_direct = test_icall<void (*)(Il2CppObject*, float, const Vector3*, float, float, ForceMode)>(
        "UnityEngine.Rigidbody::AddExplosionForce_Injected(System.Single,UnityEngine.Vector3&,System.Single,System.Single,UnityEngine.ForceMode)");
    auto set_mat_native = test_icall<void (*)(intptr_t, intptr_t)>(
        "UnityEngine.Collider::set_material_Injected(System.IntPtr,System.IntPtr)");
    auto set_shared_direct = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Collider::set_sharedMaterial(UnityEngine.PhysicMaterial)");
    auto set_bounce_native = test_icall<void (*)(intptr_t, float)>(
        "UnityEngine.PhysicsMaterial::set_bounciness_Injected(System.IntPtr,System.Single)");
    auto set_bounce_comb_native = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.PhysicsMaterial::set_bounceCombine_Injected(System.IntPtr,UnityEngine.PhysicsMaterialCombine)");
    if (g_failures) return;

    // 1. AddExplosionForce: closest point, falloff, upwardsModifier, offset torque, out-of-range, radius==0.
    auto make_rb = [](Vector3 pos, bool with_box, Vector3 box_center = {}, Vector3 box_size = {1, 1, 1}) {
        auto* go = player::create_game_object("ExpBody");
        go->transform()->set_position(pos);
        if (with_box) {
            auto* b = component<BoxCollider>(go);
            b->center = box_center;
            b->size = box_size;
        }
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.mass = 2.f;
        rb->dynamics.use_gravity = false;
        rb->dynamics.drag = 0.f;
        rb->dynamics.angular_drag = 0.f;
        return rb;
    };
    auto* rb_nocol = make_rb({2, 0, 0}, false);
    auto* rb_box = make_rb({2, 0, 10}, true);
    auto* rb_off = make_rb({3, 0, 20}, true, {0, 1, 0}, {2, 2, 2});
    auto* rb_up = make_rb({2, 0, 30}, true);
    auto* rb_out = make_rb({6, 0, 40}, true);
    auto* rb_zero = make_rb({10, 0, 50}, true);
    sync_transforms();

    const Vector3 o0{0, 0, 0}, o1{0, 0, 10}, o2{0, 0, 20}, o3{0, 0, 30}, o4{0, 0, 40}, o5{0, 0, 50};
    exp_native(intptr_t(rb_nocol), 10.f, &o0, 5.f, 0.f, ForceMode::Impulse);
    auto* rb_box_ptr = reinterpret_cast<Il2CppObject*>(&rb_box);
    exp_direct(rb_box_ptr, 10.f, &o1, 5.f, 0.f, ForceMode::Impulse);
    exp_native(intptr_t(rb_off), 10.f, &o2, 10.f, 0.f, ForceMode::Impulse);
    exp_native(intptr_t(rb_up), 10.f, &o3, 5.f, 1.5f, ForceMode::Impulse);
    exp_native(intptr_t(rb_out), 10.f, &o4, 5.f, 0.f, ForceMode::Impulse);
    exp_native(intptr_t(rb_zero), 10.f, &o5, 0.f, 0.f, ForceMode::Impulse);
    fixed_update(dt);

    expect_near(rb_nocol->velocity.linear.x, 3.0f, 1e-3, "AddExplosionForce no-collider impulse");
    expect_near(rb_box->velocity.linear.x, 3.5f, 1e-3, "AddExplosionForce box closest-point falloff (direct)");
    expect_near(rb_off->velocity.linear.x, 4.0f, 1e-3, "AddExplosionForce offset-box linear");
    expect_near(rb_off->velocity.angular.z, 6.0f, 1e-3, "AddExplosionForce offset-box torque");
    expect_near(rb_up->velocity.linear.x, 2.9122f, 1e-3, "AddExplosionForce upwardsModifier vx");
    expect_near(rb_up->velocity.linear.y, 1.9415f, 1e-3, "AddExplosionForce upwardsModifier vy");
    expect_near(rb_up->velocity.angular.z, 2.9122f, 1e-3, "AddExplosionForce upwardsModifier wz");
    expect_near(rb_out->velocity.linear.x, 0.0f, 1e-5, "AddExplosionForce outside radius is no-op");
    expect_near(rb_zero->velocity.linear.x, 5.0f, 1e-3, "AddExplosionForce radius==0 has no falloff");

    for (auto* rb : {rb_nocol, rb_box, rb_off, rb_up, rb_out, rb_zero})
        player::destroy_immediate(rb->game_object);

    // 2. Collider.material / PhysicsMaterial runtime update changes PhysX bounce response.
    physics3d::shutdown();
    settings().contact_offset = kDefaultContactOffset;
    set_gravity({0, -20, 0});
    auto* floor_go = player::create_game_object("Floor");
    floor_go->transform()->set_position({0, -0.5f, 0});
    auto* floor_col = component<BoxCollider>(floor_go);
    floor_col->size = {20, 1, 20};

    auto* bouncy_mat = new PhysicsMaterial();
    set_bounce_native(intptr_t(bouncy_mat), 0.8f);
    set_bounce_comb_native(intptr_t(bouncy_mat), int32_t(Combine::Maximum));

    auto* flat_mat = new PhysicsMaterial();
    set_bounce_native(intptr_t(flat_mat), 0.0f);
    set_bounce_comb_native(intptr_t(flat_mat), int32_t(Combine::Minimum));

    auto* ball_a = player::create_game_object("BallA");
    ball_a->transform()->set_position({-2, 0.7f, 0});
    auto* col_a = component<SphereCollider>(ball_a);
    set_mat_native(intptr_t(col_a), intptr_t(bouncy_mat));
    auto* rb_a = component<Rigidbody>(ball_a);

    auto* ball_b = player::create_game_object("BallB");
    ball_b->transform()->set_position({2, 0.7f, 0});
    auto* col_b = component<SphereCollider>(ball_b);
    auto* col_b_ptr = reinterpret_cast<Il2CppObject*>(&col_b);
    auto* flat_ptr = reinterpret_cast<Il2CppObject*>(&flat_mat);
    set_shared_direct(col_b_ptr, flat_ptr);
    auto* rb_b = component<Rigidbody>(ball_b);

    sync_transforms();
    for (int i = 0; i < 9; ++i) fixed_update(dt);
    expect(rb_a->velocity.linear.y > 1.0f && std::abs(rb_b->velocity.linear.y) < 0.1f,
           "Collider.material updates PhysX shape bounciness");

    // Mutating an assigned PhysicsMaterial live-updates the PhysX shape on the next step.
    set_bounce_native(intptr_t(flat_mat), 0.8f);
    set_bounce_comb_native(intptr_t(flat_mat), int32_t(Combine::Maximum));
    ball_b->transform()->set_position({2, 0.7f, 0});
    rb_b->velocity = {};
    sync_transforms();
    for (int i = 0; i < 9; ++i) fixed_update(dt);
    expect(rb_b->velocity.linear.y > 1.0f, "mutating PhysicsMaterial.bounciness updates live PhysX shape");

    player::destroy_immediate(floor_go);
    player::destroy_immediate(ball_a);
    player::destroy_immediate(ball_b);
    retire_object(bouncy_mat);
    retire_object(flat_mat);
    physics3d::shutdown();
}

void nonuniform_affine_sync_and_kinematic_interp() {
    physics3d::shutdown();
    settings().auto_sync_transforms = true;
    auto* parent = player::create_game_object("ScaledParent");
    parent->transform()->local_scale = {2.f, 1.f, 0.5f};
    auto* child = player::create_game_object("KinematicChild");
    child->transform()->set_parent(parent->transform(), false);
    child->transform()->set_local_position({1.f, 0.f, 0.f});
    auto* rb = component<Rigidbody>(child);
    rb->dynamics.kinematic = true;
    rb->interpolation = 1;
    component<BoxCollider>(child);

    // Unrelated static collider whose enable/disable must not break Rigidbody tracking.
    auto* prop = player::create_game_object("UnrelatedProp");
    prop->transform()->set_position({50.f, 0.f, 0.f});
    auto* prop_col = component<BoxCollider>(prop);

    sync_transforms();
    fixed_update(dt);
    // Child world X = 2.0 (parent scale.x=2 * local_pos.x=1).
    auto hit1 = query_scene()->raycast({2.f, 5.f, 0.f}, {0.f, -1.f, 0.f}, 10.f);
    expect(hit1.has_value(), "non-uniform parent affine sync: initial raycast hits child at x=2");

    // Translate parent: top-down affine propagation updates child to x=5 without losing accuracy.
    parent->transform()->set_local_position({3.f, 0.f, 0.f});
    player::set_behaviour_enabled(prop_col, false);
    fixed_update(dt);
    auto hit2 = query_scene()->raycast({5.f, 5.f, 0.f}, {0.f, -1.f, 0.f}, 10.f);
    expect(hit2.has_value(), "non-uniform parent affine sync: translated child hit at x=5");

    // Interpolated kinematic without MovePosition must stay at its Transform pose during interpolate().
    interpolate(0.5f);
    expect_near(child->transform()->position().x, 5.f, 1e-4, "stationary interpolated kinematic stays at x=5");
    reset_interpolation();

    // Now MovePosition on the same interpolated kinematic body must interpolate smoothly.
    rb->move_position = Vector3{7.f, 0.f, 0.f};
    fixed_update(dt);
    interpolate(0.5f);
    expect_near(child->transform()->position().x, 6.f, 1e-3, "MovePosition interpolated kinematic mid-step x=6");
    reset_interpolation();
    expect_near(child->transform()->position().x, 7.f, 1e-3, "MovePosition interpolated kinematic restored x=7");

    // Deactivating & reactivating Rigidbody updates active_bodies() cleanly.
    player::set_active(child, false);
    fixed_update(dt);
    expect(!query_scene()->raycast({7.f, 5.f, 0.f}, {0.f, -1.f, 0.f}, 10.f).has_value(),
           "deactivated Rigidbody removed from scene");
    player::set_active(child, true);
    fixed_update(dt);
    expect(query_scene()->raycast({7.f, 5.f, 0.f}, {0.f, -1.f, 0.f}, 10.f).has_value(),
           "reactivated Rigidbody restored to scene");

    player::destroy_immediate(prop);
    player::destroy_immediate(parent);
    physics3d::shutdown();
}

// Ragdoll-like nested kinematic Rigidbody hierarchy: intermediate bones under a Rigidbody with
// no child colliders stay covered by dirty ancestors without redundant re-walks, while attaching
// a child collider flips has_child_colliders so moving the intermediate bone updates the parent actor.
// Also exercises CharacterJoints::sync_for_bodies() + has_unlinked() when unrelated bodies change.
void has_child_colliders_and_incremental_joints() {
    physics3d::shutdown();
    settings().auto_sync_transforms = true;

    auto* root_go = player::create_game_object("Pelvis");
    root_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* root_rb = component<Rigidbody>(root_go);
    root_rb->dynamics.kinematic = true;
    component<BoxCollider>(root_go);

    auto* mid_go = player::create_game_object("Spine");
    player::set_parent(mid_go->transform(), root_go->transform(), false);
    mid_go->transform()->set_local_position({0.f, 2.f, 0.f});

    auto* head_go = player::create_game_object("Head");
    player::set_parent(head_go->transform(), mid_go->transform(), false);
    head_go->transform()->set_local_position({0.f, 3.f, 0.f});
    auto* head_rb = component<Rigidbody>(head_go);
    head_rb->dynamics.kinematic = true;
    component<BoxCollider>(head_go);

    // Jointed chain alongside the ragdoll to verify unrelated body changes skip joint rebuilds cleanly.
    auto* j_anchor = player::create_game_object("JAnchor");
    j_anchor->transform()->set_position({20.f, 5.f, 0.f});
    auto* j_anchor_rb = component<Rigidbody>(j_anchor);
    j_anchor_rb->dynamics.kinematic = true;
    component<SphereCollider>(j_anchor);

    auto* j_hang = player::create_game_object("JHang");
    j_hang->transform()->set_position({20.f, 4.f, 0.f});
    auto* j_hang_rb = component<Rigidbody>(j_hang);
    j_hang_rb->dynamics.use_gravity = true;
    component<SphereCollider>(j_hang);
    auto* cj = component<CharacterJoint>(j_hang);
    cj->settings.low.limit = cj->settings.high.limit = 0;
    cj->settings.swing1.limit = cj->settings.swing2.limit = 0;
    cj->connect(j_anchor_rb);

    fixed_update(dt);
    expect(query_scene()->raycast({0.f, 5.f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value(),
           "initial head bone hit at y=5");

    // Move pelvis and intermediate spine together in the same step (pelvis has no child colliders).
    root_go->transform()->set_position({5.f, 0.f, 0.f});
    mid_go->transform()->set_local_position({0.f, 3.f, 0.f});
    fixed_update(dt);
    expect(query_scene()->raycast({5.f, 0.f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value() &&
               query_scene()->raycast({5.f, 6.f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value() &&
               !query_scene()->raycast({0.f, 5.f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value(),
           "moving pelvis + intermediate bone updates both pelvis and head bones");

    // Now attach a child BoxCollider to the intermediate Spine bone -> Pelvis now has_child_colliders == true.
    component<BoxCollider>(mid_go);
    fixed_update(dt);
    expect(query_scene()->raycast({5.f, 3.f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value(),
           "child collider attached to intermediate bone is raycastable on Pelvis actor");

    // Move ONLY the intermediate Spine bone while Pelvis is also dirty -> Pelvis compound shape must move to y=1.5!
    root_go->transform()->set_position({6.f, 0.f, 0.f});
    mid_go->transform()->set_local_position({0.f, 1.5f, 0.f});
    fixed_update(dt);
    expect(query_scene()->raycast({6.f, 1.5f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value() &&
               !query_scene()->raycast({6.f, 3.f, -3.f}, {0.f, 0.f, 1.f}, 6.f).has_value(),
           "moving intermediate bone with child collider rebuilds parent Rigidbody compound pose");

    // Spawn, rebuild, and destroy unrelated non-jointed Rigidbodies while the joint holds j_hang up.
    auto* extra = player::create_game_object("ExtraRB");
    extra->transform()->set_position({-10.f, 0.f, 0.f});
    auto* extra_rb = component<Rigidbody>(extra);
    extra_rb->dynamics.kinematic = true;
    component<BoxCollider>(extra);
    for (int i = 0; i < 10; ++i) fixed_update(dt);
    player::destroy_immediate(extra);
    for (int i = 0; i < 10; ++i) fixed_update(dt);
    expect(j_hang->transform()->position().y > 3.5f,
           "CharacterJoint stays linked across unrelated Rigidbody additions and removals");

    player::destroy_immediate(j_hang);
    player::destroy_immediate(j_anchor);
    player::destroy_immediate(root_go);
    physics3d::shutdown();
}

void kinematic_epsilon_skip_and_incremental_writeback() {
    physics3d::shutdown();

    // Static trigger volume spanning all kinematic bodies so mark_dynamic_moved() is active.
    auto* trig_go = player::create_game_object("Zone");
    trig_go->transform()->set_position({0, 0, 0});
    auto* trig_box = component<BoxCollider>(trig_go);
    trig_box->size = {40, 10, 40};
    trig_box->is_trigger = true;

    // 16 animated kinematic body-part Rigidbodies.
    std::vector<GameObject*> limbs;
    for (int i = 0; i < 16; ++i) {
        auto* go = player::create_game_object("Limb");
        go->transform()->set_position({float(i) * 1.5f - 10.0f, 0.0f, 0.0f});
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.kinematic = true;
        component<BoxCollider>(go);
        limbs.push_back(go);
    }

    // Floor + sleeping dynamic body + falling striker to test incremental write_back wakeup.
    auto* floor = player::create_game_object("Floor");
    floor->transform()->set_position({0, -5.5f, 15});
    component<BoxCollider>(floor)->size = {20, 1, 20};

    auto* sleeper_go = player::create_game_object("Sleeper");
    sleeper_go->transform()->set_position({0, -4.5f, 15});
    auto* sleeper_rb = component<Rigidbody>(sleeper_go);
    component<BoxCollider>(sleeper_go);

    // Kinematic mover to verify MovePosition velocity set + post-move zeroing under incremental write_back.
    auto* mover_go = player::create_game_object("Mover");
    mover_go->transform()->set_position({0, 0, -15});
    auto* mover_rb = component<Rigidbody>(mover_go);
    mover_rb->dynamics.kinematic = true;
    component<BoxCollider>(mover_go);

    sync_transforms();
    for (int i = 0; i < 60; ++i) fixed_update(dt);
    expect(sleeper_rb->sleeping, "sleeper rests asleep on floor");

    // 1. Sub-epsilon kinematic jitter (< 1e-5 m, < 1e-7 quat dot delta) must skip PhysX setGlobalPose
    //    and avoid marking dynamic actors moved for trigger_pairs.
    const auto* sc = query_scene();
    expect(sc != nullptr, "scene active");
    const uint64_t writes_before = sc->dynamic_pose_writes_for_test();
    const uint64_t marks_before = sc->moved_dynamic_marks_for_test();
    for (int i = 0; i < 16; ++i) {
        auto* t = limbs[i]->transform();
        const Vector3 base{float(i) * 1.5f - 10.0f, 0.0f, 0.0f};
        t->set_position({base.x + 2.5e-6f, base.y - 2.0e-6f, base.z + 1.0e-6f});
        // ~0.0001 rad turn around Y -> cos(theta/2) = 1 - 1.25e-9 (well within 1e-7).
        t->set_rotation({0.0f, 0.00005f, 0.0f, 0.99999999875f});
    }
    // Check both query-time auto-sync and fixed_update: neither should push to PhysX or mark moved_dynamic.
    expect(query_scene() == sc, "query_scene reuses active scene");
    expect(sc->dynamic_pose_writes_for_test() == writes_before,
           "sub-epsilon kinematic jitter skips PhysX set_pose_fast on query auto-sync");
    expect(sc->moved_dynamic_marks_for_test() == marks_before,
           "sub-epsilon kinematic jitter does not dirty moved_dynamic for trigger_pairs");
    fixed_update(dt);
    expect(sc->dynamic_pose_writes_for_test() == writes_before,
           "sub-epsilon kinematic jitter skips PhysX set_pose_fast on fixed_update");
    expect(sc->moved_dynamic_marks_for_test() - marks_before == sc->step_active_bodies().size(),
           "only PhysX-simulated active dynamic bodies mark moved_dynamic during step");

    // 2. Cumulative slow drift across multiple frames must flush once total delta >= 1e-5 m
    //    (because comparison is against the last actually synced PhysX pose, not previous Transform).
    auto* drift_t = limbs[0]->transform();
    const Vector3 drift_start{-10.0f, 0.0f, 0.0f};
    for (int step = 1; step <= 3; ++step) {
        drift_t->set_position({drift_start.x + float(step) * 3.0e-6f, 0.0f, 0.0f});
        fixed_update(dt);
    }
    expect(sc->dynamic_pose_writes_for_test() == writes_before,
           "cumulative drift < 1e-5 m still skipped");
    drift_t->set_position({drift_start.x + 1.2e-5f, 0.0f, 0.0f});
    fixed_update(dt);
    expect(sc->dynamic_pose_writes_for_test() == writes_before + 1,
           "cumulative drift >= 1e-5 m flushes into PhysX");

    // 3. Real kinematic movement updates queries & raycasts immediately.
    const uint64_t writes_before_real = sc->dynamic_pose_writes_for_test();
    limbs[1]->transform()->set_position({-8.5f, 3.0f, 0.0f});
    fixed_update(dt);
    expect(sc->dynamic_pose_writes_for_test() == writes_before_real + 1,
           "real kinematic move updates PhysX pose");
    expect(query_scene()->raycast({-8.5f, 3.0f, -3.0f}, {0, 0, 1}, 6.0f, QueryMask(~0u, 0u)).has_value() &&
               !query_scene()->raycast({-8.5f, 0.0f, -3.0f}, {0, 0, 1}, 6.0f, QueryMask(~0u, 0u)).has_value(),
           "raycast sees moved kinematic limb at new pose");

    // 4. Explicit Rigidbody teleport flushes even for a sub-epsilon delta.
    auto* limb2_rb = static_cast<Rigidbody*>(limbs[2]->components[1]);
    const uint64_t writes_before_tp = sc->dynamic_pose_writes_for_test();
    limb2_rb->prepare_teleport();
    limbs[2]->transform()->set_position({-7.0f + 2.0e-6f, 0.0f, 0.0f});
    fixed_update(dt);
    expect(sc->dynamic_pose_writes_for_test() == writes_before_tp + 1,
           "explicit Rigidbody teleport is never skipped by kinematic epsilon");

    // 5. Incremental write_back: kinematic MovePosition sets velocity on step N and clears it on step N+1.
    mover_rb->move_position = Vector3{2.0f, 0.0f, -15.0f};
    fixed_update(dt);
    expect_near(mover_go->transform()->position().x, 2.0f, 1e-4, "MovePosition updates kinematic transform");
    expect(mover_rb->velocity.linear.x > 10.0f, "MovePosition reports nonzero kinematic velocity");
    fixed_update(dt);
    expect_near(mover_rb->velocity.linear.x, 0.0f, 1e-4, "kinematic velocity clears back to zero on next step");

    // 6. Incremental write_back: sleeping dynamic body woken by a colliding body gets written back.
    auto* striker_go = player::create_game_object("Striker");
    striker_go->transform()->set_position({-1.5f, -4.5f, 15.0f});
    auto* striker_rb = component<Rigidbody>(striker_go);
    striker_rb->velocity.linear = {10.0f, 0.0f, 0.0f};
    component<BoxCollider>(striker_go);
    for (int i = 0; i < 20; ++i) fixed_update(dt);
    expect(!sleeper_rb->sleeping && sleeper_go->transform()->position().x > 0.2f,
           "sleeping dynamic body woken by impact is written back by incremental write_back");

    player::destroy_immediate(striker_go);
    player::destroy_immediate(mover_go);
    player::destroy_immediate(sleeper_go);
    player::destroy_immediate(floor);
    for (auto* go : limbs) player::destroy_immediate(go);
    player::destroy_immediate(trig_go);
    physics3d::shutdown();
}

void point_velocity_and_simple_move() {
    auto get_point_vel = test_icall<void (*)(Il2CppObject*, const Vector3*, Vector3*)>(
        "UnityEngine.Rigidbody::GetPointVelocity_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)");
    auto get_point_vel_native = test_icall<void (*)(intptr_t, const Vector3*, Vector3*)>(
        "UnityEngine.Rigidbody::GetPointVelocity_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)");
    auto simple_move = test_icall<bool (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.CharacterController::SimpleMove_Injected(UnityEngine.Vector3&)");
    if (g_failures) return;

    physics3d::shutdown();

    // 1. Rigidbody::GetPointVelocity: v + cross(w, point - worldCenterOfMass).
    auto* rb_go = player::create_game_object("SpinBox");
    rb_go->transform()->set_position({10.f, 0.f, 0.f});
    auto* box = component<BoxCollider>(rb_go);
    box->center = {1.f, 0.f, 0.f};  // worldCenterOfMass = (11, 0, 0)
    auto* rb = component<Rigidbody>(rb_go);
    rb->dynamics.use_gravity = false;
    rb->velocity.linear = {1.f, 0.f, 0.f};
    rb->velocity.angular = {0.f, 0.f, 3.f};
    sync_transforms();

    auto* rb_self = reinterpret_cast<Il2CppObject*>(&rb);
    Vector3 out{};
    const Vector3 at_com{11.f, 0.f, 0.f};
    get_point_vel(rb_self, &at_com, &out);
    expect_near(out.x, 1.f, 1e-4, "GetPointVelocity at COM returns linear x");
    expect_near(out.y, 0.f, 1e-4, "GetPointVelocity at COM returns linear y");
    expect_near(out.z, 0.f, 1e-4, "GetPointVelocity at COM returns linear z");

    // Lever arm r = (13, 0, 0) - (11, 0, 0) = (2, 0, 0); cross((0,0,3), (2,0,0)) = (0, 6, 0).
    const Vector3 arm{13.f, 0.f, 0.f};
    get_point_vel(rb_self, &arm, &out);
    expect_near(out.x, 1.f, 1e-4, "GetPointVelocity lever arm x");
    expect_near(out.y, 6.f, 1e-4, "GetPointVelocity lever arm y");
    expect_near(out.z, 0.f, 1e-4, "GetPointVelocity lever arm z");

    Vector3 out_native{};
    get_point_vel_native(reinterpret_cast<intptr_t>(rb), &arm, &out_native);
    expect_near(out_native.y, 6.f, 1e-4, "GetPointVelocity native overload matches direct");

    // 2. CharacterController::SimpleMove: ignores speed.y, applies gravity, returns isGrounded.
    auto* floor_go = player::create_game_object("Floor");
    floor_go->transform()->set_position({0.f, -0.5f, 0.f});
    component<BoxCollider>(floor_go)->size = {40.f, 1.f, 40.f};

    auto* cc_go = player::create_game_object("Walker");
    cc_go->transform()->set_position({0.f, 2.f, 0.f});  // bottom of height=2 capsule starts at y=1.0, above floor y=0
    auto* cc = component<CharacterController>(cc_go);
    auto* cc_self = reinterpret_cast<Il2CppObject*>(&cc);
    sync_transforms();

    const float saved_dt = player::state.delta_time;
    const bool saved_fixed = player::state.in_fixed_update;
    player::state.in_fixed_update = false;
    player::state.delta_time = 0.05f;

    // Passing huge positive speed.y must be ignored; controller moves +X and falls under gravity.
    const Vector3 move_cmd{4.f, 50.f, 0.f};
    const bool g0 = simple_move(cc_self, &move_cmd);
    expect(!g0, "SimpleMove returns false while airborne");
    expect_near(cc_go->transform()->position().x, 0.2f, 1e-3, "SimpleMove moves horizontally by speed * dt");
    expect(cc_go->transform()->position().y < 2.f, "SimpleMove ignores positive speed.y and applies gravity");

    // Step until grounded on floor.
    bool landed = false;
    for (int i = 0; i < 40; ++i) {
        if (simple_move(cc_self, &move_cmd)) {
            landed = true;
            break;
        }
    }
    expect(landed, "SimpleMove eventually lands and returns isGrounded=true");
    const Vector3 zero_speed{0.f, 0.f, 0.f};
    expect(simple_move(cc_self, &zero_speed), "SimpleMove stays grounded on floor with zero horizontal speed");

    // Zero dt preserves grounded state without moving.
    const float x_before = cc_go->transform()->position().x;
    player::state.delta_time = 0.f;
    expect(simple_move(cc_self, &move_cmd) && std::abs(cc_go->transform()->position().x - x_before) < 1e-6f,
           "SimpleMove with dt=0 preserves grounded flag without moving");

    player::state.delta_time = saved_dt;
    player::state.in_fixed_update = saved_fixed;
    player::destroy_immediate(cc_go);
    player::destroy_immediate(floor_go);
    player::destroy_immediate(rb_go);
    physics3d::shutdown();
}

void in_place_animated_child_colliders_and_convex_hulls() {
    physics3d::shutdown();
    settings().auto_sync_transforms = true;

    // 1. Dynamic Rigidbody with animated child Box, Capsule, and convex MeshCollider.
    auto* root = player::create_game_object("AnimRoot");
    root->transform()->set_position({0.f, 5.f, 0.f});
    auto* rb = component<Rigidbody>(root);
    rb->dynamics.use_gravity = false;
    rb->dynamics.mass = 2.f;

    auto* box_child = player::create_game_object("ArmBox");
    player::set_parent(box_child->transform(), root->transform(), false);
    box_child->transform()->set_local_position({0.f, 0.f, 0.f});
    auto* box_col = component<BoxCollider>(box_child);
    box_col->size = {1.f, 1.f, 1.f};

    auto* cap_child = player::create_game_object("LegCap");
    player::set_parent(cap_child->transform(), root->transform(), false);
    cap_child->transform()->set_local_position({2.f, 0.f, 0.f});
    auto* cap_col = component<CapsuleCollider>(cap_child);
    cap_col->shape.radius = 0.25f;
    cap_col->shape.height = 2.f;
    cap_col->shape.direction = 1;  // Y

    auto* mesh = new render::Mesh();
    Vector3 tetra[] = {{-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.f, -0.5f, 0.5f}, {0.f, 0.5f, 0.f}};
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tetra), 4, true);

    auto* mesh_child = player::create_game_object("HeadConvex");
    player::set_parent(mesh_child->transform(), root->transform(), false);
    mesh_child->transform()->set_local_position({0.f, 0.f, 3.f});
    auto* mc = component<MeshCollider>(mesh_child);
    mc->convex = true;
    mc->mesh_id = mesh->instance_id;

    sync_transforms();
    auto hit0 = query_scene()->raycast({0.f, 8.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
    expect(hit0.has_value() && hit0->body != no_body, "initial child box hit succeeds");
    const BodyId orig_id = hit0 ? hit0->body : no_body;
    expect(hull_cache_size_for_test() == 1, "one convex hull cooked initially");

    // Put dynamic body to sleep, reset stats, then animate all 3 child colliders across multiple frames.
    rb->set_sleeping(true);
    fixed_update(dt);
    expect(rb->sleeping, "body starts asleep before child animation");
    reset_sync_stats_for_test();

    box_child->transform()->set_local_position({4.f, 0.f, 0.f});
    cap_child->transform()->set_local_position({6.f, 0.f, 0.f});
    cap_child->transform()->set_local_rotation({0.f, 0.f, std::sin(3.14159265f * 0.25f), std::cos(3.14159265f * 0.25f)});
    mesh_child->transform()->set_local_position({0.f, 0.f, 7.f});
    fixed_update(dt);

    // Actor BodyId must be unchanged (in-place setLocalPose, NOT destroy+recreate),
    // sleeping body must have woken, and prune_unused_hulls must NOT have run!
    auto hit_box = query_scene()->raycast({4.f, 8.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
    auto hit_cap = query_scene()->raycast({6.7f, 8.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
    auto hit_mesh = query_scene()->raycast({0.f, 8.f, 7.f}, {0.f, -1.f, 0.f}, 6.f);
    expect(hit_box && hit_box->body == orig_id && hit_box->collider == box_col->creation,
           "animated child box updates world pose in-place without recreating actor");
    expect(hit_cap && hit_cap->body == orig_id && hit_cap->collider == cap_col->creation,
           "animated rotated child capsule updates world pose in-place without recreating actor");
    expect(hit_mesh && hit_mesh->body == orig_id && hit_mesh->collider == mc->creation,
           "animated child convex MeshCollider updates world pose in-place without recreating actor");
    expect(!query_scene()->raycast({0.f, 8.f, 0.f}, {0.f, -1.f, 0.f}, 6.f).has_value(),
           "old child box position is cleared after in-place update");
    expect(!rb->sleeping, "moving a solid child collider wakes sleeping dynamic Rigidbody");
    expect(rb->mass_properties().center_of_mass.x > 2.f,
           "dynamic Rigidbody center_of_mass reflects moved child colliders");
    expect(sync_stats_for_test().hull_prunes == 0,
           "rigidly animating a child convex MeshCollider does not run prune_unused_hulls()");

    // Modifying the mesh vertices replaces the convex hull and MUST prune the old hull cleanly.
    tetra[3] = {0.f, 1.5f, 0.f};
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tetra), 4, true);
    fixed_update(dt);
    expect(sync_stats_for_test().hull_prunes >= 1,
           "mutating convex MeshCollider vertices runs prune_unused_hulls()");
    expect(hull_cache_size_for_test() == 1,
           "old unused convex hull is pruned with zero cache leak");

    // 2. Write-back with translating-only root body and nested child Rigidbody under a rotating parent.
    auto* parent_go = player::create_game_object("WbParent");
    parent_go->transform()->set_position({20.f, 0.f, 0.f});
    auto* parent_rb = component<Rigidbody>(parent_go);
    parent_rb->dynamics.use_gravity = false;
    parent_rb->dynamics.angular_drag = 0.f;
    component<BoxCollider>(parent_go);

    auto* nested_go = player::create_game_object("WbNested");
    player::set_parent(nested_go->transform(), parent_go->transform(), false);
    nested_go->transform()->set_local_position({0.f, 3.f, 0.f});
    auto* nested_rb = component<Rigidbody>(nested_go);
    nested_rb->dynamics.use_gravity = false;
    nested_rb->dynamics.constraints = Dynamics::freeze_rotation;
    component<BoxCollider>(nested_go);

    sync_transforms();
    parent_rb->velocity.angular = {0.f, 2.f, 0.f};
    nested_rb->velocity.linear = {1.f, 0.f, 0.f};
    fixed_update(dt);
    const Quaternion nested_world_rot = nested_go->transform()->rotation();
    expect_near(std::abs(nested_world_rot.w), 1.f, 1e-4,
                "nested Rigidbody keeps frozen world rotation when parent Rigidbody rotates");
    expect_near(nested_go->transform()->position().x, 20.f + dt, 1e-3,
                "nested Rigidbody translates accurately in write_back");

    player::destroy_immediate(nested_go);
    player::destroy_immediate(parent_go);
    player::destroy_immediate(root);
    player::destroy_immediate(mesh);
    physics3d::shutdown();
}

void in_place_review_regressions() {
    physics3d::shutdown();
    settings().auto_sync_transforms = true;

    // 1. Moving a kinematic child solid platform sideways wakes a sleeping dynamic Rigidbody resting on it.
    {
        auto* plat_root = player::create_game_object("PlatRoot");
        plat_root->transform()->set_position({500.f, 50.f, 0.f});
        auto* plat_rb = component<Rigidbody>(plat_root);
        plat_rb->dynamics.kinematic = true;
        auto* plat_child = player::create_game_object("PlatChild");
        player::set_parent(plat_child->transform(), plat_root->transform(), false);
        plat_child->transform()->set_local_position({0.f, -0.5f, 0.f});
        auto* plat_box = component<BoxCollider>(plat_child);
        plat_box->size = {4.f, 1.f, 4.f};

        auto* box_go = player::create_game_object("RestingBox");
        box_go->transform()->set_position({500.f, 50.55f, 0.f});
        auto* box_rb = component<Rigidbody>(box_go);
        component<BoxCollider>(box_go);

        sync_transforms();
        for (int i = 0; i < 180 && !box_rb->sleeping; ++i) fixed_update(dt);
        expect(box_rb->sleeping, "kinematic platform wakeup: dynamic box settles asleep on child platform");

        plat_child->transform()->set_local_position({10.f, -0.5f, 0.f});
        for (int i = 0; i < 30; ++i) fixed_update(dt);
        expect(!box_rb->sleeping && box_go->transform()->position().y < 49.5f,
               "kinematic platform wakeup: moving child platform sideways wakes and drops sleeping box");

        player::destroy_immediate(box_go);
        player::destroy_immediate(plat_root);
        physics3d::shutdown();
    }

    // 1b. Simultaneous parent + child movement under incremental sync: moving platform parent to X=-10
    //     and child to local X=20.25 must compute old wake bounds from pre-sync actor pose and wake
    //     the settled sleeping box so it drops instead of remaining suspended at Y=base+0.5.
    {
        settings().auto_sync_transforms = true;
        constexpr float base_y = 50.f;
        auto* plat_root = player::create_game_object("SimulPlatRoot");
        plat_root->transform()->set_position({0.f, base_y, 0.f});
        auto* plat_rb = component<Rigidbody>(plat_root);
        plat_rb->dynamics.kinematic = true;
        auto* plat_child = player::create_game_object("SimulPlatChild");
        player::set_parent(plat_child->transform(), plat_root->transform(), false);
        plat_child->transform()->set_local_position({0.f, -0.5f, 0.f});
        auto* plat_box = component<BoxCollider>(plat_child);
        plat_box->size = {4.f, 1.f, 4.f};

        auto* box_go = player::create_game_object("SimulRestingBox");
        box_go->transform()->set_position({0.f, base_y + 0.55f, 0.f});
        auto* box_rb = component<Rigidbody>(box_go);
        component<BoxCollider>(box_go);

        sync_transforms();
        for (int i = 0; i < 180 && !box_rb->sleeping; ++i) fixed_update(dt);
        expect(box_rb->sleeping, "simultaneous parent+child incremental: box settles asleep on platform");
        expect_near(box_go->transform()->position().y, base_y + 0.5f, 0.03,
                    "simultaneous parent+child incremental: settled box rests at Y=base+0.5");

        plat_root->transform()->set_position({-10.f, base_y, 0.f});
        plat_child->transform()->set_local_position({20.25f, -0.5f, 0.f});
        for (int i = 0; i < 10; ++i) fixed_update(dt);
        expect(!box_rb->sleeping && box_go->transform()->position().y < base_y + 0.35f,
               "simultaneous parent+child incremental: moving parent to X=-10 and child to X=20.25 wakes and drops box");

        player::destroy_immediate(box_go);
        player::destroy_immediate(plat_root);
        physics3d::shutdown();
    }

    // 1c. Reverse penetration under explicit sync_transforms(): moving platform parent to X=-10 and
    //     child to local X=20.25 (new world X=10.25) into a sleeping box must compute new wake bounds
    //     with the post-sync actor pose so the box wakes and resolves penetration.
    {
        settings().auto_sync_transforms = false;
        constexpr float base_y = 50.f;
        auto* floor_go = player::create_game_object("RevFloor");
        floor_go->transform()->set_position({0.f, base_y - 0.5f, 0.f});
        auto* floor_box = component<BoxCollider>(floor_go);
        floor_box->size = {40.f, 1.f, 40.f};

        auto* box_go = player::create_game_object("RevSleepingBox");
        box_go->transform()->set_position({10.25f, base_y + 0.55f, 0.f});
        auto* box_rb = component<Rigidbody>(box_go);
        component<BoxCollider>(box_go);

        auto* plat_root = player::create_game_object("RevPlatRoot");
        plat_root->transform()->set_position({0.f, base_y, 0.f});
        auto* plat_rb = component<Rigidbody>(plat_root);
        plat_rb->dynamics.kinematic = true;
        auto* plat_child = player::create_game_object("RevPlatChild");
        player::set_parent(plat_child->transform(), plat_root->transform(), false);
        plat_child->transform()->set_local_position({0.f, 0.5f, 0.f});
        component<BoxCollider>(plat_child);

        sync_transforms();
        for (int i = 0; i < 180 && !box_rb->sleeping; ++i) fixed_update(dt);
        expect(box_rb->sleeping, "simultaneous parent+child explicit: target box settles asleep on floor");

        plat_root->transform()->set_position({-10.f, base_y, 0.f});
        plat_child->transform()->set_local_position({20.25f, 0.5f, 0.f});
        sync_transforms();
        fixed_update(dt);
        expect(!box_rb->sleeping, "simultaneous parent+child explicit: reverse penetration wakes sleeping box");
        for (int i = 0; i < 9; ++i) fixed_update(dt);
        const Vector3 bp = box_go->transform()->position();
        expect(std::abs(bp.x - 10.25f) > 0.25f || std::abs(bp.z) > 0.25f || bp.y > base_y + 0.9f,
               "simultaneous parent+child explicit: reverse penetration resolves overlap");

        player::destroy_immediate(plat_root);
        player::destroy_immediate(box_go);
        player::destroy_immediate(floor_go);
        physics3d::shutdown();
    }

    // 2. Wake-up collision eligibility end-to-end: excluded layer, ignored collider pair,
    //    detectCollisions=false, and trigger-only sleeping bodies stay asleep while an eligible
    //    overlapping sleeping body wakes.
    {
        settings().auto_sync_transforms = true;
        constexpr float base_y = 100.f;
        const uint32_t saved_l0 = settings().layers[0];
        const uint32_t saved_l2 = settings().layers[2];
        settings().layers[0] &= ~(1u << 2);
        settings().layers[2] &= ~(1u << 0);

        auto* mover_root = player::create_game_object("EligMoverRoot");
        mover_root->transform()->set_position({0.f, base_y, 0.f});
        auto* mover_rb = component<Rigidbody>(mover_root);
        mover_rb->dynamics.kinematic = true;
        auto* mover_child = player::create_game_object("EligMoverChild");
        player::set_parent(mover_child->transform(), mover_root->transform(), false);
        mover_child->transform()->set_local_position({10.f, 0.5f, 0.f});
        auto* mover_box = component<BoxCollider>(mover_child);
        mover_box->size = {1.f, 1.f, 12.f};

        auto make_sleeper = [&](const char* name, float z, int layer, bool trigger) {
            auto* go = player::create_game_object(name);
            go->layer = layer;
            go->transform()->set_position({0.f, base_y + 0.5f, z});
            auto* rb = component<Rigidbody>(go);
            rb->dynamics.use_gravity = false;
            auto* bc = component<BoxCollider>(go);
            bc->is_trigger = trigger;
            return std::tuple{go, rb, bc};
        };
        auto [excl_go, excl_rb, excl_bc] = make_sleeper("EligExclLayer", -4.f, 2, false);
        auto [ign_go, ign_rb, ign_bc] = make_sleeper("EligIgnoredPair", -2.f, 0, false);
        auto [nodet_go, nodet_rb, nodet_bc] = make_sleeper("EligNoDetect", 0.f, 0, false);
        auto [trig_go, trig_rb, trig_bc] = make_sleeper("EligTrigOnly", 2.f, 0, true);
        auto [elig_go, elig_rb, elig_bc] = make_sleeper("EligControl", 4.f, 0, false);
        (void)excl_bc;
        (void)nodet_bc;
        (void)trig_bc;
        (void)elig_bc;

        sync_transforms();
        set_ignore_collision(mover_box, ign_bc, true);
        nodet_rb->set_detect_collisions(false);
        for (Rigidbody* r : {excl_rb, ign_rb, nodet_rb, trig_rb, elig_rb}) r->set_sleeping(true);
        fixed_update(dt);
        expect(excl_rb->sleeping && ign_rb->sleeping && nodet_rb->sleeping && trig_rb->sleeping && elig_rb->sleeping,
               "wakeup eligibility: all 5 bodies start asleep");

        mover_child->transform()->set_local_position({0.25f, 0.5f, 0.f});
        fixed_update(dt);
        expect(excl_rb->sleeping, "wakeup eligibility: excluded layer body stays asleep");
        expect(ign_rb->sleeping, "wakeup eligibility: ignored collider pair body stays asleep");
        expect(nodet_rb->sleeping, "wakeup eligibility: detectCollisions=false body stays asleep");
        expect(trig_rb->sleeping, "wakeup eligibility: trigger-only body stays asleep");
        expect(!elig_rb->sleeping, "wakeup eligibility: eligible overlapping sleeping body wakes");

        settings().layers[0] = saved_l0;
        settings().layers[2] = saved_l2;
        player::destroy_immediate(elig_go);
        player::destroy_immediate(trig_go);
        player::destroy_immediate(nodet_go);
        player::destroy_immediate(ign_go);
        player::destroy_immediate(excl_go);
        player::destroy_immediate(mover_root);
        physics3d::shutdown();
    }

    // 4. Direct retirement of one of two convex MeshColliders attached to one Rigidbody must prune
    //    its unused convex hull immediately and stay pruned across subsequent child movements.
    {
        auto* root = player::create_game_object("DualConvexRB");
        root->transform()->set_position({0.f, 0.f, 0.f});
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.kinematic = true;

        auto* mesh1 = new render::Mesh();
        Vector3 v1[] = {{-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.f, -0.5f, 0.5f}, {0.f, 0.5f, 0.f}};
        mesh1->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v1), 4, true);

        auto* mesh2 = new render::Mesh();
        Vector3 v2[] = {{-1.f, -0.5f, -0.5f}, {1.f, -0.5f, -0.5f}, {0.f, -0.5f, 1.f}, {0.f, 1.f, 0.f}};
        mesh2->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v2), 4, true);

        auto* c1_go = player::create_game_object("ConvexChild1");
        player::set_parent(c1_go->transform(), root->transform(), false);
        auto* mc1 = component<MeshCollider>(c1_go);
        mc1->convex = true;
        mc1->mesh_id = mesh1->instance_id;

        auto* c2_go = player::create_game_object("ConvexChild2");
        player::set_parent(c2_go->transform(), root->transform(), false);
        c2_go->transform()->set_local_position({3.f, 0.f, 0.f});
        auto* mc2 = component<MeshCollider>(c2_go);
        mc2->convex = true;
        mc2->mesh_id = mesh2->instance_id;

        sync_transforms();
        expect(hull_cache_size_for_test() == 2, "dual convex retirement: starts with 2 cooked hulls");

        // Directly retire mc2 without destroy_immediate / note_disabled.
        retire_object(mc2);
        fixed_update(dt);
        expect(hull_cache_size_for_test() == 1,
               "dual convex retirement: unused hull is pruned immediately after direct collider retirement");

        for (int i = 1; i <= 5; ++i) {
            c1_go->transform()->set_local_position({float(i), 0.f, 0.f});
            fixed_update(dt);
        }
        expect(hull_cache_size_for_test() == 1,
               "dual convex retirement: hull cache stays at 1 across subsequent surviving child moves");

        player::destroy_immediate(root);
        player::destroy_immediate(mesh1);
        player::destroy_immediate(mesh2);
        physics3d::shutdown();
    }

    // 6. Trigger-only edits on a translated sleeping dynamic body with an unchanged solid child
    //    must not wake the body due to world-space float32 round-trip noise.
    {
        auto* root = player::create_game_object("TriggerSleepRB");
        root->transform()->set_position({0.f, 0.f, 0.f});
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.use_gravity = false;
        auto* trig = component<BoxCollider>(root);
        trig->is_trigger = true;

        auto* solid_child = player::create_game_object("SolidChild");
        player::set_parent(solid_child->transform(), root->transform(), false);
        solid_child->transform()->set_local_position({0.1f, 0.f, 0.f});
        component<BoxCollider>(solid_child);

        sync_transforms();
        // Translate the body to x=100 so world-space round-trip (100.1f - 100.0f) differs from 0.1f.
        root->transform()->set_position({100.f, 0.f, 0.f});
        fixed_update(dt);
        rb->set_sleeping(true);
        fixed_update(dt);
        expect(rb->sleeping, "trigger-only edit sleep: translated body starts asleep");

        trig->center = {0.f, 2.f, 0.f};
        note_state_changed(trig);
        fixed_update(dt);
        expect(rb->sleeping,
               "trigger-only edit sleep: editing trigger center does not wake sleeping body via child round-trip noise");

        player::destroy_immediate(root);
        physics3d::shutdown();
    }

    // 4. Mixed compound movement: parent actor moves while ONLY a trigger child changes locally;
    //    sleeping dynamic box supported by the unchanged solid child must wake and fall in both
    //    incremental (auto_sync_transforms = true) and explicit (auto_sync_transforms = false) sync.
    for (int mode = 0; mode < 2; ++mode) {
        const bool auto_sync = (mode == 0);
        physics3d::shutdown();
        settings().auto_sync_transforms = auto_sync;

        auto* plat_root = player::create_game_object("MixedPlatRoot");
        plat_root->transform()->set_position({0.f, 50.f, 0.f});
        auto* plat_rb = component<Rigidbody>(plat_root);
        plat_rb->dynamics.kinematic = true;

        auto* solid_child = player::create_game_object("MixedSolidChild");
        solid_child->transform()->set_parent(plat_root->transform(), false);
        solid_child->transform()->set_local_position({0.f, 0.f, 0.f});
        auto* solid_box = component<BoxCollider>(solid_child);
        solid_box->size = {4.f, 1.f, 4.f};

        auto* trig_child = player::create_game_object("MixedTrigChild");
        trig_child->transform()->set_parent(plat_root->transform(), false);
        trig_child->transform()->set_local_position({0.f, 2.f, 0.f});
        auto* trig_box = component<BoxCollider>(trig_child);
        trig_box->size = {1.f, 1.f, 1.f};
        trig_box->is_trigger = true;

        auto* crate = player::create_game_object("MixedCrate");
        crate->transform()->set_position({0.f, 51.0f, 0.f});
        auto* crate_rb = component<Rigidbody>(crate);
        crate_rb->dynamics.use_gravity = true;
        component<BoxCollider>(crate)->size = {1.f, 1.f, 1.f};

        if (!auto_sync) sync_transforms();
        for (int i = 0; i < 60; ++i) fixed_update(dt);
        crate_rb->set_sleeping(true);
        fixed_update(dt);
        const float settled_y = crate->transform()->position().y;
        expect(crate_rb->sleeping && settled_y > 50.8f,
               auto_sync ? "mixed compound (auto): crate settles and sleeps on unchanged solid child"
                         : "mixed compound (explicit): crate settles and sleeps on unchanged solid child");

        // Move parent sideways 10m while ONLY the trigger child changes locally.
        plat_root->transform()->set_position({10.f, 50.f, 0.f});
        trig_child->transform()->set_local_position({0.f, 3.f, 0.f});
        if (!auto_sync) sync_transforms();
        for (int i = 0; i < 10; ++i) fixed_update(dt);
        expect(!crate_rb->sleeping && crate->transform()->position().y < settled_y - 0.1f,
               auto_sync ? "mixed compound (auto): parent move + trigger-only local edit wakes unsupported crate"
                         : "mixed compound (explicit): parent move + trigger-only local edit wakes unsupported crate");

        player::destroy_immediate(crate);
        player::destroy_immediate(plat_root);
        settings().auto_sync_transforms = true;
        physics3d::shutdown();
    }
}

void hierarchy_pose_sync() {
    shutdown();
    auto* parent = player::create_game_object("Parent");
    auto* go = player::create_game_object("Body");
    auto* t = go->transform();
    player::set_parent(t, parent->transform(), false);
    parent->transform()->set_local_rotation({-.70710683f, 0, 0, .70710683f});
    t->set_local_position({0, 0, 740});
    component<BoxCollider>(go);
    auto* rb = component<Rigidbody>(go);
    sync_transforms();
    expect_near(rb->query_pose().position.z, t->position().z, 1e-7,
                "initial rigidbody position agrees with the rotated hierarchy");
    t->set_local_position({0, 0, 750});
    sync_transforms();
    expect_near(rb->query_pose().position.z, t->position().z, 1e-7,
                "moving a child preserves the hierarchy position during sync");
    parent->transform()->set_local_position({0, 0, 1});
    sync_transforms();
    expect_near(rb->query_pose().position.z, t->position().z, 1e-7,
                "moving the parent preserves the hierarchy position during sync");
    player::destroy_immediate(parent);
    shutdown();
}

void compound_collider_hierarchy_attachment_order() {
    physics3d::shutdown();
    settings().auto_sync_transforms = true;

    // Create colliders in an order that conflicts with both transform hierarchy and collider type:
    //   - child_second (BoxCollider) has the lowest Component::creation serial, but is children[1]
    //   - child_first  (BoxCollider) has a higher creation serial, and is children[0]
    //   - root_capsule (CapsuleCollider) has the highest creation serial and a type sorted after Box,
    //     but sits on the root GameObject (visited first in Unity pre-order DFS).
    constexpr int layer = 19;
    auto* root = player::create_game_object("HierarchyRoot");
    root->layer = layer;
    auto* rb = component<Rigidbody>(root);
    rb->dynamics.use_gravity = false;

    auto* second_go = player::create_game_object("ChildSecond");
    second_go->layer = layer;
    auto* second_box = component<BoxCollider>(second_go);
    second_box->size = {2.f, 2.f, 2.f};

    auto* first_go = player::create_game_object("ChildFirst");
    first_go->layer = layer;
    auto* first_box = component<BoxCollider>(first_go);
    first_box->size = {2.f, 2.f, 2.f};

    auto* root_cap = component<CapsuleCollider>(root);
    root_cap->shape.radius = 1.f;
    root_cap->shape.height = 2.f;

    // Attach in Unity hierarchy order: root -> [first_go, second_go].
    player::set_parent(first_go->transform(), root->transform(), false);
    player::set_parent(second_go->transform(), root->transform(), false);

    auto collect_overlap_order = [&]() {
        std::vector<uint32_t> order;
        const auto* scene = query_scene();
        if (scene) {
            scene->overlap_all(
                Box{{0.5f, 0.5f, 0.5f}},
                {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f, 1.f}},
                QueryMask{1u << layer, 1u << layer},
                [](void* ctx, const Hit& h) {
                    static_cast<std::vector<uint32_t>*>(ctx)->push_back(h.collider);
                    return true;
                },
                &order);
        }
        return order;
    };

    // 1. Full sync_world path must attach shapes in pre-order DFS: root_cap, first_box, second_box.
    sync_transforms();
    auto order = collect_overlap_order();
    expect(order.size() == 3 &&
               order[0] == root_cap->creation &&
               order[1] == first_box->creation &&
               order[2] == second_box->creation,
           "sync_world attaches compound colliders in Unity pre-order hierarchy order");

    // 2. Incremental sync_body_subtree_shapes path must preserve the exact same hierarchy order
    //    without triggering a spurious actor rebuild.
    first_go->transform()->set_local_position({0.1f, 0.f, 0.f});
    order = collect_overlap_order();
    expect(order.size() == 3 &&
               order[0] == root_cap->creation &&
               order[1] == first_box->creation &&
               order[2] == second_box->creation,
           "incremental compound sync preserves Unity pre-order hierarchy order");

    player::destroy_immediate(root);
    physics3d::shutdown();
}

void async_fixed_update_reentry_transforms_and_2d_coupling() {
    physics3d::shutdown();
    const char* prev_workers_env = std::getenv("RADICAL_PHYSICS_WORKERS");
    const std::string saved_workers = prev_workers_env ? prev_workers_env : "";
    set_env("RADICAL_PHYSICS_WORKERS", "1");
    settings().auto_sync_transforms = true;

    constexpr int layer = 21;
    const QueryMask mask{1u << layer, 1u << layer};

    auto* dyn_go = player::create_game_object("AsyncDyn");
    dyn_go->layer = layer;
    dyn_go->transform()->set_position({0.f, 20.f, 0.f});
    auto* dyn_rb = component<Rigidbody>(dyn_go);
    dyn_rb->dynamics.use_gravity = true;
    component<BoxCollider>(dyn_go);

    auto* wall_go = player::create_game_object("AsyncStaticWall");
    wall_go->layer = layer;
    wall_go->transform()->set_position({10.f, 0.f, 0.f});
    auto* wall_box = component<BoxCollider>(wall_go);

    auto* kin_go = player::create_game_object("AsyncKin");
    kin_go->layer = layer;
    kin_go->transform()->set_position({-10.f, 0.f, 0.f});
    auto* kin_rb = component<Rigidbody>(kin_go);
    kin_rb->dynamics.kinematic = true;
    auto* kin_box = component<BoxCollider>(kin_go);

    sync_transforms();
    expect(query_scene() && query_scene()->worker_count() >= 1,
           "async fixed_update test created scene with background PhysX worker");
    if (!query_scene() || query_scene()->worker_count() == 0) {
        player::destroy_immediate(kin_go);
        player::destroy_immediate(wall_go);
        player::destroy_immediate(dyn_go);
        physics3d::shutdown();
        set_env("RADICAL_PHYSICS_WORKERS", saved_workers.c_str());
        return;
    }

    // 1. Reentrant fixed_update_begin() while an async step is in flight must return false
    //    without clearing the outstanding-step flag, so fixed_update_finish() still completes
    //    the original simulation cleanly.
    reset_sync_stats_for_test();
    const float y_before = dyn_go->transform()->position().y;
    expect(fixed_update_begin(dt, true), "async fixed_update_begin starts background step");
    expect(!fixed_update_begin(dt, true), "second fixed_update_begin rejects reentry while step is in flight");
    expect(!fixed_update_begin(dt, false), "non-overlap fixed_update_begin also rejects reentry while step is in flight");

    // 2. Intervening Transform edits made while the async 3D step is in flight (e.g. by
    //    overlapping Physics2D or callbacks) must NOT be cleared by fixed_update_finish().
    wall_go->transform()->set_position({25.f, 0.f, 0.f});
    kin_go->transform()->set_position({-25.f, 0.f, 0.f});
    fixed_update_finish();

    const float y_after = dyn_go->transform()->position().y;
    expect(y_after < y_before, "fixed_update_finish completes original simulation after rejected reentry");
    expect(sync_stats_for_test().overlapped_2d_steps == 1, "exactly one overlapped 2D/3D step recorded");

    // Next query with auto_sync_transforms=true must observe both intervening Transform edits.
    auto hit_wall_new = query_scene()->raycast({25.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f, mask);
    auto hit_wall_old = query_scene()->raycast({10.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f, mask);
    expect(hit_wall_new && hit_wall_new->collider == wall_box->creation,
           "intervening static collider move preserved across fixed_update_finish");
    expect(!hit_wall_old, "stale pre-edit static collider pose cleared after sync");

    auto hit_kin_new = query_scene()->raycast({-25.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f, mask);
    auto hit_kin_old = query_scene()->raycast({-10.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f, mask);
    expect(hit_kin_new && hit_kin_new->collider == kin_box->creation,
           "intervening kinematic body move preserved across fixed_update_finish");
    expect(!hit_kin_old, "stale pre-edit kinematic body pose cleared after sync");

    // 3. A static 3D collider parented under a 2D Rigidbody must disqualify 2D/3D overlap so
    //    fixed_update_begin(dt, true) completes synchronously and does not start an async step.
    auto* rb2d_go = player::create_game_object("ParentRB2D");
    component<physics2d::Rigidbody2D>(rb2d_go);
    player::set_parent(wall_go->transform(), rb2d_go->transform(), false);
    reset_sync_stats_for_test();
    const float y_before_coupled = dyn_go->transform()->position().y;
    expect(!fixed_update_begin(dt, true),
           "static 3D collider under Rigidbody2D disqualifies 2D/3D async overlap");
    expect(sync_stats_for_test().overlapped_2d_steps == 0,
           "no overlapped step counted when static 3D collider sits under Rigidbody2D");
    expect(dyn_go->transform()->position().y < y_before_coupled,
           "disqualified overlap step still completes synchronously");

    // Detaching the static 3D collider from the Rigidbody2D restores async overlap eligibility.
    player::set_parent(wall_go->transform(), nullptr, false);
    player::destroy_immediate(rb2d_go);
    reset_sync_stats_for_test();
    expect(fixed_update_begin(dt, true),
           "async overlap resumes once no 3D collider shares hierarchy with Rigidbody2D");
    fixed_update_finish();
    expect(sync_stats_for_test().overlapped_2d_steps == 1,
           "overlapped step counted after removing Rigidbody2D coupling");

    player::destroy_immediate(kin_go);
    player::destroy_immediate(wall_go);
    player::destroy_immediate(dyn_go);
    physics3d::shutdown();
    set_env("RADICAL_PHYSICS_WORKERS", saved_workers.c_str());
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--benchmark") {
        membership_churn(true);
        interpolation_rigs<1>(2, true, 1);
        interpolation_rigs(2, true, 1);
        for (int count : {6, 10, 13}) interpolation_rigs(count, true);
        interpolation_rigs(64, true, 1);
        return summary("physics3d_rigidbody_benchmark");
    }
    nested_layer_changes();
    hierarchy_pose_sync();
    membership_churn(false);
    query_during_membership_change();
    queued_fixed_inputs();
    queued_pose_inputs();
    rejected_fixed_steps();
    reparent_active_bodies(false);
    reparent_active_bodies(true);
    reparent_before_full_sync();
    removal_order(Removal::Destroy, 6, 0);
    removal_order(Removal::Destroy, 64, 0);
    removal_order(Removal::DestroyParent, 64, 0);
    removal_order(Removal::DestroyPairs, 64, 0);
    removal_order(Removal::Deactivate, 64, 11);
    removal_order(Removal::Deactivate, 64, 11, true);
    removal_order(Removal::Destroy, 64, 0, true);
    removal_order(Removal::Parent, 64, 11, true);
    removal_order(Removal::Collider, 6, 0, true);
    removal_order(Removal::Mixed, 64, 0, true);
    reactivated_before_sync();
    reactivated_joints();
    shared_body_destroy_order();
    physics3d::shutdown();
    joint_chain();
    // Start each order-sensitive joint fixture with a fresh PhysX constraint pool.
    physics3d::shutdown();
    joint_switch(false);
    physics3d::shutdown();
    joint_switch(true);
    physics3d::shutdown();
    joint_switch(true, true);
    physics3d::shutdown();
    joint_switch(true, true, true);
    kinematic_motion();
    collision_detection();
    forces();
    nested_forces();
    rotation_locks();
    constant_forces();
    interpolation();
    interpolation_flat_and_nested();
    interpolation_matching_parent_motion();
    interpolation_rigs(4, false);
    interpolation_reparent_after_step();
    interpolation_membership_changes();
    simulate();
    capsule_contacts();
    sphere_contacts();
    hierarchy();
    joint_axis();
    joint_anchors();
    joint_lifetime();
    mass_properties();
    creation();
    physics3d::shutdown();
    targeted_body_dirty_and_query_pose();
    explosion_force_and_materials();
    nonuniform_affine_sync_and_kinematic_interp();
    has_child_colliders_and_incremental_joints();
    kinematic_epsilon_skip_and_incremental_writeback();
    point_velocity_and_simple_move();
    in_place_animated_child_colliders_and_convex_hulls();
    in_place_review_regressions();
    compound_collider_hierarchy_attachment_order();
    async_fixed_update_reentry_transforms_and_2d_coupling();

    // Verify per-item SubtreeCache skipping, dirty_shape_mask partial updates, ancestor uniform &
    // non-uniform scale invalidation, nested Rigidbody guard, and 2-step write_back suppression
    // vs inter-step script Transform edits.
    {
        physics3d::shutdown();
        auto* anc = player::create_game_object("FastSyncAnc");
        anc->transform()->set_position({0, 10, 0});
        auto* root = player::create_game_object("FastSyncRoot");
        player::set_parent(root->transform(), anc->transform(), false);
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.use_gravity = false;
        rb->dynamics.constraints = Dynamics::freeze_rotation;

        auto* b1_go = player::create_game_object("FastSyncBox1");
        player::set_parent(b1_go->transform(), root->transform(), false);
        b1_go->transform()->set_local_position({-3, 0, 0});
        auto* b1 = component<BoxCollider>(b1_go);
        b1->size = {1, 1, 1};

        auto* s1_go = player::create_game_object("FastSyncSphere1");
        player::set_parent(s1_go->transform(), root->transform(), false);
        s1_go->transform()->set_local_position({0, 0, 0});
        auto* s1 = component<SphereCollider>(s1_go);
        s1->shape.radius = 0.5f;

        auto* c1_go = player::create_game_object("FastSyncCapsule1");
        player::set_parent(c1_go->transform(), root->transform(), false);
        c1_go->transform()->set_local_position({3, 0, 0});
        auto* c1 = component<CapsuleCollider>(c1_go);
        c1->shape.radius = 0.4f;
        c1->shape.height = 1.6f;

        auto expect_ray_hit = [](Vector3 origin, Vector3 dir, float dist, uint32_t expected_collider, const char* msg) {
            auto hit = query_scene()->raycast(origin, dir, dist);
            expect(hit.has_value() && hit->collider == expected_collider, msg);
        };

        // Prime SubtreeCache and initial actor.
        fixed_update(dt);
        expect_ray_hit({-3, 12, 0}, {0, -1, 0}, 4.f, b1->creation, "fast_sync: initial box hit");
        expect_ray_hit({0, 12, 0}, {0, -1, 0}, 4.f, s1->creation, "fast_sync: initial sphere hit");
        expect_ray_hit({3, 12, 0}, {0, -1, 0}, 4.f, c1->creation, "fast_sync: initial capsule hit");

        // Partial child-shape move: move ONLY b1_go; s1 and c1 hit SubtreeCache item cache and
        // dirty_shape_mask updates strictly 1 shape instead of 3.
        const uint64_t su_before = query_scene()->shape_pose_updates_for_test();
        b1_go->transform()->set_local_position({-5, 0, 0});
        fixed_update(dt);
        expect(query_scene()->shape_pose_updates_for_test() == su_before + 1u,
               "fast_sync: partial child move updates strictly 1 PhysX shape");
        expect_ray_hit({-5, 12, 0}, {0, -1, 0}, 4.f, b1->creation, "fast_sync: moved child box updated");
        expect_ray_hit({0, 12, 0}, {0, -1, 0}, 4.f, s1->creation, "fast_sync: unchanged sibling sphere preserved");
        expect_ray_hit({3, 12, 0}, {0, -1, 0}, 4.f, c1->creation, "fast_sync: unchanged sibling capsule preserved");

        // Ancestor uniform scale invalidates cached per-item attachments immediately.
        anc->transform()->local_scale = {2, 2, 2};
        anc->transform()->mark_transform_changed();
        fixed_update(dt);
        expect_ray_hit({-10, 14, 0}, {0, -1, 0}, 8.f, b1->creation,
                       "fast_sync: ancestor uniform scale invalidates item cache for box");
        expect_ray_hit({6, 14, 0}, {0, -1, 0}, 8.f, c1->creation,
                       "fast_sync: ancestor uniform scale invalidates item cache for capsule");

        // Ancestor non-uniform scale + root rotation invalidates root_geom_invariant cleanly.
        anc->transform()->local_scale = {3, 1, 1};
        anc->transform()->mark_transform_changed();
        root->transform()->set_local_rotation({0, 0.70710678f, 0, 0.70710678f});
        fixed_update(dt);
        // Under 90-deg Y rotation + X*3 ancestor scale, local (-5, 0, 0) maps to world (0, 10, 5).
        expect_ray_hit({0, 14, 5}, {0, -1, 0}, 8.f, b1->creation,
                       "fast_sync: non-uniform ancestor scale + root rotation invalidates item cache");

        // Reset scale/rotation and test nested child Rigidbody guard (has_nested_rb_or_cc).
        anc->transform()->local_scale = {1, 1, 1};
        anc->transform()->mark_transform_changed();
        root->transform()->set_local_rotation({0, 0, 0, 1});
        auto* nested_go = player::create_game_object("FastSyncNestedRB");
        player::set_parent(nested_go->transform(), b1_go->transform(), false);
        nested_go->transform()->set_local_position({0, 0, 4});
        auto* nested_rb = component<Rigidbody>(nested_go);
        nested_rb->dynamics.kinematic = true;
        auto* nested_box = component<BoxCollider>(nested_go);
        nested_box->size = {1, 1, 1};
        fixed_update(dt);
        expect_ray_hit({-5, 12, 4}, {0, -1, 0}, 4.f, nested_box->creation,
                       "fast_sync: nested Rigidbody synced initially");

        // Move b1_go (parent of nested_rb): nested_rb MUST still move (fast direct shortcut
        // must be disabled because has_nested_rb_or_cc is true).
        b1_go->transform()->set_local_position({-6, 0, 0});
        fixed_update(dt);
        expect_ray_hit({-6, 12, 4}, {0, -1, 0}, 4.f, nested_box->creation,
                       "fast_sync: nested Rigidbody moves when intermediate bone moves");

        anc->set_active_self(false);
    }

    // Dynamic nested Rigidbody attachment on an already-synchronized child collider and on an
    // intermediate ancestor above existing colliders must invalidate and enqueue the former
    // ancestor Rigidbody so no ghost collider remains on the parent actor.
    {
        physics3d::shutdown();
        auto* root = player::create_game_object("DynNestedRoot");
        root->transform()->set_position({0, 10, 0});
        auto* root_rb = component<Rigidbody>(root);
        root_rb->dynamics.kinematic = true;
        auto* root_box = component<BoxCollider>(root);
        root_box->size = {1, 1, 1};

        auto* child = player::create_game_object("DynNestedChild");
        player::set_parent(child->transform(), root->transform(), false);
        child->transform()->set_local_position({4, 0, 0});
        auto* child_box = component<BoxCollider>(child);
        child_box->size = {1, 1, 1};

        auto* mid = player::create_game_object("DynNestedMid");
        player::set_parent(mid->transform(), root->transform(), false);
        mid->transform()->set_local_position({-4, 0, 0});
        auto* grand = player::create_game_object("DynNestedGrand");
        player::set_parent(grand->transform(), mid->transform(), false);
        grand->transform()->set_local_position({0, 0, 2});
        auto* grand_box = component<BoxCollider>(grand);
        grand_box->size = {1, 1, 1};

        fixed_update(dt);
        auto h_init_child = query_scene()->raycast({4, 12, 0}, {0, -1, 0}, 4.f);
        expect(h_init_child.has_value() && h_init_child->collider == child_box->creation,
               "dyn_nested_rb: child collider initially synced on root Rigidbody");
        auto h_init_grand = query_scene()->raycast({-4, 12, 2}, {0, -1, 0}, 4.f);
        expect(h_init_grand.has_value() && h_init_grand->collider == grand_box->creation,
               "dyn_nested_rb: grandchild collider initially synced on root Rigidbody");

        // 1. Dynamically attach a Rigidbody directly to the synchronized child collider, then move it.
        auto* child_rb = component<Rigidbody>(child);
        child_rb->dynamics.kinematic = true;
        child->transform()->set_local_position({12, 0, 0});
        fixed_update(dt);
        auto h_new_child = query_scene()->raycast({12, 12, 0}, {0, -1, 0}, 4.f);
        auto h_old_child = query_scene()->raycast({4, 12, 0}, {0, -1, 0}, 4.f);
        expect(h_new_child.has_value() && h_new_child->collider == child_box->creation,
               "dyn_nested_rb: attached child Rigidbody hits at new location");
        expect(!h_old_child.has_value(),
               "dyn_nested_rb: no ghost collider left at former location on ancestor Rigidbody");

        // 2. Dynamically insert a Rigidbody on an intermediate ancestor above an existing collider.
        auto* mid_rb = component<Rigidbody>(mid);
        mid_rb->dynamics.kinematic = true;
        mid->transform()->set_local_position({-12, 0, 0});
        fixed_update(dt);
        auto h_new_grand = query_scene()->raycast({-12, 12, 2}, {0, -1, 0}, 4.f);
        auto h_old_grand = query_scene()->raycast({-4, 12, 2}, {0, -1, 0}, 4.f);
        expect(h_new_grand.has_value() && h_new_grand->collider == grand_box->creation,
               "dyn_nested_rb: intermediate Rigidbody takes ownership of grandchild collider");
        expect(!h_old_grand.has_value(),
               "dyn_nested_rb: no ghost grandchild collider left on root Rigidbody");

        // 3. Destroying the nested Rigidbody returns ownership cleanly to root_rb.
        player::destroy_immediate(child_rb);
        child->transform()->set_local_position({6, 0, 0});
        fixed_update(dt);
        auto h_ret_child = query_scene()->raycast({6, 12, 0}, {0, -1, 0}, 4.f);
        auto h_ret_old = query_scene()->raycast({12, 12, 0}, {0, -1, 0}, 4.f);
        expect(h_ret_child.has_value() && h_ret_child->collider == child_box->creation,
               "dyn_nested_rb: destroying child Rigidbody returns collider ownership to root");
        expect(!h_ret_old.has_value(),
               "dyn_nested_rb: destroyed child Rigidbody leaves no ghost collider");

        player::destroy_immediate(root);
    }

    // Cumulative sub-1e-5 geometry resize regression: sibling A grows by 6e-6 half-extent per
    // update while sibling B moves substantially, tested for both <= 64 and > 64 shapes, and
    // with simultaneous local pose motion on A.
    for (int shape_count : {2, 65}) {
        physics3d::shutdown();
        auto* root = player::create_game_object("CumResizeRoot");
        root->transform()->set_position({0, 10, 0});
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.kinematic = true;

        auto* go_a = player::create_game_object("CumResizeA");
        player::set_parent(go_a->transform(), root->transform(), false);
        go_a->transform()->set_local_position({0, 0, 0});
        auto* box_a = component<BoxCollider>(go_a);
        box_a->size = {1.f, 1.f, 1.f};

        std::vector<GameObject*> siblings;
        for (int i = 1; i < shape_count; ++i) {
            auto* g = player::create_game_object("CumResizeSib");
            player::set_parent(g->transform(), root->transform(), false);
            g->transform()->set_local_position({10.f + float(i) * 2.f, 0.f, 0.f});
            auto* b = component<BoxCollider>(g);
            b->size = {0.5f, 0.5f, 0.5f};
            siblings.push_back(g);
        }
        GameObject* go_b = siblings.back();

        fixed_update(dt);
        expect(!query_scene()->raycast({0.5015f, 12.f, 0.f}, {0.f, -1.f, 0.f}, 4.f).has_value(),
               "cum_resize: ray outside initial box A misses");

        // Each update grows box_a half-extent by 6e-6 (< 1e-5 threshold) while moving sibling B
        // and nudging A's local Z pose (verifying pose updates never clobber unapplied geom deltas).
        for (int step = 1; step <= 400; ++step) {
            box_a->size.x = 1.f + float(step) * 1.2e-5f;  // +6e-6 half-extent per step -> +0.0024 total
            go_a->transform()->set_local_position({0.f, 0.f, (step & 1) ? 0.01f : 0.f});
            go_b->transform()->set_local_position({10.f + float(shape_count) * 2.f, 0.f, float(step & 7)});
            fixed_update(dt);
        }
        go_a->transform()->set_local_position({0.f, 0.f, 0.f});
        fixed_update(dt);
        auto hit_grown = query_scene()->raycast({0.5015f, 12.f, 0.f}, {0.f, -1.f, 0.f}, 4.f);
        expect(hit_grown.has_value() && hit_grown->collider == box_a->creation,
               "cum_resize: cumulative sub-1e-5 half-extent growth eventually updates PhysX geometry");

        player::destroy_immediate(root);
    }

    // Rotated unparented Rigidbody root precision regression matching queries_test.cpp:1610-1639:
    // near-unit rotation projects root->lossy_scale() slightly above local_scale on X/Y, and
    // negated identity rotation (0, 0, 0, -1) matches local_scale identically.
    {
        physics3d::shutdown();
        auto* go = player::create_game_object("RotatedRootPrec");
        auto* t = go->transform();
        const Quaternion q{0.f, 0.f, -0.685310066f, -0.728251457f};
        t->local_rotation = q;
        t->local_scale = {1.6f, 1.6f, 1.6f};
        t->mark_transform_changed();
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.kinematic = true;
        auto* sc = component<SphereCollider>(go);
        sc->shape.radius = 10000.f;

        // Trigger sync_body_subtree_shapes() incremental path on the unparented rotated root.
        auto* dummy_child = player::create_game_object("RotatedRootDummy");
        player::set_parent(dummy_child->transform(), t, false);
        dummy_child->transform()->set_local_position({0.f, 500.f, 0.f});
        auto* dummy_bc = component<BoxCollider>(dummy_child);
        dummy_bc->size = {1.f, 1.f, 1.f};

        fixed_update(dt);
        dummy_child->transform()->set_local_position({0.f, 501.f, 0.f});
        fixed_update(dt);
        const Vector3 ls = t->lossy_scale();
        expect(ls.x > 1.6000003f, "rotated_root_prec: lossy_scale projects above 1.6 on X");
        // Sphere radius is 10000 * ls.x (~16000.0039), vs 16000.0 if raw local_scale were used.
        // Casting from X=16001 hits at ~0.9961 m with lossy_scale vs 1.0000 m with local_scale.
        const float expected_dist = 16001.f - 10000.f * ls.x;
        auto hit = query_scene()->raycast({16001.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, 2.f);
        expect(hit.has_value() && hit->collider == sc->creation,
               "rotated_root_prec: ray hits rotated unparented Rigidbody sphere");
        expect(hit.has_value() && std::abs(hit->distance - expected_dist) < 5e-4f,
               "rotated_root_prec: root collider uses root->lossy_scale() rather than raw local_scale");

        // Negated identity rotation (0, 0, 0, -1) still preserves exact local_scale.
        t->local_rotation = {0.f, 0.f, 0.f, -1.f};
        t->local_scale = {2.f, 1.f, 1.f};
        t->mark_transform_changed();
        sc->shape.radius = 1.f;
        fixed_update(dt);
        auto hit_neg_id = query_scene()->raycast({1.9f, 4.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
        expect(hit_neg_id.has_value() && hit_neg_id->collider == sc->creation,
               "rotated_root_prec: (0,0,0,-1) identity rotation preserves local_scale");

        player::destroy_immediate(go);
    }

    // RectTransform layout edits (sizeDelta / pivot) on a compound Rigidbody root must schedule
    // child-shape synchronization and move anchored child RectTransform colliders in PhysX.
    {
        physics3d::shutdown();
        auto* root_go = new GameObject();
        root_go->name = "RectRBRoot";
        auto* root_rt = new RectTransform();
        root_rt->set_local_position({0.f, 100.f, 0.f});
        root_rt->size_delta = {10.f, 10.f};
        root_rt->pivot = {0.5f, 0.5f};
        root_go->add_component(root_rt);
        auto* root_rb = component<Rigidbody>(root_go);
        root_rb->dynamics.kinematic = true;

        auto* child_go = new GameObject();
        child_go->name = "RectRBChild";
        auto* child_rt = new RectTransform();
        child_rt->anchor_min = {1.f, 0.5f};
        child_rt->anchor_max = {1.f, 0.5f};
        child_rt->anchored_position = {0.f, 0.f};
        child_go->add_component(child_rt);
        player::set_parent(child_rt, root_rt, false);
        auto* child_box = component<BoxCollider>(child_go);
        child_box->size = {1.f, 1.f, 1.f};

        // Initial: right-anchored child sits at X = (1 - 0.5) * 10 = 5, Y = 100.
        fixed_update(dt);
        auto h0 = query_scene()->raycast({5.f, 104.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
        expect(h0.has_value() && h0->collider == child_box->creation,
               "rect_transform: initial anchored child collider hit at X=5");

        // sizeDelta edit on root RectTransform shifts child to X = (1 - 0.5) * 20 = 10.
        root_rt->size_delta = {20.f, 10.f};
        root_rt->mark_transform_changed();
        fixed_update(dt);
        auto h1 = query_scene()->raycast({10.f, 104.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
        auto h1_old = query_scene()->raycast({5.f, 104.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
        expect(h1.has_value() && h1->collider == child_box->creation,
               "rect_transform: root sizeDelta edit moves anchored child collider to X=10");
        expect(!h1_old.has_value(),
               "rect_transform: root sizeDelta edit clears former child collider position");

        // pivot edit on root RectTransform shifts child to X = (1 - 0.0) * 20 = 20.
        root_rt->pivot = {0.f, 0.5f};
        root_rt->mark_transform_changed();
        fixed_update(dt);
        auto h2 = query_scene()->raycast({20.f, 104.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
        auto h2_old = query_scene()->raycast({10.f, 104.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
        expect(h2.has_value() && h2->collider == child_box->creation,
               "rect_transform: root pivot edit moves anchored child collider to X=20");
        expect(!h2_old.has_value(),
               "rect_transform: root pivot edit clears former child collider position");

        player::destroy_immediate(root_go);
    }

    // Explicit 32-, 64-, and 65-shape compound Rigidbody end-to-end mask boundary tests.
    for (int shape_count : {32, 64, 65}) {
        physics3d::shutdown();
        auto* root = player::create_game_object("MaskBoundRoot");
        root->transform()->set_position({0.f, 10.f, 0.f});
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.use_gravity = false;
        rb->dynamics.constraints = Dynamics::freeze_rotation;

        std::vector<GameObject*> children;
        std::vector<BoxCollider*> boxes;
        children.reserve(shape_count);
        boxes.reserve(shape_count);
        for (int i = 0; i < shape_count; ++i) {
            auto* ch = player::create_game_object("MaskBoundChild");
            player::set_parent(ch->transform(), root->transform(), false);
            ch->transform()->set_local_position({float(i) * 2.f, 0.f, 0.f});
            auto* bc = component<BoxCollider>(ch);
            bc->size = {0.5f, 0.5f, 0.5f};
            children.push_back(ch);
            boxes.push_back(bc);
        }

        fixed_update(dt);
        const int last = shape_count - 1;
        const uint64_t su_before = query_scene()->shape_pose_updates_for_test();
        children[last]->transform()->set_local_position({float(last) * 2.f, 0.f, 5.f});
        fixed_update(dt);
        expect(query_scene()->shape_pose_updates_for_test() == su_before + 1u,
               "mask_boundary: moving last child updates strictly 1 PhysX shape");
        auto hit_new = query_scene()->raycast({float(last) * 2.f, 12.f, 5.f}, {0.f, -1.f, 0.f}, 4.f);
        auto hit_old = query_scene()->raycast({float(last) * 2.f, 12.f, 0.f}, {0.f, -1.f, 0.f}, 4.f);
        expect(hit_new.has_value() && hit_new->collider == boxes[last]->creation,
               "mask_boundary: last child collider moved to new position");
        expect(!hit_old.has_value(),
               "mask_boundary: last child collider cleared from old position");

        player::destroy_immediate(root);
    }

    // Nested CharacterController lifecycle under a compound Rigidbody: add, move intermediate bone,
    // disable, re-enable, and destroy.
    {
        physics3d::shutdown();
        auto* root = player::create_game_object("NestedCCRoot");
        root->transform()->set_position({0.f, 10.f, 0.f});
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.kinematic = true;

        auto* bone = player::create_game_object("NestedCCBone");
        player::set_parent(bone->transform(), root->transform(), false);
        bone->transform()->set_local_position({2.f, 0.f, 0.f});
        auto* bone_box = component<BoxCollider>(bone);
        bone_box->size = {1.f, 1.f, 1.f};

        // Prime SubtreeCache with has_nested_rb_or_cc = false.
        fixed_update(dt);
        auto h_bone0 = query_scene()->raycast({2.f, 12.f, 0.f}, {0.f, -1.f, 0.f}, 4.f);
        expect(h_bone0.has_value() && h_bone0->collider == bone_box->creation,
               "nested_cc: initial bone box synced");

        // Dynamically add a CharacterController under bone: must disable fast direct shortcut.
        auto* cc_go = player::create_game_object("NestedCCChild");
        player::set_parent(cc_go->transform(), bone->transform(), false);
        cc_go->transform()->set_local_position({0.f, 0.f, 4.f});
        auto* cc = component<CharacterController>(cc_go);
        cc->shape.radius = 0.5f;
        cc->shape.height = 2.f;
        fixed_update(dt);
        auto h_cc0 = query_scene()->raycast({2.f, 13.f, 4.f}, {0.f, -1.f, 0.f}, 5.f);
        expect(h_cc0.has_value() && h_cc0->collider == cc->creation,
               "nested_cc: dynamically added nested CharacterController synced");

        // Move intermediate bone: CharacterController must move with it.
        bone->transform()->set_local_position({6.f, 0.f, 0.f});
        fixed_update(dt);
        auto h_cc1 = query_scene()->raycast({6.f, 13.f, 4.f}, {0.f, -1.f, 0.f}, 5.f);
        auto h_cc1_old = query_scene()->raycast({2.f, 13.f, 4.f}, {0.f, -1.f, 0.f}, 5.f);
        expect(h_cc1.has_value() && h_cc1->collider == cc->creation,
               "nested_cc: moving intermediate bone moves nested CharacterController");
        expect(!h_cc1_old.has_value(),
               "nested_cc: old CharacterController position cleared");

        // Disable and re-enable CharacterController.
        player::set_behaviour_enabled(cc, false);
        fixed_update(dt);
        expect(!query_scene()->raycast({6.f, 13.f, 4.f}, {0.f, -1.f, 0.f}, 5.f).has_value(),
               "nested_cc: disabling CharacterController removes controller from scene");
        player::set_behaviour_enabled(cc, true);
        fixed_update(dt);
        auto h_cc2 = query_scene()->raycast({6.f, 13.f, 4.f}, {0.f, -1.f, 0.f}, 5.f);
        expect(h_cc2.has_value() && h_cc2->collider == cc->creation,
               "nested_cc: re-enabling CharacterController restores controller");

        // Destroy CharacterController and verify parent compound continues syncing cleanly.
        player::destroy_immediate(cc_go);
        bone->transform()->set_local_position({10.f, 0.f, 0.f});
        fixed_update(dt);
        expect(!query_scene()->raycast({6.f, 13.f, 4.f}, {0.f, -1.f, 0.f}, 5.f).has_value(),
               "nested_cc: destroying CharacterController removes controller");
        auto h_bone1 = query_scene()->raycast({10.f, 12.f, 0.f}, {0.f, -1.f, 0.f}, 4.f);
        expect(h_bone1.has_value() && h_bone1->collider == bone_box->creation,
               "nested_cc: parent compound continues syncing cleanly after controller destroy");

        player::destroy_immediate(root);
    }

    // Verify 2-step write_back suppression vs inter-step script Transform edit.
    {
        physics3d::shutdown();
        auto* go = player::create_game_object("WriteBackSuppressBody");
        go->transform()->set_position({0.f, 20.f, 0.f});
        auto* rb = component<Rigidbody>(go);
        rb->dynamics.use_gravity = true;
        auto* box = component<BoxCollider>(go);
        box->size = {1.f, 1.f, 1.f};

        // Step 1: body falls and write_back updates Transform under Physics3DDirtySuppressGuard.
        fixed_update(dt);
        const float y1 = go->transform()->position().y;
        expect(y1 < 20.f, "wb_suppress: body fell on step 1");
        expect(!go->transform()->physics3d_dirty(), "wb_suppress: write_back did not mark Transform dirty");

        // Step 2: with no script edits, dirty_syncs/dirty_visits stay 0 (no self-dirty round-trip).
        reset_sync_stats_for_test();
        const uint64_t gen_before_step2 = Transform::physics3d_change_generation.load(std::memory_order_relaxed);
        fixed_update(dt);
        const auto stats2 = sync_stats_for_test();
        const float y2 = go->transform()->position().y;
        expect(y2 < y1, "wb_suppress: body continued falling on step 2");
        expect(stats2.dirty_syncs == 0 && stats2.dirty_visits == 0,
               "wb_suppress: step 2 skipped dirty transform sync after step 1 write_back");
        expect(Transform::physics3d_change_generation.load(std::memory_order_relaxed) == gen_before_step2,
               "wb_suppress: step 2 write_back did not bump physics3d_change_generation");

        // Inter-step script edit: must mark Transform dirty and immediately teleport body on step 3.
        go->transform()->set_position({12.f, 50.f, 0.f});
        expect(go->transform()->physics3d_dirty(), "wb_suppress: inter-step script edit marks Transform dirty");
        reset_sync_stats_for_test();
        fixed_update(dt);
        const auto stats3 = sync_stats_for_test();
        const Vector3 p3 = go->transform()->position();
        expect(stats3.dirty_syncs > 0, "wb_suppress: step 3 synced inter-step script edit");
        expect(std::abs(p3.x - 12.f) < 1e-4f && p3.y > 49.f && p3.y < 50.f,
               "wb_suppress: step 3 simulated from script-edited position");

        go->set_active_self(false);
    }

    // Changing an ancestor from nonuniform to uniform scale on a rotated compound Rigidbody must
    // still compare the previous sheared basis and update the child collider's body-local pose
    // in place even when canonical relative_poses matches across the transition.
    // Concrete geometry: 45-deg Z-rotated root with child box at local (1, 0, 0); ancestor scale
    // (2, 1, 1) -> (1.5, 1.5, 1.5) moves body-local center from (1.5, -0.5, 0) to (1.5, 0, 0)
    // (world center from (sqrt(2), sqrt(2)/2, 0) to (1.5*sqrt(2)/2, 1.5*sqrt(2)/2, 0)).
    for (bool kinematic : {true, false}) {
        physics3d::shutdown();
        auto* anc = player::create_game_object("NonUniformToUniformAnc");
        anc->transform()->local_scale = {2.f, 1.f, 1.f};
        anc->transform()->mark_transform_changed();

        auto* root = player::create_game_object("NonUniformToUniformRoot");
        player::set_parent(root->transform(), anc->transform(), false);
        root->transform()->set_local_rotation({0.f, 0.f, 0.38268343f, 0.92387953f});  // 45 deg Z
        auto* rb = component<Rigidbody>(root);
        rb->dynamics.kinematic = kinematic;
        rb->dynamics.use_gravity = false;

        auto* child = player::create_game_object("NonUniformToUniformChild");
        player::set_parent(child->transform(), root->transform(), false);
        child->transform()->set_local_position({1.f, 0.f, 0.f});
        auto* box = component<BoxCollider>(child);
        box->size = {0.2f, 0.2f, 0.2f};

        const Vector3 old_world{1.41421356f, 0.70710678f, 0.f};
        const Vector3 new_world{1.06066017f, 1.06066017f, 0.f};

        fixed_update(dt);
        auto h_init_old = query_scene()->raycast({old_world.x, old_world.y, 2.f}, {0.f, 0.f, -1.f}, 4.f);
        auto h_init_new = query_scene()->raycast({new_world.x, new_world.y, 2.f}, {0.f, 0.f, -1.f}, 4.f);
        expect(h_init_old.has_value() && h_init_old->collider == box->creation,
               "nonuniform_to_uniform: initial sheared child box hit at (sqrt(2), sqrt(2)/2, 0)");
        expect(!h_init_new.has_value(),
               "nonuniform_to_uniform: unsheared target position initially clear");

        // Transition ancestor from nonuniform (2, 1, 1) to uniform (1.5, 1.5, 1.5):
        // canonical relative_poses remains (1.5, 0, 0), so basis comparison must detect the
        // sheared -> unsheared basis transition and move the child shape in place.
        anc->transform()->local_scale = {1.5f, 1.5f, 1.5f};
        anc->transform()->mark_transform_changed();
        fixed_update(dt);
        auto h_after_new = query_scene()->raycast({new_world.x, new_world.y, 2.f}, {0.f, 0.f, -1.f}, 4.f);
        auto h_after_old = query_scene()->raycast({old_world.x, old_world.y, 2.f}, {0.f, 0.f, -1.f}, 4.f);
        expect(h_after_new.has_value() && h_after_new->collider == box->creation,
               "nonuniform_to_uniform: child box moves to unsheared position after (2,1,1)->(1.5,1.5,1.5)");
        expect(!h_after_old.has_value(),
               "nonuniform_to_uniform: stale sheared child box position cleared after transition");

        player::destroy_immediate(anc);
    }
    physics3d::shutdown();
    return summary("physics3d_rigidbody");
}
