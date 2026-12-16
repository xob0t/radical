// A tiny synthetic SerializedFile with embedded type trees, no installed game or schema needed.
#include <fstream>
#include <vector>

#include "assets/assets.h"
#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_assert.h"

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
    void node(int level, const char* type, const char* name, int size) {
        put(nodes, 1u | (uint32_t(level) << 16));
        for (auto s : {type, name}) {
            put(nodes, uint32_t(strings.size()));
            strings.append(s).push_back(0);
        }
        put(nodes, size);
        put(nodes, uint32_t(nodes.size() / 24));
        put(nodes, 0);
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
    Type manager(55, "PhysicsManager");
    manager.vec("m_Gravity");
    manager.array("m_LayerCollisionMatrix");
    manager.node(3, "unsigned int", "data", 4);
    Bytes settings;
    put(settings, Vector3{1, -15, 2});
    put(settings, 32);
    for (int i = 0; i < 32; ++i) put(settings, i == 8 ? ~(1u << 31) : ~0u);
    write_file(dir / "globalgamemanagers", {manager}, {{0, settings}});

    Type go(1, "GameObject"), transform(4, "Transform"), box(65, "BoxCollider"), cc(143, "CharacterController");
    go.array("m_Component");
    go.node(3, "ComponentPair", "data", 12);
    go.reference(4, "component");
    go.node(1, "unsigned int", "m_Layer", 4);
    auto object = [](int first, int layer) {
        Bytes data;
        put(data, 2);
        data += ref(first) + ref(first + 1);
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
    box.vec("m_Size");
    box.vec("m_Center");
    Bytes floor = ref(1) + char(1);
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
    write_file(dir / "level0", {go, transform, box, cc, rb},
               {{0, object(2, 7)}, {1, floor_t}, {2, floor}, {0, object(5, 31)}, {1, player_t}, {3, controller},
                {0, object(8, 0)}, {1, body_t}, {4, body}});
}

void exercise(CharacterController* c, BoxCollider* box) {
    using Get = float (*)(Il2CppObject*);
    using GetVec = void (*)(Il2CppObject*, Vector3*);
    auto height = test_icall<Get>("UnityEngine.CharacterController::get_height()");
    auto radius = test_icall<Get>("UnityEngine.CharacterController::get_radius()");
    auto center = test_icall<GetVec>("UnityEngine.CharacterController::get_center_Injected(UnityEngine.Vector3&)");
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
    expect(!grounded(self) && drop() == 4 && grounded(self) && flags(self) == 4, "Move lands and reports Below");
    expect_near(t->position().y, 0.05, 0.003, "world-space feet preserve skin clearance and offset center");
    expect(slide({1, -0.2f, 0}) == 4 && grounded(self), "move along floor stays grounded");
    expect_near(t->position().x, 1, 0.001, "world motion under scaled parent");
    fixed_update(0.02f);
    expect(grounded(self), "fixed tick preserves last Move");
    expect(slide({0, 1, 0}) == 0 && !grounded(self), "jump clears last-move flags");
    set_height(self, 1.5f);
    v = {0, 0.5f, 0};
    set_center(self, &v);
    expect(slide({0, -2, 0}) == 4, "resized controller lands");
    expect_near(t->position().y, 0.3, 0.003, "new center and height affect the sweep");
    set_height(self, 2.4f);
    v.y = 1.2f;
    set_center(self, &v);
    box->game_object->layer = 8;
    expect(drop() == 0 && t->position().y < -3, "box matrix row rejects controller layer 31");
    box->game_object->layer = 7;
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
    box->is_trigger = true;
    expect(drop() == 0, "trigger is not solid");
    box->is_trigger = false;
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
    retire_object(c);
    fixed_update(0.02f);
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
    auto* clone = fast_object_cast<CharacterController>(player::instantiate(c));
    expect(clone && clone != c && clone->shape.radius == 0.27f && clone->collision_flags == 0,
           "Instantiate copies dimensions and starts without contacts");
}

}  // namespace

int main() {
    TempDir tmp("physics3d_player_");
    make_scene(tmp.path());
    if (!assets::open(tmp.string(), "")) return 1;
    auto* level = assets::db().file("level0");
    if (!level) return 1;
    auto* box = fast_object_cast<BoxCollider>(assets::load(assets::db().find(level, 3)));
    auto* c = fast_object_cast<CharacterController>(assets::load(assets::db().find(level, 6)));
    expect(box && c && box->game_object && c->game_object && box->game_object->transform() && c->game_object->transform(),
           "serialized colliders and transforms attach to their GameObjects");
    if (!g_failures) exercise(c, box);
    auto* rb = fast_object_cast<Rigidbody>(assets::load(assets::db().find(level, 9)));
    expect(rb && rb->transform() && rb->transform()->position().y == 8 && rb->dynamics.mass == 5 &&
           rb->dynamics.drag == 0.2f && rb->dynamics.angular_drag == 0.3f && !rb->dynamics.use_gravity &&
           rb->dynamics.kinematic && rb->interpolation == 2 && rb->dynamics.constraints == 112 &&
           rb->dynamics.collision_mode == 3, "serialized Rigidbody and attached Transform");
    creation();
    physics3d::shutdown();
    return summary("physics3d_player");
}
