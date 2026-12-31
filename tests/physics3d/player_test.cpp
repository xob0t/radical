// A tiny synthetic SerializedFile with embedded type trees, no installed game or schema needed.
#include <fstream>
#include <limits>
#include <vector>

#include "assets/assets.h"
#include "bindings/box_collider.h"
#include "physics3d/character_joint.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "test_assert.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::physics3d;
using namespace radical::test;

namespace {

using Bytes = std::string;
template <class T>
void put(Bytes& bytes, T value) {
    bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));  // little-endian PC
}

struct Type {
    int id;
    Bytes nodes, strings;

    Type(int id, const char* name) : id(id) { node(0, name, "Base", -1); }
    void node(int level, const char* type, const char* name, int size, uint32_t flags = 0) {
        put(nodes, 1u | (uint32_t(level) << 16));
        for (auto s : {type, name}) {
            put(nodes, uint32_t(strings.size()));
            strings.append(s).push_back(0);
        }
        put(nodes, size);
        put(nodes, uint32_t(nodes.size() / 24));
        put(nodes, flags);
    }
    void vec(const char* name) {
        node(1, "Vector3f", name, 12);
        for (auto axis : {"x", "y", "z"}) node(2, "float", axis, 4);
    }
    void reference(int level, const char* name) {
        node(level, "PPtr<Object>", name, 12);
        node(level + 1, "int", "m_FileID", 4);
        node(level + 1, "SInt64", "m_PathID", 8);
    }
    void array(const char* name) {
        node(1, "vector", name, -1);
        node(2, "Array", "Array", -1);
        node(3, "int", "size", 4);
    }
};

struct Item {
    int type;
    Bytes data;
};

void write_file(const std::filesystem::path& path, const std::vector<Type>& types, const std::vector<Item>& items) {
    Bytes meta = "2020.3.22f1";
    meta.push_back(0);
    put(meta, 5);
    meta.push_back(1);
    put(meta, uint32_t(types.size()));
    for (auto& type : types) {
        put(meta, type.id);
        meta.push_back(0);
        put(meta, int16_t(-1));
        meta.append(16, 0);
        put(meta, uint32_t(type.nodes.size() / 24));
        put(meta, uint32_t(type.strings.size()));
        meta += type.nodes + type.strings;
    }
    put(meta, uint32_t(items.size()));
    Bytes data;
    int64_t pid = 0;
    for (auto& item : items) {
        while (meta.size() % 4) meta.push_back(0);
        put(meta, ++pid);
        put(meta, uint32_t(data.size()));
        put(meta, uint32_t(item.data.size()));
        put(meta, item.type);
        data += item.data;
    }
    meta.append(9, 0);  // scripts, externals, user info
    const uint32_t offset = (20 + uint32_t(meta.size()) + 15) & ~15u;
    Bytes file;
    for (uint32_t v : {uint32_t(meta.size()), offset + uint32_t(data.size()), 17u, offset, 0u})
        put(file, __builtin_bswap32(v));
    file += meta;
    file.resize(offset);
    file += data;
    std::ofstream(path, std::ios::binary).write(file.data(), file.size());
}

Bytes ref(int64_t pid) {
    Bytes data(4, 0);
    put(data, pid);
    return data;
}

void make_scene(const std::filesystem::path& dir) {
    Type material(134, "PhysicMaterial");
    for (auto name : {"dynamicFriction", "staticFriction", "bounciness"}) material.node(1, "float", name, 4);
    for (auto name : {"frictionCombine", "bounceCombine"}) material.node(1, "int", name, 4);
    Bytes project_material, override_material;
    for (float value : {0.1f, 0.3f, 0.5f}) put(project_material, value);
    put(project_material, 2);  // Multiply
    put(project_material, 0);  // Average
    for (float value : {0.2f, 0.9f, 0.75f}) put(override_material, value);
    put(override_material, 1);  // Minimum
    put(override_material, 3);  // Maximum
    const float inf = std::numeric_limits<float>::infinity();
    auto grip = [](float dynamic, float stat) {
        Bytes bytes;
        for (float value : {dynamic, stat, 0.f}) put(bytes, value);
        put(bytes, 3);  // Maximum friction
        put(bytes, 1);  // Minimum bounce
        return bytes;
    };
    Type manager(55, "PhysicsManager");
    manager.node(1, "float", "m_DefaultContactOffset", 4);
    manager.node(1, "float", "m_BounceThreshold", 4);
    manager.node(1, "float", "m_DefaultMaxDepenetrationVelocity", 4);
    manager.node(1, "float", "m_DefaultMaxAngularSpeed", 4);
    manager.node(1, "float", "m_SleepThreshold", 4);
    manager.node(1, "int", "m_DefaultSolverIterations", 4);
    manager.node(1, "int", "m_DefaultSolverVelocityIterations", 4);
    manager.vec("m_Gravity");
    manager.array("m_LayerCollisionMatrix");
    manager.node(3, "unsigned int", "data", 4);
    manager.node(1, "bool", "m_QueriesHitBackfaces", 1);
    manager.node(1, "bool", "m_QueriesHitTriggers", 1);
    manager.node(1, "bool", "m_EnableAdaptiveForce", 1);
    manager.node(1, "bool", "m_AutoSyncTransforms", 1);
    manager.node(1, "int", "m_ContactsGeneration", 4);
    manager.node(1, "int", "m_FrictionType", 4);
    manager.node(1, "bool", "m_EnableEnhancedDeterminism", 1, 0x4000);
    manager.node(1, "int", "m_SolverType", 4);
    manager.reference(1, "m_DefaultMaterial");
    Bytes settings;
    put(settings, 0.0125f);
    put(settings, 1.25f);
    put(settings, 3.5f);
    put(settings, 50.0f);
    put(settings, 0.015f);
    put(settings, 11);
    put(settings, 4);
    put(settings, Vector3{1, -15, 2});
    put(settings, 32);
    for (int i = 0; i < 32; ++i) put(settings, i == 8 ? ~(1u << 31) : ~0u);
    settings += char(1);  // m_QueriesHitBackfaces
    settings += char(0);  // m_QueriesHitTriggers
    settings += char(1);  // m_EnableAdaptiveForce
    settings += char(1);  // m_AutoSyncTransforms
    put(settings, 0);     // m_ContactsGeneration = Legacy SAT
    put(settings, 2);     // m_FrictionType = TwoDirectional
    settings += Bytes{1, 0, 0, 0};  // m_EnableEnhancedDeterminism + align
    put(settings, 1);     // m_SolverType = TGS
    settings += ref(2);
    write_file(dir / "globalgamemanagers", {manager, material}, {{0, settings}, {1, project_material}});

    Type legacy_mesh(64, "MeshCollider");
    legacy_mesh.node(1, "bool", "m_Enabled", 1);
    Bytes legacy_mesh_data;
    legacy_mesh_data += char(1);
    write_file(dir / "level1", {legacy_mesh}, {{0, legacy_mesh_data}});

    Type go(1, "GameObject"), transform(4, "Transform"), box(65, "BoxCollider"), cc(143, "CharacterController");
    go.array("m_Component");
    go.node(3, "ComponentPair", "data", 12);
    go.reference(4, "component");
    go.node(1, "unsigned int", "m_Layer", 4);
    auto object = [](int first, int layer, int extra = 0) {
        Bytes data;
        put(data, extra ? 3 : 2);
        data += ref(first) + ref(first + 1);
        if (extra) data += ref(extra);
        put(data, layer);
        return data;
    };
    transform.reference(1, "m_GameObject");
    transform.vec("m_LocalPosition");
    Bytes floor_t = ref(1), player_t = ref(4);
    put(floor_t, Vector3{0, 0, 0});
    put(player_t, Vector3{0, 4, 0});
    for (auto* type : {&box, &cc}) {
        type->reference(1, "m_GameObject");
        type->node(1, "bool", "m_Enabled", 1);
    }
    box.reference(1, "m_Material");
    box.vec("m_Size");
    box.vec("m_Center");
    Bytes floor = ref(1) + char(1) + ref(20);
    put(floor, Vector3{12, 1, 8});
    put(floor, Vector3{0, -0.5f, 0});
    for (auto field : {"m_Height", "m_Radius", "m_SlopeLimit", "m_StepOffset", "m_SkinWidth", "m_MinMoveDistance"})
        cc.node(1, "float", field, 4);
    cc.vec("m_Center");
    Bytes controller = ref(4) + char(1);
    for (float value : {2.4f, 0.35f, 60.f, 0.2f, 0.05f, 0.001f}) put(controller, value);
    put(controller, Vector3{0, 1.2f, 0});
    Type rb(54, "Rigidbody");
    rb.reference(1, "m_GameObject");
    for (auto field : {"m_Mass", "m_Drag", "m_AngularDrag"}) rb.node(1, "float", field, 4);
    for (auto field : {"m_UseGravity", "m_IsKinematic"}) rb.node(1, "bool", field, 1);
    rb.node(1, "UInt8", "m_Interpolate", 1);
    rb.node(1, "int", "m_Constraints", 4);
    rb.node(1, "int", "m_CollisionDetection", 4);
    Bytes body = ref(7), body_t = ref(7);
    put(body_t, Vector3{0, 8, 0});
    for (float v : {5.f, 0.2f, 0.3f}) put(body, v);
    body += Bytes{0, 1, 2};
    put(body, 112);
    put(body, 3);
    Type capsule(136, "CapsuleCollider");
    capsule.reference(1, "m_GameObject");
    capsule.reference(1, "m_Material");
    capsule.node(1, "bool", "m_IsTrigger", 1);
    capsule.node(1, "bool", "m_Enabled", 1, 0x4000);  // align the following float to four bytes
    capsule.node(1, "float", "m_Radius", 4);
    capsule.node(1, "float", "m_Height", 4);
    capsule.node(1, "int", "m_Direction", 4);
    capsule.vec("m_Center");
    Bytes cap = ref(10) + ref(20) + Bytes{1, 0, 0, 0}, cap_t = ref(10);
    put(cap_t, Vector3{10, 0, 0});
    put(cap, 0.25f);
    put(cap, 3.f);
    put(cap, 2);
    put(cap, Vector3{1, 2, 3});
    Type sphere(135, "SphereCollider");
    sphere.reference(1, "m_GameObject");
    sphere.reference(1, "m_Material");
    sphere.node(1, "bool", "m_IsTrigger", 1);
    sphere.node(1, "bool", "m_Enabled", 1, 0x4000);
    sphere.node(1, "float", "m_Radius", 4);
    sphere.vec("m_Center");
    Bytes ball = ref(13) + ref(0) + Bytes{1, 0, 0, 0}, ball_t = ref(13);
    put(ball_t, Vector3{20, 0, 0});
    put(ball, 0.75f);
    put(ball, Vector3{1, 2, 3});
    Type joint(144, "CharacterJoint");
    joint.reference(1, "m_GameObject");
    joint.reference(1, "m_ConnectedBody");
    joint.vec("m_Anchor");
    joint.vec("m_Axis");
    joint.node(1, "bool", "m_AutoConfigureConnectedAnchor", 1, 0x4000);
    joint.vec("m_ConnectedAnchor");
    joint.vec("m_SwingAxis");
    joint.node(1, "SoftJointLimit", "m_LowTwistLimit", 12);
    for (auto field : {"limit", "bounciness", "contactDistance"}) joint.node(2, "float", field, 4);
    joint.node(1, "bool", "m_EnableCollision", 1);
    Bytes j = ref(16) + ref(9), joint_t = ref(16);
    put(joint_t, Vector3{0, 6, 0});
    put(j, Vector3{0, 1, 0});
    put(j, Vector3{0, 0, 1});
    j += Bytes(4, 0);
    put(j, Vector3{0, -1, 0});
    put(j, Vector3{1, 0, 0});
    for (float v : {-35.f, 0.2f, 2.f}) put(j, v);
    j += char(1);
    Type force(75, "ConstantForce");
    force.reference(1, "m_GameObject");
    force.node(1, "UInt8", "m_Enabled", 1, 0x4000);
    for (auto field : {"m_Force", "m_RelativeForce", "m_Torque", "m_RelativeTorque"}) force.vec(field);
    Bytes f = ref(7) + Bytes(4, 0);
    for (float v : {1.f, 2.f, 3.f, 4.f}) put(f, Vector3{v, -v, 2 * v});
    Type mesh(64, "MeshCollider");
    mesh.reference(1, "m_Material");
    mesh.node(1, "int", "m_CookingOptions", 4);
    Bytes mesh_data = ref(20);
    put(mesh_data, int32_t(30));
    write_file(dir / "level0", {go, transform, box, cc, rb, capsule, sphere, joint, force, material, mesh},
               {{0, object(2, 7)}, {1, floor_t}, {2, floor}, {0, object(5, 31)}, {1, player_t}, {3, controller},
                {0, object(8, 0, 19)}, {1, body_t}, {4, body}, {0, object(11, 3)}, {1, cap_t}, {5, cap},
                {0, object(14, 3)}, {1, ball_t}, {6, ball},
                {0, object(17, 0)}, {1, joint_t}, {7, j}, {8, f}, {9, override_material}, {10, mesh_data},
                {9, grip(inf, inf)}, {9, grip(0.2f, inf)}, {9, grip(-inf, std::numeric_limits<float>::quiet_NaN())}});
}

void material_response(const Surface& authored, serialize::SerializedFile* level) {
    auto rebound = [&](float x, std::optional<Surface> material) {
        auto* ground = player::create_game_object("Ground");
        ground->transform()->set_position({x, -0.5f, 0});
        auto* box = new BoxCollider();
        if (material) {
            auto* pm = new PhysicsMaterial();
            pm->surface = *material;
            box->material_id = pm->instance_id;
        }
        ground->add_component(box);
        auto* go = player::create_game_object("Ball");
        go->transform()->set_position({x, 0.5f, 0});
        go->add_component(new SphereCollider());
        auto* rb = new Rigidbody();
        rb->dynamics.use_gravity = false;
        rb->velocity.linear.y = -4;
        go->add_component(rb);
        fixed_update(0.02f);
        return rb->velocity.linear.y;
    };
    expect_near(rebound(80, {}), 2.f, 0.001f, "unassigned colliders use the project material for contact");
    expect_near(rebound(90, authored), 3.f, 0.001f, "explicit material overrides the project default");
    const float max = std::numeric_limits<float>::max();
    auto grip = load_surface(level, {0, 22});
    expect(grip == Surface{max, max, 0, Combine::Maximum, Combine::Minimum},
           "infinite friction preserves the material and its combine modes");
    expect_near(rebound(95, grip), 0.f, 0.001f, "minimum bounce still overrides a bouncy default");
    expect(load_surface(level, {0, 23}) == Surface{max, 0.2f, 0, Combine::Maximum, Combine::Minimum},
           "an infinite static coefficient leaves finite dynamic friction intact");
    expect(load_surface(level, {0, 24}) == Surface{0, 0, 0, Combine::Maximum, Combine::Minimum},
           "negative infinity and NaN friction clamp to zero independently");
}

void exercise(CharacterController* c, BoxCollider* box) {
    using Get = float (*)(Il2CppObject*);
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    auto height = test_icall<Get>("UnityEngine.CharacterController::get_height()");
    auto radius = test_icall<Get>("UnityEngine.CharacterController::get_radius()");
    auto center = test_icall<GetVec>("UnityEngine.CharacterController::get_center_Injected(UnityEngine.Vector3&)");
    auto velocity = test_icall<GetVec>("UnityEngine.CharacterController::get_velocity_Injected(UnityEngine.Vector3&)");
    auto set_height = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.CharacterController::set_height(System.Single)");
    auto set_radius = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.CharacterController::set_radius(System.Single)");
    auto set_center = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.CharacterController::set_center_Injected(UnityEngine.Vector3&)");
    auto gravity = test_icall<void (*)(Vector3*)>("UnityEngine.Physics::get_gravity_Injected(UnityEngine.Vector3&)");
    auto set_gravity = test_icall<void (*)(const Vector3*)>("UnityEngine.Physics::set_gravity_Injected(UnityEngine.Vector3&)");
    auto enabled = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Collider::set_enabled(System.Boolean)");
    auto size = test_icall<GetVec>("UnityEngine.BoxCollider::get_size_Injected(UnityEngine.Vector3&)");
    auto resize = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.BoxCollider::set_size_Injected(UnityEngine.Vector3&)");
    auto grounded = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CharacterController::get_isGrounded()");
    auto flags = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.CharacterController::get_collisionFlags()");
    auto move_icall = test_icall<int32_t (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.CharacterController::Move_Injected(UnityEngine.Vector3&)");
    auto ignore = test_icall<void (*)(int32_t, int32_t, bool)>(
        "UnityEngine.Physics::IgnoreLayerCollision(System.Int32,System.Int32,System.Boolean)");
    auto set_trigger = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Collider::set_isTrigger(System.Boolean)");
    if (g_failures) return;

    // m_CachedPtr is at offset zero before managed::init.
    intptr_t controller_ptr = intptr_t(c), box_ptr = intptr_t(box);
    auto* self = reinterpret_cast<Il2CppObject*>(&controller_ptr);
    auto* floor = reinterpret_cast<Il2CppObject*>(&box_ptr);
    Vector3 v{};
    center(self, &v);
    expect(height(self) == 2.4f && radius(self) == 0.35f && v.y == 1.2f, "direct controller properties");
    expect(c->shape.step_offset == 0.2f && c->shape.slope_limit == 60 && c->shape.min_move_distance == 0.001f,
           "serialized step, slope and minimum distance");
    size(floor, &v);
    expect(v.x == 12 && v.z == 8 && box->center.y == -0.5f, "serialized box dimensions");
    gravity(&v);
    expect(v.x == 1 && v.y == -15 && v.z == 2, "project gravity");
    expect(!settings().queries_hit_triggers, "project query trigger setting");
    v.y = -11;
    set_gravity(&v);
    v = {};
    gravity(&v);
    expect(v.y == -11, "gravity setter");

    auto* t = c->game_object->transform();
    auto* parent = player::create_game_object("Parent")->transform();
    parent->local_scale = {2, 1, 2};
    parent->set_position({4, 2, 3});
    t->set_parent(parent, true);
    auto slide = [&](Vector3 delta) { return move_icall(self, &delta); };
    auto drop = [&] {
        t->set_position({0, 4, 0});
        return slide({0, -8, 0});
    };
    fixed_update(0.02f);
    const float saved_dt = player::state.delta_time;
    player::state.delta_time = 0.25f;
    velocity(self, &v);
    expect(v.x == 0 && v.y == 0 && v.z == 0, "controller starts at rest");
    expect(!grounded(self) && drop() == 4 && grounded(self) && flags(self) == 4, "Move lands and reports Below");
    expect_near(t->position().y, 0.05, 0.003, "world-space feet preserve skin clearance and offset center");
    velocity(self, &v);
    expect_near(v.y, (t->position().y - 4) / 0.25f, 0.001, "velocity uses actual travel after collision");
    expect(slide({1, -0.2f, 0}) == 4 && grounded(self), "move along floor stays grounded");
    expect_near(t->position().x, 1, 0.001, "world motion under scaled parent");
    fixed_update(0.02f);
    velocity(self, &v);
    expect_near(v.x, 4, 0.001, "velocity preserves the last Move in world units across a fixed tick");
    expect_near(v.y, 0, 0.01, "the floor clips downward velocity");
    expect(grounded(self), "fixed tick preserves last Move");
    player::state.delta_time = 0;
    expect(slide({0, 1, 0}) == 0 && !grounded(self), "jump clears last-move flags");
    velocity(self, &v);
    expect_near(v.y, 1, 0.001, "paused Move reports the actual displacement");
    player::state.delta_time = saved_dt;
    const float saved_step = player::state.fixed_step_delta_time;
    player::state.in_fixed_update = true;
    player::state.fixed_step_delta_time = 0.02f;
    slide({0, 0.1f, 0});
    velocity(self, &v);
    expect_near(v.y, 5, 0.001, "Move in FixedUpdate uses the fixed step");
    player::state.fixed_step_delta_time = saved_step;
    player::state.in_fixed_update = false;
    set_height(self, 1.5f);
    v = {0, 0.5f, 0};
    set_center(self, &v);
    expect(slide({0, -2, 0}) == 4, "resized controller lands");
    expect_near(t->position().y, 0.3, 0.003, "new center and height affect the sweep");
    set_height(self, 2.4f);
    v.y = 1.2f;
    set_center(self, &v);
    box->game_object->layer = 8;
    bump_layer_generation();
    expect(drop() == 0 && t->position().y < -3, "box matrix row rejects controller layer 31");
    box->game_object->layer = 7;
    bump_layer_generation();
    ignore(31, 7, true);
    expect(drop() == 0, "runtime ignore pair");
    ignore(7, 31, false);
    expect(drop() == 4, "restore pair in reverse order");
    enabled(floor, false);
    expect(drop() == 0, "disabled box removed");
    enabled(floor, true);
    box->game_object->transform()->set_position({0, 1, 0});
    expect(drop() == 4, "re-enabled box");
    expect_near(t->position().y, 1.05, 0.003, "teleported box is seen before next fixed step");
    set_trigger(floor, true);
    expect(drop() == 0, "trigger is not solid");
    set_trigger(floor, false);
    box->game_object->set_active_self(false);
    expect(drop() == 0, "inactive box");
    box->game_object->set_active_self(true);
    expect(drop() == 4, "reactivation restores collision");
    auto* support = player::create_game_object("Support")->transform();
    box->game_object->transform()->set_parent(support, true);
    support->set_position({0, 2, 0});
    expect(drop() == 4, "moving the parent moves the floor");
    expect_near(t->position().y, 3.05, 0.003, "parent transform invalidates the static actor");
    support->set_position({3, 0, 0});
    support->set_rotation({0, 0, 0.70710678f, 0.70710678f});
    v = {12, 2, 8};
    resize(floor, &v);
    set_radius(self, 0.45f);
    t->set_position({0, 0, 0});
    expect(slide({5, 0, 0}) == 1 && !grounded(self), "rotated floor is a wall and reports Sides");
    expect_near(t->position().x, 1, 0.003, "rotated offset, resized half extents and new radius");
    support->set_position({0, 0, 0});
    support->set_rotation({0, 0, 0, 1});
    expect(drop() == 4, "restored floor");
    enabled(self, false);
    expect(slide({1, 0, 0}) == 0 && !grounded(self) && t->position().x == 0, "disabled controller");
    enabled(self, true);
    retire_object(box);
    expect(drop() == 0, "retired geometry removed on next move");
    auto* obstacle = new CapsuleCollider();
    player::create_game_object("Capsule")->add_component(obstacle);
    obstacle->shape = {{0, -0.5f, 0}, 0.5f, 6, 2};
    expect(drop() == 4 && grounded(self), "controller lands on a static Z capsule");
    expect_near(t->position().y, 0.05, 0.003, "capsule surface preserves controller skin clearance");
    retire_object(obstacle);
    retire_object(c);
    fixed_update(0.02f);
}

void capsule_properties(CapsuleCollider* c) {
    using Get = float (*)(Il2CppObject*);
    using Set = void (*)(Il2CppObject*, float);
    using GetBool = bool (*)(Il2CppObject*);
    using SetBool = void (*)(Il2CppObject*, bool);
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    using SetVec = void (*)(Il2CppObject*, const Vector3*);
    auto height = test_icall<Get>("UnityEngine.CapsuleCollider::get_height()");
    auto radius = test_icall<Get>("UnityEngine.CapsuleCollider::get_radius()");
    auto direction = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.CapsuleCollider::get_direction()");
    auto center = test_icall<GetVec>("UnityEngine.CapsuleCollider::get_center_Injected(UnityEngine.Vector3&)");
    auto set_height = test_icall<Set>("UnityEngine.CapsuleCollider::set_height(System.Single)");
    auto set_radius = test_icall<Set>("UnityEngine.CapsuleCollider::set_radius(System.Single)");
    auto set_direction = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.CapsuleCollider::set_direction(System.Int32)");
    auto set_center = test_icall<SetVec>("UnityEngine.CapsuleCollider::set_center_Injected(UnityEngine.Vector3&)");
    auto enabled = test_icall<GetBool>("UnityEngine.Collider::get_enabled()");
    auto set_enabled = test_icall<SetBool>("UnityEngine.Collider::set_enabled(System.Boolean)");
    auto trigger = test_icall<GetBool>("UnityEngine.Collider::get_isTrigger()");
    auto set_trigger = test_icall<SetBool>("UnityEngine.Collider::set_isTrigger(System.Boolean)");
    auto bounds = test_icall<GetVec>("UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)");
    auto closest = test_icall<void (*)(Il2CppObject*, const Vector3*, Vector3*)>(
        "UnityEngine.Collider::ClosestPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)");
    if (g_failures) return;
    auto* self = reinterpret_cast<Il2CppObject*>(&c);
    Vector3 v{}, b[2]{};
    center(self, &v);
    expect(!enabled(self) && trigger(self) && height(self) == 3 && radius(self) == 0.25f && direction(self) == 2 &&
           v.x == 1 && v.y == 2 && v.z == 3, "serialized capsule properties through managed receivers");
    bounds(self, b);
    expect(b[0].x == 0 && b[1].z == 0, "disabled capsule bounds are empty");
    set_enabled(self, true);
    set_trigger(self, false);
    set_radius(self, 0.5f);
    set_height(self, 4);
    set_direction(self, 0);
    v = {1, 0, 0};
    set_center(self, &v);
    center(self, &v);
    expect(enabled(self) && !trigger(self) && height(self) == 4 && radius(self) == 0.5f && direction(self) == 0 &&
           v.x == 1 && v.y == 0 && v.z == 0, "capsule setters update the authored properties");
    auto* t = c->game_object->transform();
    t->local_scale = {-2, 3, 1};
    t->set_rotation({0, 0, 0.70710678f, 0.70710678f});
    bounds(self, b);
    expect_near(b[0].x, 10, 0.0001, "world centre x");
    expect_near(b[0].y, -2, 0.0001, "signed scale rotates the centre offset");
    expect_near(b[1].x, 1.5, 0.0001, "radius uses larger transverse scale");
    expect_near(b[1].y, 4, 0.0001, "world height follows rotated X");
    Vector3 p{10, 8, 0};
    closest(self, &p, &v);
    expect_near(v.y, 2, 0.0001, "closest point on the end cap");
    p = {10, -1, 0};
    closest(self, &p, &v);
    expect(v.y == -1, "closest point inside a capsule is unchanged");
}

void sphere_properties(SphereCollider* c) {
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    auto radius = test_icall<float (*)(Il2CppObject*)>("UnityEngine.SphereCollider::get_radius()");
    auto set_radius = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.SphereCollider::set_radius(System.Single)");
    auto center = test_icall<GetVec>("UnityEngine.SphereCollider::get_center_Injected(UnityEngine.Vector3&)");
    auto set_center = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.SphereCollider::set_center_Injected(UnityEngine.Vector3&)");
    auto enabled = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Collider::get_enabled()");
    auto trigger = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Collider::get_isTrigger()");
    auto set_enabled = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Collider::set_enabled(System.Boolean)");
    auto set_trigger = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Collider::set_isTrigger(System.Boolean)");
    auto bounds = test_icall<GetVec>("UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)");
    auto closest = test_icall<void (*)(Il2CppObject*, const Vector3*, Vector3*)>(
        "UnityEngine.Collider::ClosestPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)");
    if (g_failures) return;
    auto* self = reinterpret_cast<Il2CppObject*>(&c);
    Vector3 v{}, b[2]{};
    center(self, &v);
    expect(!enabled(self) && trigger(self) && radius(self) == 0.75f && v.x == 1 && v.y == 2 && v.z == 3,
           "serialized sphere properties through managed receivers");
    bounds(self, b);
    expect(b[0].x == 0 && b[1].z == 0, "disabled sphere bounds are empty");
    set_enabled(self, true);
    set_trigger(self, false);
    set_radius(self, 0.5f);
    v = {1, 0, 0};
    set_center(self, &v);
    auto* t = c->game_object->transform();
    t->local_scale = {-4, 2, 1};
    t->set_rotation({0, 0, 0.70710678f, 0.70710678f});
    bounds(self, b);
    expect(enabled(self) && !trigger(self) && radius(self) == 0.5f, "sphere setters preserve local radius");
    expect_near(b[0].x, 20, 0.0001, "sphere centre x");
    expect_near(b[0].y, -4, 0.0001, "sphere centre follows signed scale and rotation");
    for (auto extent : {b[1].x, b[1].y, b[1].z})
        expect_near(extent, 2, 0.0001, "uniform sphere radius uses largest absolute scale");
    Vector3 p{20, -4, 5};
    closest(self, &p, &v);
    expect_near(v.z, 2, 0.0001, "closest point on scaled sphere");
    p.z = 1;
    closest(self, &p, &v);
    expect(v.z == 1, "interior point stays inside sphere");
}

void project_defaults(Rigidbody* loaded) {
    auto offset = test_icall<float (*)()>("UnityEngine.Physics::get_defaultContactOffset()");
    auto bounce = test_icall<float (*)()>("UnityEngine.Physics::get_bounceThreshold()");
    auto cap = test_icall<float (*)()>("UnityEngine.Physics::get_defaultMaxDepenetrationVelocity()");
    auto max_spin = test_icall<float (*)()>("UnityEngine.Physics::get_defaultMaxAngularSpeed()");
    auto sleep_thresh = test_icall<float (*)()>("UnityEngine.Physics::get_sleepThreshold()");
    auto iterations = test_icall<int (*)()>("UnityEngine.Physics::get_defaultSolverIterations()");
    auto velocity_iterations = test_icall<int (*)()>("UnityEngine.Physics::get_defaultSolverVelocityIterations()");
    using SetInt = void (*)(Il2CppObject*, int);
    auto set_iterations = test_icall<SetInt>("UnityEngine.Rigidbody::set_solverIterations(System.Int32)");
    auto set_velocity_iterations = test_icall<SetInt>("UnityEngine.Rigidbody::set_solverVelocityIterations(System.Int32)");
    auto set_cap = test_icall<void (*)(Il2CppObject*, float)>(
        "UnityEngine.Rigidbody::set_maxDepenetrationVelocity(System.Single)");
    auto get_cap = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Rigidbody::get_maxDepenetrationVelocity()");
    if (g_failures) return;
    expect(offset() == 0.0125f && bounce() == 1.25f && cap() == 3.5f && max_spin() == 50.0f &&
           sleep_thresh() == 0.015f && iterations() == 11 && velocity_iterations() == 4,
           "Physics exposes authored project defaults");
    auto inherited = [](Rigidbody* rb) {
        return rb && rb->dynamics.iterations == 11 && rb->dynamics.velocity_iterations == 4 &&
               rb->dynamics.max_depenetration_velocity == 3.5f &&
               rb->dynamics.max_angular_velocity == 50.0f &&
               rb->dynamics.sleep_threshold == 0.015f;
    };
    expect(inherited(loaded), "loaded Rigidbody inherits solver settings");
    static int body_type;
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "Rigidbody"; };
    auto* go = player::create_game_object("Runtime body");
    auto* rb = fast_object_cast<Rigidbody>(player::add_component(go, reinterpret_cast<Il2CppClass*>(&body_type)));
    expect(inherited(rb), "AddComponent inherits solver settings");
    if (!rb) return;
    auto* floor = player::create_game_object("Static box");
    floor->transform()->set_position({100, 0, 0});
    floor->add_component(new BoxCollider());
    go->add_component(new SphereCollider());
    rb->dynamics.use_gravity = false;
    go->transform()->set_position({100, 0.6f, 0});
    fixed_update(0.02f);
    expect_near(go->transform()->position().y, 0.67, 0.001, "project cap limits first-step separation");
    intptr_t ptr = intptr_t(rb);
    auto* self = reinterpret_cast<Il2CppObject*>(&ptr);
    set_cap(self, 2);
    go->transform()->set_position({100, 0.6f, 0});
    rb->velocity = {};
    fixed_update(0.02f);
    expect_near(go->transform()->position().y, 0.64, 0.001, "changing only the body cap updates the actor");
    set_iterations(self, 9);
    set_velocity_iterations(self, 2);
    sync_transforms();
    expect(rb->dynamics.iterations == 9 && rb->dynamics.velocity_iterations == 2 && get_cap(self) == 2,
           "runtime overrides survive actor rebuild");
    expect(inherited(fast_object_cast<Rigidbody>(player::instantiate(rb))),
           "Instantiate starts with project defaults for runtime-only solver properties");
}

void creation() {
    static int component, controller;
    managed::classes.component = reinterpret_cast<Il2CppClass*>(&component);
    auto* type = reinterpret_cast<Il2CppClass*>(&controller);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "CharacterController"; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) { return "UnityEngine"; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass*, Il2CppClass* base, bool) {
        return base == managed::classes.component;
    };
    auto* go = player::create_game_object("Runtime");
    auto* c = fast_object_cast<CharacterController>(player::add_component(go, type));
    expect(c && c->game_object == go && c->shape.height == 2, "AddComponent creates a typed controller");
    if (!c) return;
    c->shape.radius = 0.27f;
    c->collision_flags = 4;
    c->velocity = {3, 4, 5};
    auto* clone = fast_object_cast<CharacterController>(player::instantiate(c));
    expect(clone && clone->velocity.x == 0 && clone->velocity.y == 0 && clone->velocity.z == 0,
           "a controller clone starts at rest");
    expect(clone && clone != c && clone->shape.radius == 0.27f && clone->collision_flags == 0,
           "Instantiate copies dimensions and starts without contacts");

    static int capsule_type;
    type = reinterpret_cast<Il2CppClass*>(&capsule_type);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "CapsuleCollider"; };
    auto* cap = fast_object_cast<CapsuleCollider>(player::add_component(go, type));
    expect(cap && cap->shape.direction == 1 && cap->shape.height == 2 && cap->shape.radius == 0.5f,
           "AddComponent creates a Y capsule");
    if (!cap) return;
    auto* mat_a = new PhysicsMaterial();
    mat_a->surface = settings().default_material;
    auto* mat_b = new PhysicsMaterial();
    mat_b->surface = Surface{};
    cap->shape = {{1, 2, 3}, 0.3f, 4, 2};
    cap->enabled = false;
    cap->is_trigger = true;
    cap->material_id = mat_a->instance_id;
    auto* copy = fast_object_cast<CapsuleCollider>(player::instantiate(cap));
    expect(copy && copy != cap && !copy->enabled && copy->is_trigger && copy->material_id == cap->material_id &&
           copy->shape.direction == 2 &&
           copy->shape.radius == 0.3f && copy->shape.height == 4 && copy->shape.center.z == 3,
           "Instantiate copies authored capsule properties");

    static int sphere_type;
    type = reinterpret_cast<Il2CppClass*>(&sphere_type);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "SphereCollider"; };
    auto* ball = fast_object_cast<SphereCollider>(player::add_component(go, type));
    expect(ball && ball->shape.radius == 0.5f && ball->enabled && !ball->is_trigger, "AddComponent default sphere");
    if (!ball) return;
    ball->shape = {{1, 2, 3}, 0.3f};
    ball->enabled = false;
    ball->is_trigger = true;
    ball->material_id = mat_b->instance_id;
    auto* clone_ball = fast_object_cast<SphereCollider>(player::instantiate(ball));
    expect(clone_ball && clone_ball != ball && !clone_ball->enabled && clone_ball->is_trigger &&
           clone_ball->shape.radius == 0.3f && clone_ball->shape.center.y == 2 && clone_ball->material_id == ball->material_id,
           "Instantiate copies authored sphere properties");

    static int box_type, mesh_type;
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "BoxCollider"; };
    auto* box = fast_object_cast<BoxCollider>(player::add_component(go, reinterpret_cast<Il2CppClass*>(&box_type)));
    if (box) box->material_id = mat_a->instance_id;
    auto* clone_box = fast_object_cast<BoxCollider>(player::instantiate(box));
    expect(clone_box && clone_box->material_id == mat_a->instance_id, "Instantiate copies box material");
    il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "MeshCollider"; };
    auto* mesh = fast_object_cast<MeshCollider>(player::add_component(go, reinterpret_cast<Il2CppClass*>(&mesh_type)));
    expect(mesh && mesh->cooking_options == MeshCollider::kDefaultCookingOptions && mesh->fast_midphase(),
           "runtime AddComponent<MeshCollider> defaults to Unity 2020 cooking options (30)");
    if (mesh) {
        mesh->material_id = mat_a->instance_id;
        mesh->cooking_options = 14;
    }
    auto* clone_mesh = fast_object_cast<MeshCollider>(player::instantiate(mesh));
    expect(clone_mesh && clone_mesh->material_id == mat_a->instance_id, "Instantiate copies mesh material");
    expect(clone_mesh && clone_mesh->cooking_options == 14 && !clone_mesh->fast_midphase(),
           "Instantiate copies all mesh cooking flags");
}

}  // namespace

RADICAL_TEST_MAIN() {
    const auto missing = load_settings();
    expect(!missing.auto_sync_transforms, "missing manager leaves query auto-sync disabled");
    expect(missing.contact_offset == 0.02f && missing.bounce_threshold == 2.0f &&
           missing.body_defaults.iterations == 6 && missing.body_defaults.velocity_iterations == 1 &&
           missing.body_defaults.max_depenetration_velocity == 1e32f &&
           missing.body_defaults.max_angular_velocity == 7.0f &&
           missing.body_defaults.sleep_threshold == 0.005f,
           "missing manager retains prior PhysX and Rigidbody defaults");
    TempDir tmp("physics3d_player_");
    make_scene(tmp.path());
    if (!assets::open(tmp.string(), "")) return 1;
    auto* level = assets::db().file("level0");
    if (!level) return 1;
    auto* box = fast_object_cast<BoxCollider>(assets::load(assets::db().find(level, 3)));
    const Surface authored{0.9f, 0.2f, 0.75f, Combine::Minimum, Combine::Maximum};
    const Surface fallback{0.3f, 0.1f, 0.5f, Combine::Multiply, Combine::Average};
    auto* mesh = fast_object_cast<MeshCollider>(assets::load(assets::db().find(level, 21)));
    expect(mesh && mesh->cooking_options == 30 && mesh->fast_midphase(), "MeshCollider reads m_CookingOptions");
    expect(settings().default_material == fallback, "PhysicsManager default PhysicMaterial pointer");
    expect(settings().auto_sync_transforms, "PhysicsManager enables automatic Transform sync");
    expect(settings().queries_hit_backfaces, "PhysicsManager reads m_QueriesHitBackfaces");
    expect(settings().scene_options.enable_adaptive_force, "PhysicsManager reads m_EnableAdaptiveForce");
    expect(!settings().scene_options.enable_pcm, "PhysicsManager reads m_ContactsGeneration");
    expect(settings().scene_options.friction_type == FrictionType::TwoDirectional, "PhysicsManager reads m_FrictionType");
    expect(settings().scene_options.enable_enhanced_determinism, "PhysicsManager reads m_EnableEnhancedDeterminism");
    expect(settings().scene_options.solver_type == SolverType::TGS, "PhysicsManager reads m_SolverType");
    auto* level1 = assets::db().file("level1");
    auto* legacy_mc = level1 ? fast_object_cast<MeshCollider>(assets::load(assets::db().find(level1, 1))) : nullptr;
    expect(legacy_mc && legacy_mc->cooking_options == 0 && !legacy_mc->fast_midphase(),
           "serialized MeshCollider without m_CookingOptions retains legacy midphase (0)");
    expect(box && physics_material(box->material_id) && physics_material(box->material_id)->surface == authored &&
           mesh && physics_material(mesh->material_id) && physics_material(mesh->material_id)->surface == authored,
           "box and mesh read shared Unity 2020 material properties");
    auto* c = fast_object_cast<CharacterController>(assets::load(assets::db().find(level, 6)));
    expect(box && c && box->game_object && c->game_object && box->game_object->transform() && c->game_object->transform(),
           "serialized colliders and transforms attach to their GameObjects");
    if (!g_failures) exercise(c, box);
    // Load the joint first so resolving m_ConnectedBody must also load its Rigidbody.
    auto* joint = fast_object_cast<CharacterJoint>(assets::load(assets::db().find(level, 18)));
    auto* rb = fast_object_cast<Rigidbody>(assets::load(assets::db().find(level, 9)));
    expect(joint && joint->game_object && joint->game_object->transform() && joint->connected_body() == rb &&
           !joint->auto_anchor && joint->settings.anchor.y == 1 && joint->settings.connected_anchor.y == -1 &&
           joint->settings.axis.z == 1 && joint->settings.swing_axis.x == 1 && joint->settings.low.limit == -35 &&
           joint->settings.low.bounciness == 0.2f && joint->settings.low.contact_distance == 2 &&
           joint->settings.collision, "serialized CharacterJoint, nested limit and connected Rigidbody PPtr");
    expect(rb && rb->transform() && rb->transform()->position().y == 8 && rb->dynamics.mass == 5 &&
           rb->dynamics.drag == 0.2f && rb->dynamics.angular_drag == 0.3f && !rb->dynamics.use_gravity &&
           rb->dynamics.kinematic && rb->interpolation == 2 && rb->dynamics.constraints == 112 &&
           rb->dynamics.collision_mode == 3, "serialized Rigidbody and attached Transform");
    auto* force = fast_object_cast<ConstantForce>(assets::load(assets::db().find(level, 19)));
    expect(force && rb && force->game_object == rb->game_object && force->is_component() &&
           fast_object_cast<Behaviour>(force) && !force->enabled && force->values.force.x == 1 &&
           force->values.relative_force.y == -2 && force->values.torque.z == 6 && force->values.relative_torque.x == 4,
           "serialized ConstantForce, enabled state and all four vectors");
    auto* cap = fast_object_cast<CapsuleCollider>(assets::load(assets::db().find(level, 12)));
    expect(cap && physics_material(cap->material_id) && physics_material(cap->material_id)->surface == authored,
           "capsule reads shared material");
    expect(cap && cap->game_object && cap->game_object->transform(), "serialized capsule attaches to its GameObject");
    if (!g_failures) capsule_properties(cap);
    auto* ball = fast_object_cast<SphereCollider>(assets::load(assets::db().find(level, 15)));
    expect(ball && !ball->material_id, "null material inherits the project default");
    expect(ball && ball->game_object && ball->game_object->transform() && fast_object_cast<Behaviour>(ball) &&
           fast_object_cast<Component>(ball), "serialized sphere attaches as a component and behaviour");
    if (!g_failures) sphere_properties(ball);
    material_response(authored, level);
    creation();
    project_defaults(rb);
    physics3d::shutdown();
    return summary("physics3d_player");
}
