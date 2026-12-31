// Exercise the Unity 2020 injected signatures without loading a managed runtime.
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "render/objects.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::test;

namespace {

struct Ray {
    Vector3 origin, direction;
};

struct Hit {
    Vector3 point, normal;
    uint32_t face;
    float distance;
    Vector2 uv;
    int32_t collider;
};
static_assert(sizeof(Hit) == 44);

BoxCollider* box(float x, int layer) {
    auto* go = player::create_game_object("Box");
    go->transform()->set_position({x, 0, 0});
    go->layer = layer;
    auto* c = new BoxCollider();
    go->add_component(c);
    return c;
}

void collider_index_rebuild() {
    auto resolve = [](uint32_t serial) {
        physics3d::Hit hit{};
        hit.collider = serial;
        return physics3d::collider_instance_id(hit);
    };
    auto* survivor = box(0, 0);
    const auto serial = survivor->creation;
    physics3d::sync_transforms();
    expect(resolve(serial) == survivor->instance_id, "initial collider lookup");
    std::vector<BoxCollider*> extra;
    for (int i = 1; i <= 257; ++i) extra.push_back(box(2.f * i, 0));
    physics3d::sync_transforms();
    bool matched = resolve(serial) == survivor->instance_id;
    for (auto* c : extra) matched &= resolve(c->creation) == c->instance_id;
    expect(matched, "growth preserves every collider serial");
    const auto retired = extra.front()->creation;
    const int32_t id = extra.front()->instance_id;
    for (auto* c : extra) retire_object(c);
    auto* replacement = box(2, 0);
    expect(set_instance_id(replacement, id), "reuse a retired collider instance ID");
    physics3d::sync_transforms();
    expect(!resolve(retired) && resolve(replacement->creation) == id &&
               resolve(serial) == survivor->instance_id, "shrink drops old serials despite ID reuse");
    retire_object(replacement);
    retire_object(survivor);
    physics3d::shutdown();
    expect(!resolve(serial), "shutdown clears collider lookup");
}

void rotated_capsule_bounds() {
    auto bounds = test_icall<void (*)(Il2CppObject*, Vector3*)>(
        "UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)");
    if (!bounds) return;
    auto* go = player::create_game_object("Rotated capsule");
    auto* cap = new physics3d::CapsuleCollider();
    go->add_component(cap);
    cap->shape = {{}, 1, 5, 0};
    // Unity 2020.3: a nearly vertical X-axis capsule, centered away from
    // the origin so the min/max round trip is visible in its bounds.
    go->transform()->set_position({0.0800001994f, -0.998293579f, -2.62000036f});
    go->transform()->set_local_rotation({3.53553405e-5f, 0.707106829f, 3.53553405e-5f, 0.707106829f});
    Vector3 box[2]{};
    bounds(reinterpret_cast<Il2CppObject*>(&cap), box);
    expect(box[0].x == 0.0800001919f && box[0].y == -0.998293638f && box[0].z == -2.62000036f,
           "capsule bounds center follows the rounded world endpoints");
    expect(box[1].x == 1.00000048f && box[1].y == 1.0001502f && box[1].z == 2.50000048f,
           "capsule bounds include the projected root scale and the rotated local axis");
    retire_object(go);
}

void mesh_floor() {
    auto set_mesh = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.MeshCollider::set_sharedMesh(UnityEngine.Mesh)");
    auto convex = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.MeshCollider::get_convex()");
    auto bounds = test_icall<void (*)(Il2CppObject*, Vector3*)>("UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)");
    auto cast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    if (g_failures) return;
    int32_t scene;
    get(&scene);
    auto* go = player::create_game_object("Triangle floor");
    go->layer = 8;
    go->transform()->local_scale = {-2, 1, 1};
    go->transform()->set_position({0, -1, 0});
    auto* floor = new physics3d::MeshCollider();
    go->add_component(floor);
    auto* mesh = new render::Mesh();
    Vector3 vertices[] = {{0, 0, 0}, {0, 0, 4}, {4, 0, 0}, {4, 0, 4}};
    auto upload = [&] {
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(vertices), 4, true);
    };
    upload();
    const uint32_t first[] = {0, 1, 2}, second[] = {1, 0, 2};
    mesh->set_indices(0, 0, first, 3, true, 0);
    mesh->readable = false;
    auto* self = reinterpret_cast<Il2CppObject*>(&floor);
    set_mesh(self, reinterpret_cast<Il2CppObject*>(&mesh));
    expect(!convex(self) && floor->mesh_id == mesh->instance_id, "direct sharedMesh and convex access");
    Vector3 box[2];
    bounds(self, box);
    expect(box[0].x == -4 && box[0].y == -1 && box[1].x == 4, "mesh bounds include the signed scale");
    Hit hit{};
    auto down = [&](float x, float z) {
        const Ray ray{{x, 5, z}, {0, -1, 0}};
        physics3d::sync_transforms();
        return cast(&scene, &ray, 12, &hit, 1 << 8, 1) && hit.collider == floor->instance_id;
    };
    expect(down(-2, 1) && hit.normal.y > 0.99f, "mirrored non-readable mesh keeps the authored face");
    expect(!down(-6, 3), "empty part of the mesh bounds is passable");
    mesh->readable = true;
    mesh->set_submesh_count(2);
    mesh->set_indices(1, 0, second, 3, true, 1);
    expect(down(-6, 3), "second submesh uses its base vertex");
    for (auto& v : vertices) v.y += 1;
    upload();
    expect(down(-6, 3) && std::abs(hit.distance - 5) < 0.001f, "mesh edits replace cooked geometry");
    go->transform()->set_position({0, -3, 0});
    expect(down(-6, 3) && std::abs(hit.distance - 7) < 0.001f, "changed transform replaces static actor");
    auto* walker = player::create_game_object("Walker");
    walker->transform()->set_position({-2, 2, 1});
    auto* cc = new physics3d::CharacterController();
    walker->add_component(cc);
    expect(physics3d::move(cc, {0, -6, 0}) == 4, "controller lands on a mesh triangle");
    set_mesh(self, nullptr);
    expect(!down(-2, 1), "removing sharedMesh removes the triangle");
    retire_object(cc);
    retire_object(floor);
    retire_object(mesh);
    physics3d::shutdown();
}

void convex_mesh() {
    using namespace physics3d;
    auto set_convex = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.MeshCollider::set_convex(System.Boolean)");
    if (g_failures) return;
    auto* mesh = new render::Mesh();
    Vector3 points[] = {{}, {2, 0, 0}, {0, 2, 0}, {0, 0, 2}};
    auto upload = [&] {
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(points), 4, true);
    };
    upload();
    const uint32_t faces[] = {0, 1, 3, 0, 2, 1, 0, 3, 2, 1, 2, 3};
    mesh->set_indices(0, 0, faces, 12, true, 0);
    auto* go = player::create_game_object("Tetrahedron");
    auto* t = go->transform();
    t->local_scale = {-2, 1, 1};
    go->layer = 8;
    auto* c = new MeshCollider();
    go->add_component(c);
    c->mesh_id = mesh->instance_id;
    set_convex(reinterpret_cast<Il2CppObject*>(&c), true);
    constexpr uint32_t layer = 1 << 8;
    auto down = [](float x, float z, QueryMask mask = 1 << 8) {
        sync_transforms();
        return query_scene()->raycast({x, 5, z}, {0, -1, 0}, 10, mask);
    };
    auto hit = down(-1, 0.5f);
    expect(hit && collider_instance_id(*hit) == c->instance_id && std::abs(hit->point.y - 1) < 0.001f,
           "mirrored convex hull keeps its inclined face and collider ID");
    expect(!down(-3, 1) && !down(1, 0.5f) && !down(-1, 0.5f, ~layer), "hull excludes AABB corners and other layers");
    points[2].y = 4;
    upload();
    hit = down(-1, 0.5f);
    expect(hit && std::abs(hit->point.y - 2) < 0.001f, "new vertex data invalidates a cooked hull");
    c->is_trigger = true;
    expect(!down(-1, 0.5f, {layer, 0}) && down(-1, 0.5f, {0, layer}), "convex triggers use trigger masks");
    c->is_trigger = false;
    auto* parent = player::create_game_object("Moving compound");
    parent->transform()->local_scale = {2, 1, 1};
    t->set_parent(parent->transform(), false);
    t->local_scale = {1, 1, 1};
    t->set_rotation({0, 0.38268343f, 0, 0.92387953f});
    hit = down(1.41421356f, 0);
    expect(hit && std::abs(hit->point.y - 2) < 0.001f, "rotated hull under a scaled parent retains shear");
    parent->transform()->local_scale = {1, 1, 1};
    parent->transform()->mark_transform_changed();
    t->local_scale = {-2, 1, 1};
    t->set_rotation({0, 0, 0, 1});
    auto* rb = new Rigidbody();
    rb->dynamics.kinematic = true;
    parent->add_component(rb);
    t->set_local_position({4, 0, 0});
    auto* other = new BoxCollider();
    parent->add_component(other);
    hit = down(3, 0.5f);
    auto sibling = down(0, 0, 1);
    expect(hit && sibling && hit->body == sibling->body && hit->collider == c->creation &&
           sibling->collider == other->creation && !down(-1, 0.5f), "convex child joins a compound without a static copy");
    parent->transform()->set_position({3, 0, 0});
    constexpr float h = 0.70710678f;
    parent->transform()->set_rotation({0, h, 0, h});
    auto moved = down(3.5f, -3);
    expect(hit && moved && hit->body == moved->body && moved->collider == c->creation,
           "rigid translation and rotation reuse the hull and kinematic actor");
    t->local_scale.x = 0;
    t->mark_transform_changed();
    expect(!down(3.5f, -3) && down(3, 0, 1), "a collapsed hull does not remove the sibling shape");
    t->local_scale.x = -2;
    t->mark_transform_changed();
    rb->dynamics.kinematic = false;
    rb->dynamics.use_gravity = false;
    rb->velocity.linear = {2, 0, 0};
    hit = down(3.5f, -3);
    for (int i = 0; i < 25; ++i) fixed_update(0.02f);
    moved = down(4.5f, -3);
    expect(hit && moved && hit->body == moved->body && !down(3.5f, -3), "dynamic hull follows simulation without recooking");
    rb->detect_collisions = false;
    expect(!down(4.5f, -3), "detectCollisions excludes the attached hull");
    retire_object(c);
    retire_object(other);
    retire_object(rb);
    retire_object(mesh);
    shutdown();
}

void exercise() {
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto for_level = test_icall<void (*)(const int32_t*, int32_t*)>(
        "UnityEngine.PhysicsSceneExtensions::GetPhysicsScene_Internal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.PhysicsScene&)");
    auto valid = test_icall<bool (*)(const int32_t*)>(
        "UnityEngine.PhysicsScene::IsValid_Internal_Injected(UnityEngine.PhysicsScene&)");
    auto empty = test_icall<bool (*)(const int32_t*)>(
        "UnityEngine.PhysicsScene::IsEmpty_Internal_Injected(UnityEngine.PhysicsScene&)");
    auto sync = test_icall<void (*)()>("UnityEngine.Physics::SyncTransforms()");
    auto get_auto = test_icall<bool (*)()>("UnityEngine.Physics::get_autoSyncTransforms()");
    auto set_auto = test_icall<void (*)(bool)>("UnityEngine.Physics::set_autoSyncTransforms(System.Boolean)");
    auto bounds = test_icall<void (*)(Il2CppObject*, Vector3*)>("UnityEngine.Collider::get_bounds_Injected(UnityEngine.Bounds&)");
    auto closest = test_icall<void (*)(Il2CppObject*, const Vector3*, Vector3*)>(
        "UnityEngine.Collider::ClosestPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)");
    auto test = test_icall<bool (*)(const int32_t*, const Ray*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_RaycastTest_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto sphere = test_icall<bool (*)(const int32_t*, const Vector3*, float, const Vector3*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Query_SphereCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto sweep_all = test_icall<int32_t (*)(const int32_t*, const Vector3*, float, const Vector3*, Il2CppArray*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_SphereCastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,UnityEngine.RaycastHit[],System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto ray_all = test_icall<Il2CppArray* (*)(const int32_t*, const Ray*, float, int32_t, int32_t)>(
        "UnityEngine.Physics::Internal_RaycastAll_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto overlap = test_icall<Il2CppArray* (*)(const int32_t*, const Vector3*, float, int32_t, int32_t)>(
        "UnityEngine.Physics::OverlapSphere_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (g_failures) return;

    int32_t scene = -1, other = -2, level = 3;
    get(&scene);
    for_level(&level, &other);
    expect(scene == other && valid(&scene) && empty(&scene), "all levels use the default scene");
    const Ray ray{{0, 0, 0}, {2, 0, 0}};
    constexpr int32_t high = INT32_MIN;
    auto* far_box = box(8, 31);
    auto* near_box = box(4, 2);
    near_box->center = {0.5f, 0, 0};
    near_box->size = {2, 2, 2};
    auto* trigger = box(2, 2);
    trigger->is_trigger = true;
    physics3d::settings().layers.fill(0);
    Hit hit{};
    auto set_triggers = test_icall<void (*)(bool)>("UnityEngine.Physics::set_queriesHitTriggers(System.Boolean)");
    auto get_triggers = test_icall<bool (*)()>("UnityEngine.Physics::get_queriesHitTriggers()");
    if (g_failures) return;
    expect(get_triggers() && raycast(&scene, &ray, INFINITY, &hit, -1, 0) && hit.collider == trigger->instance_id,
           "default query includes triggers without a controller or fixed step");
    set_triggers(false);
    expect(!get_triggers() && sphere(&scene, &ray.origin, 0.25f, &ray.direction, 3, &hit, 4, 2) &&
               hit.collider == trigger->instance_id, "Collide overrides queriesHitTriggers");
    expect(raycast(&scene, &ray, INFINITY, &hit, -1, 0) && !empty(&scene),
           "UseGlobal excludes triggers when queriesHitTriggers is false");
    expect(hit.collider == near_box->instance_id && find_object(hit.collider) == near_box,
           "closest hit is a Unity collider instance ID");
    expect(hit.point.x == 3.5f && hit.normal.x == -1 && hit.distance == 3.5f && hit.face == ~0u &&
               hit.uv.x == 0 && hit.uv.y == 0, "primitive hit layout, normalized direction and offset centre");
    expect(test(&scene, &ray, 4, 4, 1) && !test(&scene, &ray, 3, 4, 1) && !test(&scene, &ray, 4, high, 1),
           "boolean ray honors masks and range independently of simulation layers");
    expect(raycast(&scene, &ray, 10, &hit, -5, 1) && hit.collider == far_box->instance_id && hit.distance == 7.5f,
           "default raycast layers skip Ignore Raycast");
    const Hit zero{};
    expect(!raycast(&scene, &ray, 10, &hit, 0, 0) && !std::memcmp(&hit, &zero, sizeof(hit)),
           "empty mask misses and clears the whole payload");
    expect(!valid(&level) && !test(&level, &ray, 10, -1, 0), "invalid physics scene");
    expect(sphere(&scene, &ray.origin, 0.75f, &ray.direction, INFINITY, &hit, high, 2) &&
               hit.collider == far_box->instance_id, "infinite sphere cast on layer 31");
    expect_near(hit.distance, 6.75, 0.001, "sweep distance measures centre travel");
    expect_near(hit.point.x, 7.5, 0.001, "sweep contact point on box");
    expect_near(hit.normal.x, -1, 0.001, "sweep surface normal");
    expect(!sphere(&scene, &ray.origin, 0.75f, &ray.direction, 6, &hit, high, 0) && !hit.collider,
           "short sphere cast clears previous hit");

    const Ray inside{{4, 0, 0}, ray.direction};
    expect(!test(&scene, &inside, 10, 4, 0) && raycast(&scene, &inside, 10, &hit, -1, 0) &&
               hit.collider == far_box->instance_id, "ray ignores containing box and continues");
    expect(sphere(&scene, &inside.origin, 0.5f, &inside.direction, 10, &hit, -1, 0) &&
               hit.collider == far_box->instance_id, "sweep ignores initial penetration and continues");

    near_box->game_object->transform()->set_position({20, 0, 0});
    expect(test(&scene, &ray, 4, 4, 1), "repeated queries reuse the synchronized poses");
    expect(!get_auto(), "automatic sync defaults off");
    set_auto(true);
    expect(get_auto() && !test(&scene, &ray, 4, 4, 1), "enabling publishes a prior edit at the first query");
    auto* near_t = near_box->game_object->transform();
    auto* other_t = player::create_game_object("Unrelated")->transform();
    const auto before = Transform::physics3d_change_generation.load();
    other_t->set_position({4, 0, 0});
    expect(Transform::physics3d_change_generation.load() == before, "unrelated writes leave query poses clean");
    near_t->set_parent(other_t, false);
    near_t->set_local_position({});
    expect(sphere(&scene, &ray.origin, 0.25f, &ray.direction, 4, &hit, 4, 1) &&
           hit.collider == near_box->instance_id, "sphere cast sees reparented collider");
    other_t->local_position.x = 20;
    other_t->mark_transform_changed_from_animator();
    expect(!test(&scene, &ray, 4, 4, 1), "animated ancestor moves the collider between queries");
    other_t->set_position({4, 0, 0});
    expect(test(&scene, &ray, 4, 4, 1), "new parent is watched after sync");
    Vector3 result[2]{};
    auto* wrapper = reinterpret_cast<Il2CppObject*>(&trigger);
    other_t->set_position({20, 0, 0});
    bounds(wrapper, result);
    set_auto(false);
    expect(!test(&scene, &ray, 4, 4, 1), "bounds read publishes other pending poses");
    set_auto(true);
    other_t->set_position({4, 0, 0});
    closest(wrapper, &ray.origin, result);
    set_auto(false);
    expect(test(&scene, &ray, 4, 4, 1), "closest point publishes other pending poses");
    set_auto(true);
    near_t->set_parent(nullptr, true);
    near_t->set_position({20, 0, 0});
    set_auto(false);
    expect(test(&scene, &ray, 4, 4, 1), "disabling before a query defers pending edits");
    sync();
    expect(!test(&scene, &ray, 4, 4, 1), "explicit sync replaces moved geometry");
    near_box->game_object->transform()->set_position({4, 0, 0});
    physics3d::fixed_update(0.02f);
    expect(test(&scene, &ray, 4, 4, 1), "fixed step updates a controller-free scene");
    expect(set_instance_id(near_box, 123456) && raycast(&scene, &ray, 4, &hit, 4, 1) && hit.collider == 123456,
           "instance ID changes invalidate the reverse index");
    retire_object(near_box);
    expect(raycast(&scene, &ray, 10, &hit, -1, 0) && hit.collider == far_box->instance_id,
           "retired actor no longer blocks casts");
    auto* controller = new physics3d::CharacterController();
    player::create_game_object("Controller")->add_component(controller);
    expect(raycast(&scene, &ray, 10, &hit, -1, 0) && hit.collider == far_box->instance_id,
           "controller and query share the scene without hitting the proxy");
    retire_object(controller);
    far_box->game_object->layer = 0;
    bump_layer_generation();
    expect(!test(&scene, &ray, 10, high, 0) && test(&scene, &ray, 10, 1, 0),
           "updated layer survives removal of the last controller");
    far_box->enabled = false;
    sync();
    expect(!empty(&scene) && !test(&scene, &ray, 10, -1, 0) && test(&scene, &ray, 10, -1, 2),
           "a scene containing only a trigger is nonempty");

    auto* parent = box(8, 0);
    auto* child = box(4, 0);
    parent->game_object->add_component(new physics3d::Rigidbody());
    child->game_object->transform()->set_parent(parent->game_object->transform(), true);
    sync();
    expect(raycast(&scene, &ray, 10, &hit, 1, 0) && hit.collider == child->instance_id && hit.distance == 3.5f,
           "ray resolves the nearer child shape on a compound body");
    struct Results { uint32_t capacity; Hit data[3]; };
    static Results results;
    static int ray_type, collider_type;
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
        static const Il2CppAssembly* assembly = nullptr;
        *n = 1;
        return &assembly;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "Physics"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char* name) -> Il2CppClass* {
        if (!std::strcmp(name, "RaycastHit")) return reinterpret_cast<Il2CppClass*>(&ray_type);
        if (!std::strcmp(name, "Collider")) return reinterpret_cast<Il2CppClass*>(&collider_type);
        return nullptr;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* k, uintptr_t n) -> Il2CppArray* {
        if (n > 3 || (n && k != reinterpret_cast<Il2CppClass*>(&ray_type))) return nullptr;
        results.capacity = uint32_t(n);
        return reinterpret_cast<Il2CppArray*>(&results);
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<Results*>(a)->capacity; };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<Results*>(a)->data; };
    auto* buffer = reinterpret_cast<Il2CppArray*>(&results);
    expect(ray_all(&scene, &ray, INFINITY, 1, 0) == buffer && results.capacity == 2 &&
               ((results.data[0].collider == parent->instance_id && results.data[1].collider == child->instance_id) ||
                (results.data[1].collider == parent->instance_id && results.data[0].collider == child->instance_id)),
           "RaycastAll includes both shapes on a compound body");
    expect(ray_all(&scene, &ray, 1, 1, 0) == buffer && !results.capacity, "ray miss returns a typed empty array");
    expect(overlap(&scene, &ray.origin, 1, 1, 0) == buffer && !results.capacity, "overlap miss returns a typed empty array");
    results.capacity = 1;
    results.data[1].collider = 42;
    expect(sweep_all(&scene, &ray.origin, 0.25f, &ray.direction, buffer, INFINITY, 1, 0) == 1 &&
               results.data[1].collider == 42, "nonalloc sweep never writes beyond capacity");
    results.capacity = 3;
    results.data[2].collider = 42;
    expect(sweep_all(&scene, &ray.origin, 0.25f, &ray.direction, buffer, INFINITY, 1, 0) == 2 &&
               results.data[2].collider == 42, "nonalloc sweep preserves unused array elements");
    expect(set_instance_id(child, 123457) && sphere(&scene, &ray.origin, 0.25f, &ray.direction, 10, &hit, 1, 0) &&
               hit.collider == 123457, "sweep follows a compound collider instance ID change");
    retire_object(child);
    expect(raycast(&scene, &ray, 10, &hit, 1, 0) && hit.collider == parent->instance_id && hit.distance == 7.5f,
           "retired child leaves only the root shape queryable");

    auto* cap = new physics3d::CapsuleCollider();
    auto* go = player::create_game_object("Capsule");
    go->add_component(cap);
    auto* t = go->transform();
    t->local_scale = {-2, 3, 4};
    t->set_position({6, 0, 0});
    cap->shape = {{1, 0, 0}, 0.25f, 2, 2};
    const Ray side{{0, 0, 2}, ray.direction};
    expect(raycast(&scene, &side, 10, &hit, 1, 0) && hit.collider == cap->instance_id,
           "new static Z capsule invalidates query scene and extends along Z");
    expect_near(hit.distance, 3.25, 0.001, "signed centre scale and larger transverse radius");
    cap->shape.direction = 0;
    sync();
    expect(!test(&scene, &side, 10, 1, 0) && raycast(&scene, &ray, 10, &hit, 1, 0) &&
           hit.collider == cap->instance_id, "changing direction rebuilds static geometry");
    expect_near(hit.distance, 2, 0.001, "scaled capsule total height includes both round ends");
    cap->shape.height = 0.5f;
    sync();
    expect(raycast(&scene, &ray, 10, &hit, 1, 0) && hit.collider == cap->instance_id,
           "height below the scaled diameter produces a sphere");
    expect_near(hit.distance, 3, 0.001, "sphere keeps the scaled radius");

    // The child's Z axis rotates onto X. Its authored centre puts it at x=4, ahead of the root box at x=8.
    cap->shape = {{0, 0, 1}, 0.25f, 4, 2};
    t->set_parent(parent->game_object->transform(), false);
    t->local_scale = {1, 2, 1};
    t->set_local_position({-5, 0, 0});
    t->set_rotation({0, 0.70710678f, 0, 0.70710678f});
    sync();
    expect(sphere(&scene, &ray.origin, 0.25f, &ray.direction, 10, &hit, 1, 0) && hit.collider == cap->instance_id,
           "closest sweep identifies a rotated capsule child");
    expect_near(hit.distance, 1.75, 0.002, "child offset, rotation and centre in body space");
    auto both = [&] {
        return (results.data[0].collider == cap->instance_id && results.data[1].collider == parent->instance_id) ||
               (results.data[1].collider == cap->instance_id && results.data[0].collider == parent->instance_id);
    };
    expect(ray_all(&scene, &ray, 10, 1, 0) == buffer && results.capacity == 2 && both(),
           "RaycastAll resolves both shapes after static-to-compound transfer");
    expect(set_instance_id(cap, 123458) &&
           sweep_all(&scene, &ray.origin, 0.25f, &ray.direction, buffer, 10, 1, 0) == 2 && both(),
           "multi sweep tracks capsule ID reassignment on a mixed compound");
    int32_t overlapped = 0;
    physics3d::query_scene()->overlap_all(physics3d::Sphere{0.25f}, {{4, 0, 0}}, 1,
        [](void* out, const physics3d::Hit& hit) {
            *static_cast<int32_t*>(out) = physics3d::collider_instance_id(hit);
            return true;
        }, &overlapped);
    expect(overlapped == cap->instance_id, "overlap resolves the capsule child");
    cap->shape.height = 0.5f;
    sync();
    expect(raycast(&scene, &ray, 10, &hit, 1, 0) && hit.collider == cap->instance_id,
           "compound rebuilds across capsule and sphere geometry types");
    expect_near(hit.distance, 3.5, 0.001, "compound sphere radius");
    cap->is_trigger = true;
    sync();
    expect(!test(&scene, &ray, 5, 1, 0) && ray_all(&scene, &ray, 10, 1, 2) == buffer &&
               results.capacity == 2 && both(), "Collide includes the compound trigger in RaycastAll");
    set_triggers(true);
    expect(!test(&scene, &ray, 5, 1, 1) && test(&scene, &ray, 5, 1, 0), "Ignore overrides the global setting");
    results.capacity = 3;
    expect(sweep_all(&scene, &ray.origin, 0.25f, &ray.direction, buffer, 10, 1, 1) == 1 &&
               results.data[0].collider == parent->instance_id, "nonalloc sweep ignores child trigger");
    cap->is_trigger = false;
    sync();
    expect(test(&scene, &ray, 5, 1, 0), "solid capsule restored");
    retire_object(cap);
    expect(!test(&scene, &ray, 5, 1, 0), "retirement invalidates capsule query identity");

    auto* ball = new physics3d::SphereCollider();
    auto* ball_go = player::create_game_object("Sphere");
    ball_go->add_component(ball);
    auto* ball_t = ball_go->transform();
    ball_t->local_scale = {-2, 1, 4};
    ball_t->set_position({6, 0, 0});
    ball->shape = {{1, 0, 0}, 0.25f};
    expect(raycast(&scene, &ray, 5, &hit, 1, 0) && hit.collider == ball->instance_id,
           "new static sphere invalidates query scene");
    expect_near(hit.distance, 3, 0.001, "sphere uses signed centre and maximum axis scale");
    ball->shape.radius = 0.5f;
    sync();
    expect(raycast(&scene, &ray, 5, &hit, 1, 0) && hit.distance == 2, "radius edit rebuilds static sphere");
    ball_t->set_parent(parent->game_object->transform(), false);
    ball_t->set_local_position({-2, 0, 0});
    ball->is_trigger = true;
    sync();
    expect(!test(&scene, &ray, 5, 1, 1) && set_instance_id(ball, 123459) &&
           sphere(&scene, &ray.origin, 0.25f, &ray.direction, 5, &hit, 1, 2) && hit.collider == 123459,
           "compound sphere respects trigger filtering and reports its reassigned ID");
    expect_near(hit.distance, 1.75, 0.002, "compound sphere sweep accounts for both radii");
    retire_object(ball);
    expect(!test(&scene, &ray, 5, 1, 2), "retired sphere leaves no static or compound shape");

    // A controller in front of the remaining box. Movement uses the full
    // capsule, queries see the smaller shape measured by the Unity probe.
    auto* walker = player::create_game_object("Walker");
    walker->layer = 31;
    walker->transform()->set_position({3, 0, 0});
    auto* cc = new physics3d::CharacterController();
    walker->add_component(cc);
    expect(raycast(&scene, &ray, 10, &hit, -1, 1) && hit.collider == cc->instance_id &&
           find_object(hit.collider) == cc, "controller is a solid query hit even with simulation masked off");
    expect_near(hit.distance, 2.6, 0.001, "controller radius excludes skin and follows Unity query scale");
    expect_near(hit.point.x, 2.6, 0.001, "controller surface point");
    expect_near(hit.normal.x, -1, 0.001, "controller surface normal");
    expect(sphere(&scene, &ray.origin, 0.25f, &ray.direction, 10, &hit, high, 2) &&
           hit.collider == cc->instance_id, "closest sphere cast identifies the controller");
    expect_near(hit.distance, 2.35, 0.001, "controller sweep distance");
    const Ray within{{3, 0, 0}, ray.direction};
    expect(!test(&scene, &within, 10, high, 0) && raycast(&scene, &within, 10, &hit, -1, 1) &&
           hit.collider == parent->instance_id, "ray skips the enclosing controller and continues");
    expect(sphere(&scene, &within.origin, 0.25f, &ray.direction, 10, &hit, -1, 1) &&
           hit.collider == parent->instance_id, "initial controller overlap does not hide a farther sweep hit");
    expect(set_instance_id(cc, 123459) && ray_all(&scene, &ray, 10, high, 0) == buffer &&
           results.capacity == 1 && results.data[0].collider == 123459, "one ray hit with the reassigned controller ID");
    results.capacity = 3;
    expect(sweep_all(&scene, &ray.origin, 0.25f, &ray.direction, buffer, 10, high, 1) == 1 &&
           results.data[0].collider == cc->instance_id, "nonalloc sweep returns the controller once");
    expect(sweep_all(&scene, &within.origin, 0.25f, &ray.direction, buffer, 10, high, 1) == 0,
           "multi sweep skips the initial controller overlap");

    physics3d::settings().layers.fill(~0u);
    const Ray moved{{0, 0, 4}, ray.direction};
    set_auto(true);
    expect(physics3d::move(cc, {0, 0, 2}) == 0 && physics3d::move(cc, {0, 0, 2}) == 0 &&
           walker->transform()->position().z == 4, "successive moves do not collide with the query shape");
    expect(test(&scene, &ray, 5, high, 0) && !test(&scene, &moved, 5, high, 0),
           "automatic sync preserves the controller's pending kinematic target");
    set_auto(false);
    sync();
    expect(test(&scene, &ray, 5, high, 0) && !test(&scene, &moved, 5, high, 0),
           "SyncTransforms preserves pending controller motion");
    physics3d::fixed_update(0.02f);
    expect(!test(&scene, &ray, 5, high, 0) && ray_all(&scene, &moved, 5, high, 2) == buffer &&
           results.capacity == 1 && results.data[0].collider == cc->instance_id,
           "step publishes only the last target without a duplicate SDK proxy");
    auto* other_walker = player::create_game_object("Other controller");
    other_walker->layer = 31;
    other_walker->transform()->set_position({3, 0, 8});
    other_walker->add_component(new physics3d::CharacterController());
    sync();
    other_walker->transform()->set_position({3, 0, 12});
    walker->layer = 2;
    bump_layer_generation_for(walker);
    expect(!test(&scene, &moved, 5, high, 2) && test(&scene, &moved, 5, 4, 1),
           "query layer changes without a fixed step");
    const Ray original{{0, 0, 8}, ray.direction};
    expect(test(&scene, &original, 5, high, 1),
           "a controller layer change leaves another controller's unsynced pose alone");
    player::destroy_immediate(other_walker);
    walker->transform()->local_scale = {-2, 3, 1};
    cc->shape.center = {0.5f, 0, 0};
    sync();
    expect(raycast(&scene, &moved, 5, &hit, 4, 1) && hit.collider == cc->instance_id,
           "scaled controller with a signed center offset");
    expect_near(hit.distance, 1.2, 0.001, "query scale applies after world-space radius scaling");
    player::set_behaviour_enabled(cc, false);
    expect(!test(&scene, &moved, 5, 4, 1), "disabled controller immediately leaves queries");
    player::set_behaviour_enabled(cc, true);
    expect(test(&scene, &moved, 5, 4, 1), "re-enabled controller immediately rejoins queries");
    player::set_active(walker, false);
    expect(!test(&scene, &moved, 5, 4, 1), "inactive controller leaves queries");
    player::set_active(walker, true);
    expect(test(&scene, &moved, 5, 4, 1), "reactivated controller rejoins queries");
    retire_object(cc);
    expect(!test(&scene, &moved, 5, 4, 1), "retired controller leaves no query geometry");
}

void dirty_transform_sync() {
    auto set_size = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.BoxCollider::set_size_Injected(UnityEngine.Vector3&)");
    auto set_iterations = test_icall<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Rigidbody::set_solverIterations(System.Int32)");
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto set_auto = test_icall<void (*)(bool)>("UnityEngine.Physics::set_autoSyncTransforms(System.Boolean)");
    auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (g_failures) return;
    physics3d::shutdown();
    int32_t scene = -1;
    get(&scene);

    // Populate a background of static boxes on layer 5 (isolated from earlier tests' objects).
    constexpr int layer = 5;
    constexpr int32_t mask = 1 << layer;
    std::vector<BoxCollider*> statics;
    statics.reserve(64);
    for (int i = 0; i < 64; ++i) statics.push_back(box(100.f + float(i) * 3.f, layer));

    auto* mover = box(4.f, layer);
    auto* mover_t = mover->game_object->transform();

    auto* rb_go = player::create_game_object("MovingBody");
    rb_go->layer = layer;
    rb_go->transform()->set_position({0, 10, 0});
    auto* rb = new physics3d::Rigidbody();
    rb->dynamics.kinematic = true;
    rb_go->add_component(rb);
    auto* child_box = box(0.f, layer);
    child_box->game_object->transform()->set_parent(rb_go->transform(), false);
    child_box->game_object->transform()->set_local_position({0, 0, 0});

    auto* cc_go = player::create_game_object("Walker");
    cc_go->layer = layer;
    cc_go->transform()->set_position({0, -10, 0});
    auto* cc = new physics3d::CharacterController();
    cc_go->add_component(cc);

    auto* unrelated_mesh = new render::Mesh();
    physics3d::sync_transforms();
    set_auto(true);
    physics3d::reset_sync_stats_for_test();

    // 1. Repeated raycasts with no Transform edits do zero syncs.
    const Ray ray_mover{{0, 0, 0}, {1, 0, 0}};
    Hit hit{};
    for (int i = 0; i < 20; ++i) {
        expect(raycast(&scene, &ray_mover, 20, &hit, mask, 1) && hit.collider == mover->instance_id,
               "repeated raycast hits stationary box");
    }
    auto stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 0 && stats.dirty_visits == 0,
           "repeated raycasts without movement trigger zero syncs");

    // 2. Unrelated render::Mesh revisions + single static move use incremental dirty sync (1 visit, 0 full syncs).
    unrelated_mesh->changed();
    // Reapplying a script's current settings must not force a full scene walk.
    const Vector3 size = mover->size;
    set_size(reinterpret_cast<Il2CppObject*>(&mover), &size);
    set_iterations(reinterpret_cast<Il2CppObject*>(&rb), rb->dynamics.iterations);
    mover_t->set_position({8.f, 0, 0});
    expect(raycast(&scene, &ray_mover, 20, &hit, mask, 1) && hit.collider == mover->instance_id &&
           std::abs(hit.distance - 7.5f) < 0.001f, "incremental sync sees moved static collider");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 1 && stats.dirty_visits == 1,
           "single static move visits only that transform without a full scan");

    // 3. Moving a kinematic Rigidbody with a child collider uses pose-only sync without scanning statics.
    rb_go->transform()->set_position({0, 14, 0});
    const Ray ray_body{{-5, 14, 0}, {1, 0, 0}};
    expect(raycast(&scene, &ray_body, 10, &hit, mask, 1) && hit.collider == child_box->instance_id &&
           std::abs(hit.distance - 4.5f) < 0.001f, "incremental sync sees moved kinematic body");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 2 && stats.dirty_visits == 3,
           "moving kinematic body skips full scan");

    // 4. Moving the child collider relative to its Rigidbody rebuilds only that body incrementally.
    child_box->game_object->transform()->set_local_position({2.f, 0, 0});
    expect(raycast(&scene, &ray_body, 10, &hit, mask, 1) && hit.collider == child_box->instance_id &&
           std::abs(hit.distance - 6.5f) < 0.001f, "incremental sync sees moved child collider on body");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 3, "child collider move avoids full scan");

    // 5. Non-uniformly scaling the parent Rigidbody updates child bounds incrementally.
    rb_go->transform()->local_scale = {2, 1, 1};
    rb_go->transform()->mark_transform_changed();
    expect(raycast(&scene, &ray_body, 15, &hit, mask, 1) && hit.collider == child_box->instance_id &&
           std::abs(hit.distance - 8.f) < 0.001f, "incremental sync sees scaled body");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 4, "scaled body avoids full scan");

    // 6. Disabling autoSyncTransforms defers edits; re-enabling flushes via incremental dirty sync.
    set_auto(false);
    mover_t->set_position({12.f, 0, 0});
    expect(raycast(&scene, &ray_mover, 20, &hit, mask, 1) && std::abs(hit.distance - 7.5f) < 0.001f,
           "autoSyncTransforms=false defers dirty transform sync");
    expect(physics3d::sync_stats_for_test().dirty_syncs == 4, "no dirty sync while autoSyncTransforms is off");
    set_auto(true);
    expect(raycast(&scene, &ray_mover, 20, &hit, mask, 1) && std::abs(hit.distance - 11.5f) < 0.001f,
           "re-enabling autoSyncTransforms publishes deferred move incrementally");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 5, "deferred move flushes without full scan");

    // 7. CharacterController::move and subsequent raycasts trigger zero full scans.
    expect(physics3d::move(cc, {1, 0, 0}) == 0 && physics3d::move(cc, {1, 0, 0}) == 0,
           "controller moves cleanly");
    const Ray ray_cc{{-5, -10, 0}, {1, 0, 0}};
    expect(raycast(&scene, &ray_cc, 10, &hit, mask, 1) && hit.collider == cc->instance_id,
           "raycast after controller move still hits pending query shape");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0, "controller moves and subsequent raycasts perform zero full scans");

    auto* single = box(4.f, layer);
    auto* single_t = single->game_object->transform();
    single_t->set_position({4, 30, 0});
    auto* single_rb = new physics3d::Rigidbody();
    single_rb->dynamics.kinematic = true;
    single->game_object->add_component(single_rb);
    physics3d::sync_transforms();
    physics3d::reset_sync_stats_for_test();
    const Ray leaf{{0, 30, 0}, {1, 0, 0}};
    auto at = [&](float distance) {
        return raycast(&scene, &leaf, 20, &hit, mask, 1) && hit.collider == single->instance_id &&
               std::abs(hit.distance - distance) < 0.001f;
    };
    expect(at(3.5f), "single root ray is primed");
    single_t->set_position({6, 30, 0});
    expect(at(5.5f) && at(5.5f), "single root edit invalidates the previous hit exactly once");
    single_t->set_position({8, 30, 0});
    physics3d::query_scene(1 << 25);
    expect(physics3d::sync_stats_for_test().dirty_visits == 1 && at(7.5f),
           "a disjoint mask defers the root pose until its layer is queried");
    single_t->local_scale = {2, 1, 1};
    single_t->mark_transform_changed();
    expect(at(7), "root scale change falls back to shape synchronization");
    set_auto(false);
    single_t->set_position({3, 30, 0});
    expect(at(7), "disabled auto sync retains the last synchronized single root hit");
    set_auto(true);
    expect(at(2) && !physics3d::sync_stats_for_test().full_syncs,
           "reenabling auto sync publishes the deferred pose without scanning statics");
    retire_object(single);
    retire_object(single_rb);

    set_auto(false);
    retire_object(unrelated_mesh);
    retire_object(cc);
    retire_object(child_box);
    retire_object(rb);
    retire_object(mover);
    for (auto* s : statics) retire_object(s);
    physics3d::shutdown();
}

void pruner_rebuild_and_shear_fast_path() {
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto raytest = test_icall<bool (*)(const int32_t*, const Ray*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_RaycastTest_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto set_auto = test_icall<void (*)(bool)>("UnityEngine.Physics::set_autoSyncTransforms(System.Boolean)");
    if (g_failures) return;

    int32_t scene = 0;
    get(&scene);
    set_auto(true);
    const int32_t mask = 1 << 9;

    // 1. Commit PhysX pruners with an initial query, then bulk-add static and dynamic actors
    //    past the bucket-pruner rebuild threshold and verify exact raycast / raycast_any results.
    auto* seed = box(0.f, 9);
    Hit hit{};
    const Ray seed_ray{{-5.f, 0.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raycast(&scene, &seed_ray, 20.f, &hit, mask, 1) && hit.collider == seed->instance_id,
           "initial raycast commits pruners");

    std::vector<BoxCollider*> bulk_statics;
    for (int i = 1; i <= 16; ++i) {
        auto* b = box(float(i) * 3.f, 9);
        b->game_object->transform()->set_position({float(i) * 3.f, 20.f, 0.f});
        bulk_statics.push_back(b);
    }
    auto* trig = box(5.f, 9);
    trig->game_object->transform()->set_position({0.f, 40.f, 0.f});
    trig->is_trigger = true;

    std::vector<physics3d::Rigidbody*> bulk_bodies;
    std::vector<BoxCollider*> bulk_body_boxes;
    for (int i = 0; i < 12; ++i) {
        auto* go = player::create_game_object("BulkKin");
        go->layer = 9;
        go->transform()->set_position({float(i) * 3.f, 30.f, 0.f});
        auto* rb = new physics3d::Rigidbody();
        rb->dynamics.kinematic = true;
        go->add_component(rb);
        auto* bc = new BoxCollider();
        go->add_component(bc);
        bulk_bodies.push_back(rb);
        bulk_body_boxes.push_back(bc);
    }

    const Ray far_static{{-2.f, 20.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raycast(&scene, &far_static, 100.f, &hit, mask, 1) && hit.collider == bulk_statics[0]->instance_id &&
               std::abs(hit.distance - 4.5f) < 0.001f,
           "post-rebuild raycast finds nearest bulk-added static box");
    expect(raytest(&scene, &far_static, 100.f, mask, 1), "raycast_any hits bulk-added static box");
    expect(!raytest(&scene, &far_static, 4.f, mask, 1), "raycast_any respects max distance");
    expect(!raytest(&scene, &far_static, 100.f, 1 << 10, 1), "raycast_any respects layer mask");

    // Initial overlap must still be excluded by raycast_any.
    const Ray inside_box{{3.f, 20.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raytest(&scene, &inside_box, 10.f, mask, 1), "raycast_any skips overlapping box and hits next");
    expect(!raytest(&scene, &inside_box, 2.f, mask, 1), "raycast_any excludes initial overlap when nothing else in range");

    // Trigger interaction on raycast_any.
    const Ray trig_ray{{-5.f, 40.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(!raytest(&scene, &trig_ray, 10.f, mask, 1), "raycast_any ignores trigger when QueryTriggerInteraction.Ignore");
    expect(raytest(&scene, &trig_ray, 10.f, mask, 2), "raycast_any hits trigger when QueryTriggerInteraction.Collide");

    // Bulk dynamic/kinematic pruner rebuild accuracy.
    const Ray kin_ray{{-2.f, 30.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raycast(&scene, &kin_ray, 10.f, &hit, mask, 1) && hit.collider == bulk_body_boxes[0]->instance_id &&
               std::abs(hit.distance - 1.5f) < 0.001f,
           "post-rebuild raycast finds bulk-added kinematic body");

    // 2. Shear-sensitive kinematic body under a non-uniformly scaled ancestor:
    //    pure translation and X-axis rotation keep the exact world basis (fast pose-only path),
    //    while a 90-degree Y rotation changes the basis and rebuilds the scaled child shape accurately.
    auto* scaled_parent = player::create_game_object("ScaledParent");
    scaled_parent->transform()->local_scale = {2.f, 1.f, 1.f};
    auto* shear_rb_go = player::create_game_object("ShearBody");
    shear_rb_go->layer = 9;
    shear_rb_go->transform()->set_parent(scaled_parent->transform(), false);
    shear_rb_go->transform()->set_local_position({0.f, -20.f, 0.f});
    auto* shear_rb = new physics3d::Rigidbody();
    shear_rb->dynamics.kinematic = true;
    shear_rb_go->add_component(shear_rb);
    auto* shear_child = player::create_game_object("ShearChild");
    shear_child->layer = 9;
    shear_child->transform()->set_parent(shear_rb_go->transform(), false);
    auto* shear_box = new BoxCollider();
    shear_child->add_component(shear_box);

    // Baseline sync + verify half-extent along X is 1.0 (size 1 * scale 2 -> [-1, 1]).
    const Ray shear_x{{-5.f, -20.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raycast(&scene, &shear_x, 20.f, &hit, mask, 1) && hit.collider == shear_box->instance_id &&
               std::abs(hit.distance - 4.f) < 0.001f,
           "shear-sensitive child box starts with non-uniform X half-extent 1.0");
    physics3d::reset_sync_stats_for_test();

    // Pure translation under non-uniform parent stays incremental (0 full syncs).
    shear_rb_go->transform()->set_local_position({1.f, -20.f, 0.f});  // world X = 2.0, left face at 1.0
    expect(raycast(&scene, &shear_x, 20.f, &hit, mask, 1) && hit.collider == shear_box->instance_id &&
               std::abs(hit.distance - 6.f) < 0.001f,
           "translating shear-sensitive body under non-uniform parent hits exact face");
    expect(physics3d::sync_stats_for_test().full_syncs == 0,
           "translating shear-sensitive body triggers zero full syncs");

    // 90-degree Y rotation swaps local X and Z under parent's {2, 1, 1} scale -> X half-extent stays 1.0
    // along world X (now local Z scaled by 2) and Z half-extent is 0.5; check from -Z!
    const float s45 = 0.70710678f;
    shear_rb_go->transform()->set_local_rotation({0.f, s45, 0.f, s45});
    const Ray shear_z{{2.f, -20.f, -5.f}, {0.f, 0.f, 1.f}};
    expect(raycast(&scene, &shear_z, 20.f, &hit, mask, 1) && hit.collider == shear_box->instance_id &&
               std::abs(hit.distance - 4.5f) < 0.001f,
           "rotating shear-sensitive body under non-uniform parent rebuilds scaled shape accurately");
    expect(physics3d::sync_stats_for_test().full_syncs == 0,
           "rotating shear-sensitive body rebuilds incrementally with zero full syncs");

    // 3. Cached Rigidbodies::Entry* epoch invalidation when another Rigidbody is retired.
    retire_object(bulk_bodies.back());
    retire_object(bulk_body_boxes.back());
    bulk_bodies.pop_back();
    bulk_body_boxes.pop_back();
    bulk_bodies[0]->game_object->transform()->set_position({1.f, 30.f, 0.f});
    expect(raycast(&scene, &kin_ray, 10.f, &hit, mask, 1) && hit.collider == bulk_body_boxes[0]->instance_id &&
               std::abs(hit.distance - 2.5f) < 0.001f,
           "surviving Rigidbody pose sync stays exact after sibling retirement invalidates entry cache");

    set_auto(false);
    retire_object(shear_box);
    retire_object(shear_rb);
    retire_object(trig);
    retire_object(seed);
    for (auto* b : bulk_statics) retire_object(b);
    for (auto* b : bulk_body_boxes) retire_object(b);
    for (auto* r : bulk_bodies) retire_object(r);
    physics3d::shutdown();
}

void layer_filtered_dirty_sync() {
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto set_auto = test_icall<void (*)(bool)>("UnityEngine.Physics::set_autoSyncTransforms(System.Boolean)");
    auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto raytest = test_icall<bool (*)(const int32_t*, const Ray*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_RaycastTest_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (g_failures) return;
    physics3d::shutdown();
    int32_t scene = -1;
    get(&scene);

    constexpr int layer_world = 8;
    constexpr int layer_enemy = 9;
    constexpr int layer_child = 10;
    constexpr int layer_ctrl = 11;
    constexpr int32_t mask_world = 1 << layer_world;
    constexpr int32_t mask_enemy = 1 << layer_enemy;
    constexpr int32_t mask_child = 1 << layer_child;

    // Static world box on layer 8.
    auto* wall = box(5.f, layer_world);

    // Kinematic skeleton chain on layer 9 (parent -> mid -> leaf rigidbody + collider).
    auto* enemy_root = player::create_game_object("EnemyRoot");
    enemy_root->layer = layer_enemy;
    enemy_root->transform()->set_position({0.f, 10.f, 0.f});
    auto* enemy_mid = player::create_game_object("EnemyMid");
    enemy_mid->layer = layer_enemy;
    enemy_mid->transform()->set_parent(enemy_root->transform(), false);
    enemy_mid->transform()->set_local_position({2.f, 0.f, 0.f});
    auto* enemy_rb = new physics3d::Rigidbody();
    enemy_rb->dynamics.kinematic = true;
    enemy_mid->add_component(enemy_rb);
    auto* enemy_box = new BoxCollider();
    enemy_mid->add_component(enemy_box);

    // Compound multi-layer kinematic Rigidbody: root box on layer 9, child box on layer 10.
    auto* comp_go = player::create_game_object("CompoundBody");
    comp_go->layer = layer_enemy;
    comp_go->transform()->set_position({0.f, 20.f, 0.f});
    auto* comp_rb = new physics3d::Rigidbody();
    comp_rb->dynamics.kinematic = true;
    comp_go->add_component(comp_rb);
    auto* comp_root_box = new BoxCollider();
    comp_go->add_component(comp_root_box);
    auto* comp_child_go = player::create_game_object("CompoundChild");
    comp_child_go->layer = layer_child;
    comp_child_go->transform()->set_parent(comp_go->transform(), false);
    comp_child_go->transform()->set_local_position({3.f, 0.f, 0.f});
    auto* comp_child_box = new BoxCollider();
    comp_child_go->add_component(comp_child_box);

    // Mixed-layer parent holding both a layer-8 box and a layer-9 kinematic body.
    auto* mixed_parent = player::create_game_object("MixedParent");
    mixed_parent->transform()->set_position({0.f, -10.f, 0.f});
    auto* mixed_world = box(0.f, layer_world);
    mixed_world->game_object->transform()->set_parent(mixed_parent->transform(), false);
    mixed_world->game_object->transform()->set_local_position({4.f, 0.f, 0.f});
    auto* mixed_enemy_go = player::create_game_object("MixedEnemy");
    mixed_enemy_go->layer = layer_enemy;
    mixed_enemy_go->transform()->set_parent(mixed_parent->transform(), false);
    mixed_enemy_go->transform()->set_local_position({4.f, 5.f, 0.f});
    auto* mixed_enemy_rb = new physics3d::Rigidbody();
    mixed_enemy_rb->dynamics.kinematic = true;
    mixed_enemy_go->add_component(mixed_enemy_rb);
    auto* mixed_enemy_box = new BoxCollider();
    mixed_enemy_go->add_component(mixed_enemy_box);

    // CharacterController on layer 11 that collides with layer 8 (world) but NOT layer 9 (enemy).
    auto* ctrl_go = player::create_game_object("PlayerCtrl");
    ctrl_go->layer = layer_ctrl;
    ctrl_go->transform()->set_position({0.f, -30.f, 0.f});
    auto* ctrl = new physics3d::CharacterController();
    ctrl_go->add_component(ctrl);
    physics3d::settings().layers[layer_ctrl] &= ~uint32_t(mask_enemy);
    physics3d::settings().layers[layer_enemy] &= ~uint32_t(1u << layer_ctrl);

    physics3d::sync_transforms();
    set_auto(true);
    physics3d::reset_sync_stats_for_test();

    Hit hit{};
    const Ray wall_ray{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}};
    const Ray enemy_ray{{-5.f, 10.f, 0.f}, {1.f, 0.f, 0.f}};
    const Ray comp_ray{{-5.f, 20.f, 0.f}, {1.f, 0.f, 0.f}};

    // 1. Move layer-9 enemy skeleton; query layer 8 (wall) -> 0 dirty syncs and 0 visits!
    enemy_root->transform()->set_position({4.f, 10.f, 0.f});  // enemy_mid world X = 6.0
    for (int i = 0; i < 10; ++i) {
        expect(raycast(&scene, &wall_ray, 20.f, &hit, mask_world, 1) && hit.collider == wall->instance_id,
               "world-layer raycast succeeds while enemy layer is dirty");
    }
    auto stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 0 && stats.dirty_visits == 0,
           "non-matching layer raycasts completely skip dirty enemy sync");

    // 2. CharacterController::Move on layer 11 (does not collide with layer 9) also skips dirty layer-9 enemy.
    expect(physics3d::move(ctrl, {1.f, 0.f, 0.f}) == 0, "controller move runs cleanly");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 0,
           "controller move skips deferred non-colliding enemy layer");

    // 3. Subsequent query on layer 9 flushes the deferred enemy skeleton accurately (top-down unit-scale pose).
    expect(raycast(&scene, &enemy_ray, 20.f, &hit, mask_enemy, 1) && hit.collider == enemy_box->instance_id &&
               std::abs(hit.distance - 10.5f) < 0.001f,
           "matching layer-9 raycast flushes deferred skeleton to exact moved pose");
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 1,
           "deferred enemy flushed once incrementally when layer 9 is queried");

    // 4. Compound multi-layer Rigidbody: move root; layer-8 query skips it; layer-10 query flushes it!
    comp_go->transform()->set_position({5.f, 20.f, 0.f});  // child box world X = 8.0
    expect(raycast(&scene, &wall_ray, 20.f, &hit, mask_world, 1) && hit.collider == wall->instance_id,
           "layer-8 query skips dirty compound body on layers 9+10");
    expect(physics3d::sync_stats_for_test().dirty_syncs == 1,
           "no dirty sync triggered by layer-8 query for compound on layers 9+10");
    expect(raycast(&scene, &comp_ray, 20.f, &hit, mask_child, 1) && hit.collider == comp_child_box->instance_id &&
               std::abs(hit.distance - 12.5f) < 0.001f,
           "query on compound child layer-10 flushes moved compound body accurately");
    expect(physics3d::sync_stats_for_test().dirty_syncs == 2,
           "compound body synced incrementally on child layer match");

    // 5. Mixed-layer parent: move parent; query layer 8 syncs layer 8 only, keeping layer 9 deferred until queried!
    mixed_parent->transform()->set_position({2.f, -10.f, 0.f});  // world box at X=6, enemy body at (6, -5, 0)
    const Ray mixed_w_ray{{0.f, -10.f, 0.f}, {1.f, 0.f, 0.f}};
    const Ray mixed_e_ray{{0.f, -5.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raycast(&scene, &mixed_w_ray, 20.f, &hit, mask_world, 1) && hit.collider == mixed_world->instance_id &&
               std::abs(hit.distance - 5.5f) < 0.001f,
           "mixed-layer parent syncs matching layer-8 static collider");
    expect(raycast(&scene, &mixed_e_ray, 20.f, &hit, mask_enemy, 1) && hit.collider == mixed_enemy_box->instance_id &&
               std::abs(hit.distance - 5.5f) < 0.001f,
           "deferred layer-9 sibling under mixed-layer parent flushes when layer 9 is queried");
    expect(physics3d::sync_stats_for_test().full_syncs == 0,
           "mixed-layer split stays 100% incremental");

    // 6. Runtime go->layer change while a dirty transform is deferred immediately publishes on the new layer.
    enemy_root->transform()->set_position({10.f, 10.f, 0.f});  // enemy_mid world X = 12.0
    expect(raycast(&scene, &wall_ray, 20.f, &hit, mask_world, 1), "defer enemy move while querying layer 8");
    enemy_mid->layer = layer_world;
    bump_layer_generation_for(enemy_mid);
    expect(raycast(&scene, &enemy_ray, 25.f, &hit, mask_world, 1) && hit.collider == enemy_box->instance_id &&
               std::abs(hit.distance - 16.5f) < 0.001f,
           "runtime layer change publishes previously deferred transform onto new layer");
    expect(!raytest(&scene, &enemy_ray, 25.f, mask_enemy, 1),
           "enemy no longer matches old layer after layer change");

    // 7. Pruner layer-mask skip: querying an empty layer returns false cleanly, and toggling detect_collisions updates masks.
    expect(!raytest(&scene, &wall_ray, 20.f, 1 << 25, 1), "empty layer mask skips PhysX and returns false");
    comp_rb->set_detect_collisions(false);
    expect(!raytest(&scene, &comp_ray, 20.f, mask_child, 1), "detectCollisions=false removes dynamic layer from query mask");
    comp_go->transform()->set_position({7.f, 20.f, 0.f});  // child world X = 10.0
    comp_rb->set_detect_collisions(true);
    expect(raycast(&scene, &comp_ray, 25.f, &hit, mask_child, 1) && hit.collider == comp_child_box->instance_id &&
               std::abs(hit.distance - 14.5f) < 0.001f,
           "re-enabling detectCollisions restores dynamic layer mask and flushes deferred pose");

    wall->game_object->layer = layer_child;
    bump_layer_generation_for(wall->game_object);
    expect(!raytest(&scene, &wall_ray, 20.f, mask_world, 1) &&
               raycast(&scene, &wall_ray, 20.f, &hit, mask_child, 1) && hit.collider == wall->instance_id,
           "a static collider moves between query masks without a body");
    player::set_behaviour_enabled(wall, false);
    wall->game_object->layer = layer_world;
    bump_layer_generation_for(wall->game_object);
    expect(!raytest(&scene, &wall_ray, 20.f, mask_world | mask_child, 1), "a layer edit keeps a disabled shape absent");
    player::set_behaviour_enabled(wall, true);
    expect(raycast(&scene, &wall_ray, 20.f, &hit, mask_world, 1) && hit.collider == wall->instance_id &&
               !physics3d::sync_stats_for_test().full_syncs, "re-enabling uses the current layer incrementally");

    set_auto(false);
    retire_object(ctrl);
    retire_object(mixed_enemy_box);
    retire_object(mixed_enemy_rb);
    retire_object(mixed_world);
    retire_object(comp_child_box);
    retire_object(comp_root_box);
    retire_object(comp_rb);
    retire_object(enemy_box);
    retire_object(enemy_rb);
    retire_object(wall);
    physics3d::shutdown();
}

void capsule_cast_icalls() {
    auto get_scene = test_icall<void (*)(int32_t*)>(
        "UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto cap_cast = test_icall<bool (*)(const int32_t*, const Vector3*, const Vector3*, float, const Vector3*, float,
                                        Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Query_CapsuleCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto cap_nonalloc_span = test_icall<int32_t (*)(const int32_t*, const Vector3*, const Vector3*, float,
                                                    const Vector3*, managed::ManagedSpanWrapper*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_CapsuleCastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (g_failures) return;

    int32_t scene = 0;
    get_scene(&scene);

    constexpr int layer_a = 12, layer_b = 13;
    auto* wall = box(5.f, layer_a);
    wall->size = {1.f, 4.f, 4.f};
    auto* trig = box(2.5f, layer_a);
    trig->size = {1.f, 4.f, 4.f};
    trig->is_trigger = true;
    auto* layer_box = box(3.5f, layer_b);
    layer_box->size = {1.f, 4.f, 4.f};
    physics3d::sync_transforms();

    const Vector3 p1{0, -0.5f, 0}, p2{0, 0.5f, 0}, dir{1, 0, 0};
    Hit hit{};
    // Ignore triggers -> hits Wall at x=4.5, dist=4.0.
    expect(cap_cast(&scene, &p1, &p2, 0.5f, &dir, 10.f, &hit, 1 << layer_a, 1) && hit.collider == wall->instance_id &&
               std::abs(hit.distance - 4.0f) < 1e-3f && hit.normal.x < -0.99f,
           "CapsuleCast ignores trigger and hits solid wall");
    // Collide triggers -> hits TriggerWall at x=2.0, dist=1.5.
    expect(cap_cast(&scene, &p1, &p2, 0.5f, &dir, 10.f, &hit, 1 << layer_a, 2) && hit.collider == trig->instance_id &&
               std::abs(hit.distance - 1.5f) < 1e-3f,
           "CapsuleCast collides with trigger when QueryTriggerInteraction.Collide");
    // Tilted capsule hits Wall at dist = 3.75 (p2.x=0.5 + radius=0.25 -> leading edge at x=0.75, wall at 4.5).
    const Vector3 tp1{0, -0.5f, -0.5f}, tp2{0.5f, 0.5f, 0.5f};
    expect(cap_cast(&scene, &tp1, &tp2, 0.25f, &dir, 10.f, &hit, 1 << layer_a, 1) && hit.collider == wall->instance_id &&
               std::abs(hit.distance - 3.75f) < 1e-3f,
           "CapsuleCast handles tilted capsule orientation");
    // Layer mask filtering.
    expect(cap_cast(&scene, &p1, &p2, 0.5f, &dir, 10.f, &hit, 1 << layer_b, 1) && hit.collider == layer_box->instance_id &&
               std::abs(hit.distance - 2.5f) < 1e-3f,
           "CapsuleCast honors layer mask");
    // Degenerate p1 == p2 falls back to sphere sweep.
    const Vector3 zero{0, 0, 0};
    expect(cap_cast(&scene, &zero, &zero, 0.5f, &dir, 10.f, &hit, 1 << layer_a, 1) && hit.collider == wall->instance_id &&
               std::abs(hit.distance - 4.0f) < 1e-3f,
           "CapsuleCast handles degenerate p1 == p2 as sphere sweep");
    // Initial overlap with TriggerWall is excluded; sweep hits Wall behind it at dist = 1.5.
    const Vector3 ov1{2.5f, -0.5f, 0}, ov2{2.5f, 0.5f, 0};
    expect(cap_cast(&scene, &ov1, &ov2, 0.5f, &dir, 10.f, &hit, 1 << layer_a, 2) && hit.collider == wall->instance_id &&
               std::abs(hit.distance - 1.5f) < 1e-3f,
           "CapsuleCast excludes initial overlap");
    // NonAlloc returns both TriggerWall and Wall.
    Hit hits[4]{};
    managed::ManagedSpanWrapper span{hits, 4};
    expect(cap_nonalloc_span(&scene, &p1, &p2, 0.5f, &dir, &span, 10.f, 1 << layer_a, 2) == 2,
           "CapsuleCastNonAlloc collects both trigger and solid hits");
    // Miss resets hit.
    expect(!cap_cast(&scene, &p1, &p2, 0.5f, &dir, 2.f, &hit, 1 << layer_a, 1) && hit.collider == 0 && hit.distance == 0.f,
           "CapsuleCast miss zeroes RaycastHit");

    retire_object(layer_box);
    retire_object(trig);
    retire_object(wall);
    physics3d::shutdown();
}

void triangle_mesh_cache_reuse_transforms_and_invalidation() {
    using namespace physics3d;
    auto* mesh = new render::Mesh();
    // Asymmetric ramp + deck: ramp (0,0,0)-(0,0,2)-(2,2,0) + deck (2,2,0)-(2,2,2)-(4,2,0).
    Vector3 vertices[] = {{0, 0, 0}, {0, 0, 2}, {2, 2, 0}, {2, 2, 2}, {4, 2, 0}, {4, 2, 2}};
    auto upload = [&] {
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(vertices), 6, true);
    };
    upload();
    const uint32_t indices[] = {0, 1, 2, 1, 3, 2, 2, 3, 4, 3, 5, 4};
    mesh->set_indices(0, 0, indices, 12, true, 0);

    auto make_mc = [&](const char* name, Vector3 pos, Vector3 scale, Quaternion rot = {0, 0, 0, 1},
                       Transform* parent = nullptr) {
        auto* go = player::create_game_object(name);
        go->layer = 8;
        auto* t = go->transform();
        if (parent) t->set_parent(parent, false);
        t->set_local_position(pos);
        t->set_local_rotation(rot);
        t->local_scale = scale;
        t->mark_transform_changed();
        auto* mc = new MeshCollider();
        mc->mesh_id = mesh->instance_id;
        go->add_component(mc);
        return mc;
    };

    constexpr float h = 0.70710678f;
    auto* neg_parent = player::create_game_object("NegParent")->transform();
    neg_parent->set_position({80, 0, 0});
    neg_parent->local_scale = {-1, 1, 1};
    neg_parent->mark_transform_changed();

    // Six orthogonal static MeshCollider instances sharing one Mesh with varied scales, rotations,
    // reflections, and negative parent scale.
    auto* c_unit = make_mc("Unit", {0, 0, 0}, {1, 1, 1});
    auto* c_scaled = make_mc("Scaled", {20, 0, 0}, {2, 1.5f, 3});
    auto* c_rot = make_mc("Rotated", {40, 0, 0}, {1, 1, 2}, {0, h, 0, h});
    auto* c_neg_x = make_mc("NegX", {60, 0, 0}, {-2, 1, 1});
    auto* c_neg_parent = make_mc("NegParentChild", {0, 0, 0}, {1, 1, 1}, {0, h, 0, h}, neg_parent);
    auto* c_neg_y = make_mc("NegY", {100, 0, 0}, {1, -1, 1});

    sync_transforms();
    const auto* scene = query_scene();
    expect(scene && scene->triangle_mesh_cook_count_for_test() == 1,
           "six orthogonal MeshCollider instances reuse one cooked PxTriangleMesh");

    constexpr uint32_t mask = 1u << 8;
    auto cast_down = [&](float x, float z) {
        return query_scene()->raycast({x, 10, z}, {0, -1, 0}, 20, mask);
    };
    auto cast_up = [&](float x, float z) {
        return query_scene()->raycast({x, -10, z}, {0, 1, 0}, 20, mask);
    };

    // Verify hits & normals across all 6 cached instances.
    auto hit = cast_down(1, 1);
    expect(hit && hit->collider == c_unit->creation && std::abs(hit->point.y - 1.0f) < 0.01f &&
               hit->normal.x < -0.6f && hit->normal.y > 0.6f,
           "cached unit ramp hits with expected height and normal");
    hit = cast_down(26, 3);
    expect(hit && hit->collider == c_scaled->creation && std::abs(hit->point.y - 3.0f) < 0.01f &&
               hit->normal.y > 0.99f,
           "cached non-uniformly scaled deck hits at scaled height");
    // Rotated +90 deg around Y maps local +X -> -Z and local +Z -> +X; deck local x in [2,4], z in [0,2]*2 -> world x in [40,44], z in [-4,-2].
    hit = cast_down(42, -3);
    expect(hit && hit->collider == c_rot->creation && std::abs(hit->point.y - 2.0f) < 0.01f,
           "cached rotated+scaled deck hits at rotated position");
    // Mirrored (-2, 1, 1) at x=60: ramp spans [56, 60] with normal (+X, +Y), deck spans [52, 56] at y=2.
    hit = cast_down(58, 1);
    expect(hit && hit->collider == c_neg_x->creation && std::abs(hit->point.y - 1.0f) < 0.01f &&
               hit->normal.x > 0.4f && hit->normal.y > 0.8f,
           "cached mirrored ramp flips normal X and preserves front face");
    expect(!cast_up(58, 1), "cached mirrored ramp keeps back-face culling");
    hit = cast_down(54, 1);
    expect(hit && hit->collider == c_neg_x->creation && std::abs(hit->point.y - 2.0f) < 0.01f &&
               hit->normal.y > 0.99f,
           "cached mirrored deck hits at y=2");
    // Sweeps and overlaps against the negatively scaled cached MeshCollider.
    auto sw = query_scene()->sweep(Sphere{0.25f}, {{58, 6, 1}}, {0, -1, 0}, 10, mask);
    expect(sw && sw->collider == c_neg_x->creation && sw->normal.x > 0.4f && sw->normal.y > 0.8f,
           "sphere sweep hits mirrored cached MeshCollider with flipped normal");
    sw = query_scene()->sweep(Box{{0.5f, 0.5f, 0.5f}}, {{54, 6, 1}}, {0, -1, 0}, 10, mask);
    expect(sw && sw->collider == c_neg_x->creation && std::abs(sw->distance - 3.5f) < 0.02f && sw->normal.y > 0.99f,
           "box sweep hits mirrored cached MeshCollider deck");
    expect(query_scene()->overlap(Sphere{0.4f}, {{54, 2.2f, 1}}, mask).size() == 1 &&
               query_scene()->overlap(Sphere{0.4f}, {{54, 3.0f, 1}}, mask).empty(),
           "sphere overlap matches mirrored cached MeshCollider");
    expect(query_scene()->overlap(Box{{0.5f, 0.5f, 0.5f}}, {{58, 1.0f, 1}}, mask).size() == 1 &&
               query_scene()->overlap(Box{{0.5f, 0.5f, 0.5f}}, {{58, 3.5f, 1}}, mask).empty(),
           "box overlap matches mirrored cached MeshCollider ramp");
    // Negative parent (-1, 1, 1) at x=80 + child rotated +90 deg around Y:
    // local +X -> child -Z -> parent -Z; local +Z -> child +X -> parent -X -> deck at x in [78, 80], z in [-4, -2].
    hit = cast_down(79, -3);
    expect(hit && hit->collider == c_neg_parent->creation && std::abs(hit->point.y - 2.0f) < 0.01f &&
               hit->normal.y > 0.99f,
           "cached child under negative-scale parent hits with preserved front face");
    // NegY (1, -1, 1) at x=100 flips deck to y=-2 facing -Y.
    expect(!cast_down(103, 1), "Y-inverted deck culls downward rays");
    hit = cast_up(103, 1);
    expect(hit && hit->collider == c_neg_y->creation && std::abs(hit->point.y - (-2.0f)) < 0.01f &&
               hit->normal.y < -0.99f,
           "Y-inverted deck hits upward rays with -Y normal");

    // Dynamic Rigidbody sphere lands cleanly on the mirrored cached mesh deck (x=54, y=2).
    auto* ball_go = player::create_game_object("MirroredBall");
    ball_go->layer = 8;
    ball_go->transform()->set_position({54, 4, 1});
    auto* sc = new SphereCollider();
    sc->shape.radius = 0.25f;
    ball_go->add_component(sc);
    auto* rb = new Rigidbody();
    ball_go->add_component(rb);
    for (int i = 0; i < 80; ++i) fixed_update(1.0f / 60.0f);
    expect(std::abs(ball_go->transform()->position().y - 2.25f) < 0.04f,
           "dynamic sphere collides and settles on mirrored cached triangle mesh");
    retire_object(ball_go);

    // Rescaling an existing orthogonal collider reuses the cached cooked mesh without re-cooking.
    c_unit->game_object->transform()->local_scale = {-1, 1, 2};
    c_unit->game_object->transform()->mark_transform_changed();
    sync_transforms();
    expect(query_scene()->triangle_mesh_cook_count_for_test() == 1,
           "rescaling an orthogonal MeshCollider reuses cached PxTriangleMesh");
    hit = cast_down(-3, 2);
    expect(hit && hit->collider == c_unit->creation && std::abs(hit->point.y - 2.0f) < 0.01f,
           "rescaled MeshCollider hits at updated coordinates");

    // Sheared transform (non-uniform parent + 45-degree rotated child) falls back to per-instance bake.
    auto* shear_parent = player::create_game_object("ShearParent")->transform();
    shear_parent->set_position({140, 0, 0});
    shear_parent->local_scale = {2, 1, 1};
    shear_parent->mark_transform_changed();
    auto* c_sheared = make_mc("Sheared", {0, 0, 0}, {1, 1, 1}, {0, 0.38268343f, 0, 0.92387953f}, shear_parent);
    sync_transforms();
    expect(query_scene()->triangle_mesh_cook_count_for_test() == 2,
           "sheared MeshCollider falls back to per-instance triangle mesh bake");
    // Deck center local (3, 2, 1): rotated 45 deg about Y -> x = (3+1)/sqrt(2), z = (1-3)/sqrt(2),
    // then parent scale (2,1,1) + pos (140,0,0) -> x = 140 + 4*sqrt(2) = 145.6569, z = -sqrt(2) = -1.4142.
    hit = cast_down(145.6569f, -1.4142f);
    expect(hit && hit->collider == c_sheared->creation && std::abs(hit->point.y - 2.0f) < 0.01f &&
               hit->normal.y > 0.99f,
           "sheared MeshCollider hits at exact sheared coordinates");

    // Mutating the Mesh invalidates the cached revision: re-cooks ONCE for all 6 orthogonal instances
    // plus 1 for the sheared instance (+2 total, not +7).
    for (auto& v : vertices) v.y += 2.0f;
    upload();
    sync_transforms();
    expect(query_scene()->triangle_mesh_cook_count_for_test() == 4,
           "mesh mutation cooks once for all orthogonal instances plus sheared fallback");
    hit = cast_down(54, 1);
    expect(hit && hit->collider == c_neg_x->creation && std::abs(hit->point.y - 4.0f) < 0.01f,
           "cached mirrored instance sees mutated mesh height");
    hit = cast_down(145.6569f, -1.4142f);
    expect(hit && hit->collider == c_sheared->creation && std::abs(hit->point.y - 4.0f) < 0.01f,
           "sheared instance sees mutated mesh height");

    // Changing just the cooking flags must invalidate both the pose and geometry fast paths.
    // The two fast colliders share one alternate cook. Shear always needs a per-instance bake.
    auto set_options = test_icall<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.MeshCollider::set_cookingOptions(UnityEngine.MeshColliderCookingOptions)");
    auto get_options = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.MeshCollider::get_cookingOptions()");
    auto set_native = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.MeshCollider::set_cookingOptions_Injected(System.IntPtr,UnityEngine.MeshColliderCookingOptions)");
    auto get_native = test_icall<int32_t (*)(intptr_t)>("UnityEngine.MeshCollider::get_cookingOptions_Injected(System.IntPtr)");
    if (set_options && get_options && set_native && get_native) {
        auto* wrapper = reinterpret_cast<Il2CppObject*>(&c_scaled);
        const auto native = reinterpret_cast<intptr_t>(c_neg_x);
        // Runtime MeshColliders now default to cooking_options = 30 (BVH34).
        expect(get_options(wrapper) == 30 && get_native(native) == 30,
               "runtime MeshCollider defaults to Unity 2020 cooking options (30)");
        set_options(wrapper, 14);
        set_native(native, 0);
        set_native(reinterpret_cast<intptr_t>(c_sheared), 14);
        sync_transforms();
        auto fast = [&](float x, float z, const MeshCollider* c) {
            const auto h = cast_down(x, z);
            expect(h && h->collider == c->creation, "recooked triangle mesh still collides");
            return h && query_scene()->triangle_mesh_fast_midphase_for_test(h->body);
        };
        expect(get_options(wrapper) == 14 && get_native(native) == 0,
               "managed and injected cooking options preserve all flag bits");
        expect(query_scene()->triangle_mesh_cook_count_for_test() == 6,
               "one extra shared cook per midphase and one per-instance cook for shear");
        expect(!fast(26, 3, c_scaled) && !fast(54, 1, c_neg_x) && !fast(145.6569f, -1.4142f, c_sheared) &&
                   fast(-3, 2, c_unit),
               "BVH33 reaches scaled, mirrored and sheared meshes without changing the original BVH34");
        set_options(wrapper, 30);
        set_native(native, 16);
        sync_transforms();
        expect(fast(26, 3, c_scaled) && fast(54, 1, c_neg_x) &&
                   query_scene()->triangle_mesh_cook_count_for_test() == 6,
               "restoring UseFastMidphase reuses the existing BVH34 mesh");
        set_options(wrapper, 14);
        sync_transforms();
        expect(!fast(26, 3, c_scaled) && query_scene()->triangle_mesh_cook_count_for_test() == 7,
               "pruning releases the last shared BVH33 even when a sheared mesh remains");
    }

    // Retiring all users prunes the cached PxTriangleMesh entry so a fresh instance cooks again
    // (proving unused cooked meshes do not leak across scene unloads).
    for (auto* mc : {c_unit, c_scaled, c_rot, c_neg_x, c_neg_parent, c_neg_y, c_sheared})
        retire_object(mc->game_object);
    retire_object(neg_parent->game_object);
    retire_object(shear_parent->game_object);
    // Keep one dummy static box so the scene itself stays alive across the prune.
    auto* anchor = box(200, 8);
    sync_transforms();
    const uint64_t cooks_after_prune = query_scene()->triangle_mesh_cook_count_for_test();
    auto* c_reborn = make_mc("Reborn", {0, 0, 0}, {1, 1, 1});
    sync_transforms();
    expect(query_scene()->triangle_mesh_cook_count_for_test() == cooks_after_prune + 1,
           "pruned unused PxTriangleMesh entry is released and re-cooked on later reuse");
    hit = cast_down(3, 1);
    expect(hit && hit->collider == c_reborn->creation && std::abs(hit->point.y - 4.0f) < 0.01f,
           "reborn MeshCollider collides accurately after cache prune");

    // Incremental mesh_id = 0 clears the static actor and prunes the unused cached PxTriangleMesh
    // without requiring a full sync_transforms(), so re-assigning the mesh cooks once again.
    const bool prev_auto_sync = settings().auto_sync_transforms;
    settings().auto_sync_transforms = true;
    const uint64_t full_syncs_before_inc = sync_stats_for_test().full_syncs;
    const uint64_t cooks_before_inc_clear = query_scene()->triangle_mesh_cook_count_for_test();
    c_reborn->mesh_id = 0;
    note_state_changed(c_reborn);
    expect(!cast_down(3, 1), "incremental mesh_id = 0 removes static actor");
    c_reborn->mesh_id = mesh->instance_id;
    note_state_changed(c_reborn);
    hit = cast_down(3, 1);
    expect(hit && hit->collider == c_reborn->creation &&
               sync_stats_for_test().full_syncs == full_syncs_before_inc &&
               query_scene()->triangle_mesh_cook_count_for_test() == cooks_before_inc_clear + 1,
           "incremental mesh_id = 0 prunes unused PxTriangleMesh and re-assigning cooks cleanly");
    settings().auto_sync_transforms = prev_auto_sync;

    // Retiring the Mesh while the MeshCollider remains active removes the actor and prunes the cache.
    retire_object(mesh);
    sync_transforms();
    expect(!cast_down(3, 1), "retiring Mesh while MeshCollider stays active removes actor cleanly");

    retire_object(c_reborn->game_object);
    retire_object(anchor);
    physics3d::shutdown();
}

void u2020_query_icalls() {
    auto get_scene = test_icall<void (*)(int32_t*)>(
        "UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto get_backfaces = test_icall<bool (*)()>("UnityEngine.Physics::get_queriesHitBackfaces()");
    auto set_backfaces = test_icall<void (*)(bool)>("UnityEngine.Physics::set_queriesHitBackfaces(System.Boolean)");
    auto check_box = test_icall<bool (*)(const int32_t*, const Vector3*, const Vector3*, const Quaternion*, int32_t, int32_t)>(
        "UnityEngine.Physics::CheckBox_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto check_sphere = test_icall<bool (*)(const int32_t*, const Vector3*, float, int32_t, int32_t)>(
        "UnityEngine.Physics::CheckSphere_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto check_capsule = test_icall<bool (*)(const int32_t*, const Vector3*, const Vector3*, float, int32_t, int32_t)>(
        "UnityEngine.Physics::CheckCapsule_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto overlap_box = test_icall<Il2CppArray* (*)(const int32_t*, const Vector3*, const Vector3*, const Quaternion*, int32_t, int32_t)>(
        "UnityEngine.Physics::OverlapBox_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto overlap_box_nonalloc = test_icall<int32_t (*)(const int32_t*, const Vector3*, const Vector3*, Il2CppArray*, const Quaternion*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::OverlapBoxNonAlloc_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Collider[],UnityEngine.Quaternion&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto raycast_nonalloc = test_icall<int32_t (*)(const int32_t*, const Ray*, Il2CppArray*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_RaycastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,UnityEngine.RaycastHit[],System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto raycast_nonalloc_span = test_icall<int32_t (*)(const int32_t*, const Ray*, managed::ManagedSpanWrapper*, float, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_RaycastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto box_cast = test_icall<bool (*)(const int32_t*, const Vector3*, const Vector3*, const Vector3*, const Quaternion*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Query_BoxCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    auto collider_raycast = test_icall<void (*)(Il2CppObject*, const Ray*, float, bool*, Hit*)>(
        "UnityEngine.Collider::Raycast_Injected(UnityEngine.Ray&,System.Single,System.Boolean&,UnityEngine.RaycastHit&)");
    if (g_failures) return;

    physics3d::shutdown();
    int32_t scene = 0;
    get_scene(&scene);

    // 1. queriesHitBackfaces round-trip.
    expect(!get_backfaces(), "queriesHitBackfaces defaults false");
    set_backfaces(true);
    expect(get_backfaces(), "queriesHitBackfaces sets true");
    set_backfaces(false);
    expect(!get_backfaces(), "queriesHitBackfaces resets false");

    // Scene setup on isolated layer 14 (and layer 15 for mask tests).
    constexpr int layer_a = 14, layer_b = 15;
    constexpr int32_t mask_a = 1 << layer_a, mask_b = 1 << layer_b;
    auto* near_solid = box(4.f, layer_a);  // x in [3.5, 4.5]
    auto* far_solid = box(8.f, layer_a);   // x in [7.5, 8.5]
    auto* trig = box(2.f, layer_a);        // x in [1.5, 2.5]
    trig->is_trigger = true;
    auto* other_layer = box(4.f, layer_b);
    other_layer->game_object->transform()->set_position({4.f, 0.f, 5.f});
    physics3d::sync_transforms();

    // 2. CheckBox / CheckSphere / CheckCapsule.
    const Quaternion id_q{0, 0, 0, 1};
    const Vector3 half{0.5f, 0.5f, 0.5f}, zero_ext{0, 0.5f, 0.5f};
    const Vector3 at_near{4.f, 0, 0}, at_trig{2.f, 0, 0}, at_empty{0, 10.f, 0};
    expect(check_box(&scene, &at_near, &half, &id_q, mask_a, 1), "CheckBox hits solid box");
    expect(!check_box(&scene, &at_empty, &half, &id_q, mask_a, 1), "CheckBox misses empty space");
    expect(!check_box(&scene, &at_trig, &half, &id_q, mask_a, 1), "CheckBox ignores trigger with Ignore");
    expect(check_box(&scene, &at_trig, &half, &id_q, mask_a, 2), "CheckBox hits trigger with Collide");
    expect(!check_box(&scene, &at_near, &half, &id_q, mask_b, 2), "CheckBox honors layer mask");
    expect(!check_box(&scene, &at_near, &zero_ext, &id_q, mask_a, 2), "CheckBox rejects zero half-extent");
    // Rotated 45 deg around Y: a thin box along X reaches the corner at (4.5, 0, 0) from (5.3, 0, 0) only when rotated.
    const Vector3 thin{1.0f, 0.25f, 0.1f};
    const Vector3 corner_pos{5.2f, 0, 0.8f};
    const Quaternion rot45{0, -0.38268343f, 0, 0.92387953f};
    expect(!check_box(&scene, &corner_pos, &thin, &id_q, mask_a, 1), "unrotated thin box misses corner");
    expect(check_box(&scene, &corner_pos, &thin, &rot45, mask_a, 1), "rotated CheckBox hits corner");

    expect(check_sphere(&scene, &at_near, 0.4f, mask_a, 1), "CheckSphere hits solid box");
    expect(!check_sphere(&scene, &at_empty, 0.4f, mask_a, 1), "CheckSphere misses empty space");
    expect(!check_sphere(&scene, &at_trig, 0.4f, mask_a, 1) && check_sphere(&scene, &at_trig, 0.4f, mask_a, 2),
           "CheckSphere honors QueryTriggerInteraction");
    expect(!check_sphere(&scene, &at_near, 0.f, mask_a, 2), "CheckSphere rejects non-positive radius");

    const Vector3 cap_a{4.f, -2.f, 0}, cap_b{4.f, 2.f, 0}, cap_miss{0, -2.f, 0}, cap_miss_b{0, 2.f, 0};
    expect(check_capsule(&scene, &cap_a, &cap_b, 0.25f, mask_a, 1), "CheckCapsule hits box along segment");
    expect(!check_capsule(&scene, &cap_miss, &cap_miss_b, 0.25f, mask_a, 1), "CheckCapsule misses empty space");
    expect(check_capsule(&scene, &at_near, &at_near, 0.25f, mask_a, 1), "CheckCapsule degenerate p1==p2 hits");
    expect(!check_capsule(&scene, &at_trig, &at_trig, 0.25f, mask_a, 1) &&
               check_capsule(&scene, &at_trig, &at_trig, 0.25f, mask_a, 2),
           "CheckCapsule honors QueryTriggerInteraction");

    // 3. OverlapBox & OverlapBoxNonAlloc & RaycastNonAlloc.
    struct HitArr { uint32_t capacity; Hit data[4]; };
    struct ColArr { uint32_t capacity; Il2CppObject* data[4]; };
    static HitArr hit_arr;
    static ColArr col_arr;
    static int ray_type_tag, col_type_tag;
    struct FakeWrapper { Object* native; };
    FakeWrapper w_near{near_solid}, w_far{far_solid}, w_trig{trig};

    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) { return std::calloc(1, size); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* { return nullptr; };
    managed::bind_wrapper(near_solid, reinterpret_cast<Il2CppObject*>(&w_near));
    managed::bind_wrapper(far_solid, reinterpret_cast<Il2CppObject*>(&w_far));
    managed::bind_wrapper(trig, reinterpret_cast<Il2CppObject*>(&w_trig));

    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) -> const Il2CppAssembly** {
        static const Il2CppAssembly* assembly = nullptr;
        *n = 1;
        return &assembly;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "Physics"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char* name) -> Il2CppClass* {
        if (!std::strcmp(name, "RaycastHit")) return reinterpret_cast<Il2CppClass*>(&ray_type_tag);
        if (!std::strcmp(name, "Collider")) return reinterpret_cast<Il2CppClass*>(&col_type_tag);
        return nullptr;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* k, uintptr_t n) -> Il2CppArray* {
        if (k == reinterpret_cast<Il2CppClass*>(&col_type_tag) && n <= 4) {
            col_arr.capacity = uint32_t(n);
            return reinterpret_cast<Il2CppArray*>(&col_arr);
        }
        if (k == reinterpret_cast<Il2CppClass*>(&ray_type_tag) && n <= 4) {
            hit_arr.capacity = uint32_t(n);
            return reinterpret_cast<Il2CppArray*>(&hit_arr);
        }
        return nullptr;
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t {
        return *reinterpret_cast<uint32_t*>(a);
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
        if (a == reinterpret_cast<Il2CppArray*>(&col_arr)) return col_arr.data;
        return hit_arr.data;
    };

    const Vector3 wide_center{3.f, 0, 0}, wide_half{2.f, 1.f, 1.f};
    auto* ov = overlap_box(&scene, &wide_center, &wide_half, &id_q, mask_a, 2);
    expect(ov == reinterpret_cast<Il2CppArray*>(&col_arr) && col_arr.capacity == 2 &&
               ((col_arr.data[0] == reinterpret_cast<Il2CppObject*>(&w_near) &&
                 col_arr.data[1] == reinterpret_cast<Il2CppObject*>(&w_trig)) ||
                (col_arr.data[1] == reinterpret_cast<Il2CppObject*>(&w_near) &&
                 col_arr.data[0] == reinterpret_cast<Il2CppObject*>(&w_trig))),
           "OverlapBox returns both trigger and solid wrappers");
    ov = overlap_box(&scene, &at_empty, &half, &id_q, mask_a, 2);
    expect(ov == reinterpret_cast<Il2CppArray*>(&col_arr) && col_arr.capacity == 0,
           "OverlapBox miss returns typed empty array");

    auto* sentinel = reinterpret_cast<Il2CppObject*>(uintptr_t(0x1234));
    col_arr.capacity = 1;
    col_arr.data[0] = nullptr;
    col_arr.data[1] = sentinel;
    expect(overlap_box_nonalloc(&scene, &wide_center, &wide_half, reinterpret_cast<Il2CppArray*>(&col_arr),
                                &id_q, mask_a, 2) == 1 &&
               col_arr.data[1] == sentinel,
           "OverlapBoxNonAlloc caps at array capacity without overwriting trailing elements");
    col_arr.capacity = 4;
    col_arr.data[2] = sentinel;
    expect(overlap_box_nonalloc(&scene, &wide_center, &wide_half, reinterpret_cast<Il2CppArray*>(&col_arr),
                                &id_q, mask_a, 1) == 1 &&
               col_arr.data[0] == reinterpret_cast<Il2CppObject*>(&w_near) && col_arr.data[2] == sentinel,
           "OverlapBoxNonAlloc ignores trigger with Ignore and returns solid");

    const Ray ray{{0, 0, 0}, {1, 0, 0}};
    hit_arr.capacity = 1;
    hit_arr.data[1].collider = 999;
    expect(raycast_nonalloc(&scene, &ray, reinterpret_cast<Il2CppArray*>(&hit_arr), 20.f, mask_a, 2) == 1 &&
               hit_arr.data[1].collider == 999,
           "RaycastNonAlloc caps at array capacity");
    hit_arr.capacity = 4;
    hit_arr.data[3].collider = 999;
    expect(raycast_nonalloc(&scene, &ray, reinterpret_cast<Il2CppArray*>(&hit_arr), 20.f, mask_a, 2) == 3 &&
               hit_arr.data[3].collider == 999,
           "RaycastNonAlloc returns all 3 hits (trigger + near + far)");
    Hit span_hits[4]{};
    managed::ManagedSpanWrapper hit_span{span_hits, 4};
    expect(raycast_nonalloc_span(&scene, &ray, &hit_span, 20.f, mask_a, 1) == 2,
           "RaycastNonAlloc ManagedSpanWrapper returns both solid hits");

    // 4. Query_BoxCast_Injected.
    const Vector3 cast_origin{0, 0, 0}, cast_half{0.5f, 0.5f, 0.5f}, cast_dir{1, 0, 0};
    Hit hit{};
    expect(box_cast(&scene, &cast_origin, &cast_half, &cast_dir, &id_q, 20.f, &hit, mask_a, 1) &&
               hit.collider == near_solid->instance_id && std::abs(hit.distance - 3.0f) < 5e-3f &&
               hit.normal.x < -0.99f,
           "BoxCast hits solid box at expected sweep distance");
    expect(box_cast(&scene, &cast_origin, &cast_half, &cast_dir, &id_q, 20.f, &hit, mask_a, 2) &&
               hit.collider == trig->instance_id && std::abs(hit.distance - 1.0f) < 5e-3f,
           "BoxCast hits trigger with Collide");
    // Starting overlapped with near_solid excludes it and sweeps on to far_solid (distance = 3.0 from x=4 to x=7).
    expect(box_cast(&scene, &at_near, &cast_half, &cast_dir, &id_q, 20.f, &hit, mask_a, 1) &&
               hit.collider == far_solid->instance_id && std::abs(hit.distance - 3.0f) < 5e-3f,
           "BoxCast excludes initial overlap and hits farther box");
    expect(!box_cast(&scene, &cast_origin, &cast_half, &cast_dir, &id_q, 2.f, &hit, mask_a, 1) &&
               hit.collider == 0 && hit.distance == 0.f,
           "BoxCast miss clears RaycastHit");

    const bool saved_auto_sync = physics3d::settings().auto_sync_transforms;
    auto nearest = [&] {
        return box_cast(&scene, &cast_origin, &cast_half, &cast_dir, &id_q, 20.f, &hit, mask_a, 1)
                   ? hit.collider : 0;
    };
    physics3d::settings().auto_sync_transforms = false;
    expect(nearest() == near_solid->instance_id, "BoxCast warms the synchronized pose");
    near_solid->game_object->transform()->set_position({4, 5, 0});
    expect(nearest() == near_solid->instance_id, "BoxCast defers edits while auto-sync is disabled");
    physics3d::settings().auto_sync_transforms = true;
    expect(nearest() == far_solid->instance_id, "enabling auto-sync publishes the earlier edit before BoxCast");
    physics3d::reset_sync_stats_for_test();
    expect(nearest() == far_solid->instance_id && !physics3d::sync_stats_for_test().full_syncs &&
               !physics3d::sync_stats_for_test().dirty_syncs, "unchanged BoxCast skips all sync walks");
    near_solid->game_object->transform()->set_position(at_near);
    expect(nearest() == near_solid->instance_id, "BoxCast sees a restored static pose");
    near_solid->is_trigger = true;
    physics3d::note_state_changed(near_solid);
    expect(nearest() == far_solid->instance_id, "BoxCast invalidates a converted trigger");
    near_solid->is_trigger = false;
    physics3d::note_state_changed(near_solid);
    expect(nearest() == near_solid->instance_id, "BoxCast sees a restored solid");
    physics3d::settings().auto_sync_transforms = saved_auto_sync;

    // 5. Collider::Raycast_Injected: must hit ONLY this collider, ignoring occluders in front.
    bool has_hit = false;
    collider_raycast(reinterpret_cast<Il2CppObject*>(&w_far), &ray, 20.f, &has_hit, &hit);
    expect(has_hit && hit.collider == far_solid->instance_id && std::abs(hit.distance - 7.5f) < 1e-3f &&
               hit.normal.x < -0.99f,
           "Collider::Raycast hits target collider behind closer occluders");
    collider_raycast(reinterpret_cast<Il2CppObject*>(&w_trig), &ray, 20.f, &has_hit, &hit);
    expect(has_hit && hit.collider == trig->instance_id && std::abs(hit.distance - 1.5f) < 1e-3f,
           "Collider::Raycast hits trigger collider");
    const Ray inside_far{{8.f, 0, 0}, {1, 0, 0}};
    collider_raycast(reinterpret_cast<Il2CppObject*>(&w_far), &inside_far, 20.f, &has_hit, &hit);
    expect(!has_hit && hit.collider == 0 && hit.distance == 0.f,
           "Collider::Raycast excludes ray starting inside collider and clears hit");
    collider_raycast(reinterpret_cast<Il2CppObject*>(&w_far), &ray, 5.f, &has_hit, &hit);
    expect(!has_hit && hit.collider == 0, "Collider::Raycast respects maxDistance");
    far_solid->enabled = false;
    physics3d::sync_transforms();
    collider_raycast(reinterpret_cast<Il2CppObject*>(&w_far), &ray, 20.f, &has_hit, &hit);
    expect(!has_hit && hit.collider == 0, "Collider::Raycast misses disabled collider");

    retire_object(other_layer);
    retire_object(trig);
    retire_object(far_solid);
    retire_object(near_solid);
    physics3d::shutdown();
}

void mesh_scale_matches_lossy_scale_under_near_unit_rotation() {
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (!get || !raycast) return;
    physics3d::shutdown();
    int32_t scene = -1;
    get(&scene);

    // Build a static MeshCollider with a triangle at local X = 10000 and a near-unit rotation
    // whose squared length is 1 + 1 ULP, scaled by 1.6.
    // Transform::lossy_scale() uses normalized conjugate (1.60000038 on X/Y, 1.6 on Z), whereas
    // unity_math::inverse() divides by len2 and shrinks PxMeshScale by 3 ULPs (~3.9 mm at X=10000).
    auto* mesh = new render::Mesh();
    const Vector3 verts[] = {
        {10000.f, -20.f, -20.f},
        {10000.f,   0.f,  20.f},
        {10000.f,  20.f, -20.f},
    };
    const uint32_t inds[] = {0, 1, 2};
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 3, true);
    mesh->set_indices(0, 0, inds, 3, true, 0);

    auto* go = player::create_game_object("NearUnitMesh");
    go->layer = 6;
    auto* t = go->transform();
    const Quaternion q{0.f, 0.f, -0.685310066f, -0.728251457f};
    t->local_rotation = q;
    t->local_scale = {1.6f, 1.6f, 1.6f};
    t->mark_transform_changed();

    auto* mc = new physics3d::MeshCollider();
    mc->mesh_id = mesh->instance_id;
    go->add_component(mc);
    physics3d::sync_transforms();

    const Vector3 ls = t->lossy_scale();
    expect(ls.x > 1.6000003f && ls.y > 1.6000003f && std::abs(ls.z - 1.6f) < 1e-6f,
           "near-unit rotated transform projects lossy_scale above 1.6 on X/Y");

    const Vector3 raw_x = rotate(q, {1.f, 0.f, 0.f});
    const float inv_len = 1.f / std::sqrt(raw_x.x * raw_x.x + raw_x.y * raw_x.y + raw_x.z * raw_x.z);
    const Vector3 axis_x{raw_x.x * inv_len, raw_x.y * inv_len, raw_x.z * inv_len};
    // Exact world-space position of local (10000, 0, 0) using Transform's world basis / lossy_scale.
    const Vector3 expected_pt = t->transform_point({10000.f, 0.f, 0.f});
    const Ray ray{{expected_pt.x - axis_x.x, expected_pt.y - axis_x.y, expected_pt.z - axis_x.z}, axis_x};
    Hit hit{};
    expect(raycast(&scene, &ray, 4.f, &hit, 1 << 6, 1) && hit.collider == mc->instance_id,
           "ray hits near-unit rotated static MeshCollider");
    expect(std::abs(hit.distance - 1.f) < 5e-4f,
           "static MeshCollider PxMeshScale matches Transform::lossy_scale() under near-unit rotation");

    retire_object(mc);
    retire_object(mesh);
    physics3d::shutdown();
}

void auto_sync_flushes_dirty_dynamic_compound_on_disjoint_query() {
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto set_auto = test_icall<void (*)(bool)>("UnityEngine.Physics::set_autoSyncTransforms(System.Boolean)");
    auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, Hit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (!get || !set_auto || !raycast) return;
    physics3d::shutdown();
    int32_t scene = -1;
    get(&scene);

    constexpr int layer_env = 8;
    constexpr int layer_bone = 11;
    constexpr int layer_char = 17;
    constexpr int32_t mask_env = 1 << layer_env;
    constexpr int32_t mask_bone = 1 << layer_bone;

    auto* wall = box(10.f, layer_env);

    auto* root = player::create_game_object("DynamicCompound");
    root->layer = layer_char;
    auto* rb = new physics3d::Rigidbody();
    rb->dynamics.kinematic = false;
    rb->dynamics.use_gravity = false;
    rb->dynamics.constraints = physics3d::Dynamics::freeze_rotation;
    root->add_component(rb);
    auto* root_cap = new physics3d::CapsuleCollider();
    root->add_component(root_cap);

    auto* bone = player::create_game_object("AnimatedBone");
    bone->layer = layer_bone;
    bone->transform()->set_parent(root->transform(), false);
    bone->transform()->set_local_position({0.f, 0.f, 0.f});
    auto* bone_box = new BoxCollider();
    bone->add_component(bone_box);

    set_auto(true);
    physics3d::sync_transforms();
    physics3d::fixed_update(0.02f);
    physics3d::reset_sync_stats_for_test();

    // Non-fixed frame: animate the child collider, then issue a disjoint-layer raycast (layer_env only).
    // Unity AutoSyncTransforms flushes the dynamic compound body eagerly on the query boundary.
    bone->transform()->set_local_position({4.f, 0.f, 0.f});
    Hit hit{};
    const Ray env_ray{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}};
    expect(raycast(&scene, &env_ray, 20.f, &hit, mask_env, 1) && hit.collider == wall->instance_id,
           "disjoint environment raycast succeeds");
    auto stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 1,
           "disjoint query flushes dirty dynamic compound incrementally without a full scan");

    // Verify the child bone was already flushed without needing fixed_update or a bone-layer sync.
    set_auto(false);
    const Ray bone_at_4{{4.f, 3.f, 0.f}, {0.f, -1.f, 0.f}};
    expect(raycast(&scene, &bone_at_4, 10.f, &hit, mask_bone, 1) && hit.collider == bone_box->instance_id,
           "dirty dynamic compound child collider was flushed on disjoint-layer AutoSync query");

    // Repeated disjoint queries with no further edits must do zero sync work (O(dirty)).
    set_auto(true);
    physics3d::reset_sync_stats_for_test();
    for (int i = 0; i < 8; ++i) {
        expect(raycast(&scene, &env_ray, 20.f, &hit, mask_env, 1) && hit.collider == wall->instance_id,
               "repeated clean environment raycast succeeds");
    }
    stats = physics3d::sync_stats_for_test();
    expect(stats.full_syncs == 0 && stats.dirty_syncs == 0 && stats.dirty_visits == 0,
           "repeated queries after flush perform zero sync work");

    // Rigidbody::query_pose() must also flush dirty child colliders on a dynamic compound body.
    bone->transform()->set_local_position({7.f, 0.f, 0.f});
    (void)rb->query_pose();
    set_auto(false);
    const Ray bone_at_7{{7.f, 3.f, 0.f}, {0.f, -1.f, 0.f}};
    expect(raycast(&scene, &bone_at_7, 10.f, &hit, mask_bone, 1) && hit.collider == bone_box->instance_id,
           "Rigidbody::query_pose() flushes dirty child colliders on dynamic compound body");

    retire_object(bone_box);
    retire_object(root_cap);
    retire_object(rb);
    retire_object(wall);
    physics3d::shutdown();
}

}  // namespace

RADICAL_TEST_MAIN() {
    collider_index_rebuild();
    rotated_capsule_bounds();
    mesh_floor();
    convex_mesh();
    exercise();
    dirty_transform_sync();
    pruner_rebuild_and_shear_fast_path();
    layer_filtered_dirty_sync();
    capsule_cast_icalls();
    triangle_mesh_cache_reuse_transforms_and_invalidation();
    u2020_query_icalls();
    mesh_scale_matches_lossy_scale_under_near_unit_rotation();
    auto_sync_flushes_dirty_dynamic_compound_on_disjoint_query();
    physics3d::shutdown();
    return summary("physics3d_queries");
}
