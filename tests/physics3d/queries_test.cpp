// Exercise the Unity 2020 injected signatures without loading a managed runtime.
#include <cmath>
#include <cstring>

#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "test_assert.h"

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

void exercise() {
    auto get = test_icall<void (*)(int32_t*)>("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)");
    auto for_level = test_icall<void (*)(const int32_t*, int32_t*)>(
        "UnityEngine.PhysicsSceneExtensions::GetPhysicsScene_Internal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.PhysicsScene&)");
    auto valid = test_icall<bool (*)(const int32_t*)>(
        "UnityEngine.PhysicsScene::IsValid_Internal_Injected(UnityEngine.PhysicsScene&)");
    auto empty = test_icall<bool (*)(const int32_t*)>(
        "UnityEngine.PhysicsScene::IsEmpty_Internal_Injected(UnityEngine.PhysicsScene&)");
    auto sync = test_icall<void (*)()>("UnityEngine.Physics::SyncTransforms()");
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
    box(2, 2)->is_trigger = true;
    physics3d::settings().layers.fill(0);
    Hit hit{};
    expect(raycast(&scene, &ray, INFINITY, &hit, -1, 0) && !empty(&scene),
           "first ray sees solids without a controller or fixed step");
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
    expect(empty(&scene) && !test(&scene, &ray, 10, -1, 0), "disabled boxes and triggers leave no solid geometry");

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
}

}  // namespace

int main() {
    exercise();
    physics3d::shutdown();
    return summary("physics3d_queries");
}
