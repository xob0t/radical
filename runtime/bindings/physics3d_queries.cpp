// Unity 2020 PhysicsScene bindings. All loaded levels share the default scene.
#include <cstddef>
#include <cstring>
#include <limits>

#include "bindings/marshal.h"
#include "physics3d/world.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::physics3d {
namespace {

constexpr int32_t default_scene = 0;

struct Ray {
    Vector3 origin, direction;
};

struct RaycastHit {
    Vector3 point, normal;
    uint32_t face_id;
    float distance;
    Vector2 uv;
    int32_t collider;
};
static_assert(sizeof(Ray) == 24 && sizeof(RaycastHit) == 44);
static_assert(offsetof(RaycastHit, distance) == 28 && offsetof(RaycastHit, collider) == 40);

RADICAL_ICALL("UnityEngine.Physics::get_defaultPhysicsScene_Injected(UnityEngine.PhysicsScene&)", void,
              physics_default_scene, (int32_t* ret)) {
    if (ret) *ret = default_scene;
}

RADICAL_ICALL("UnityEngine.PhysicsSceneExtensions::GetPhysicsScene_Internal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.PhysicsScene&)",
              void, physics_scene_for_level, (const int32_t*, int32_t* ret)) {
    physics_default_scene(ret);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::IsValid_Internal_Injected(UnityEngine.PhysicsScene&)", bool,
              physics_scene_valid, (const int32_t* scene)) {
    return scene && *scene == default_scene;
}

RADICAL_ICALL("UnityEngine.PhysicsScene::IsEmpty_Internal_Injected(UnityEngine.PhysicsScene&)", bool,
              physics_scene_empty, (const int32_t* scene)) {
    const auto* current = physics_scene_valid(scene) ? query_scene() : nullptr;
    return !current || current->empty();
}

float cast_distance(float distance) {
    return distance == std::numeric_limits<float>::infinity() ? std::numeric_limits<float>::max() : distance;
}

RaycastHit payload(const Hit& hit) {
    return {hit.point, hit.normal, ~0u, hit.distance, {}, collider_instance_id(hit)};
}

RADICAL_ICALL("UnityEngine.Physics::get_queriesHitTriggers()", bool, queries_hit_triggers, ()) {
    return settings().queries_hit_triggers;
}

RADICAL_ICALL("UnityEngine.Physics::set_queriesHitTriggers(System.Boolean)", void, set_queries_hit_triggers, (bool value)) {
    settings().queries_hit_triggers = value;
}

QueryMask query_mask(uint32_t layers, int32_t interaction) {
    // QueryTriggerInteraction.UseGlobal = 0, Ignore = 1, Collide = 2.
    const bool include = interaction == 2 || (interaction == 0 && settings().queries_hit_triggers);
    return {layers, include ? layers : 0};
}

bool cast(const int32_t* handle, const Ray* ray, const Sphere* sphere, float distance, int32_t mask,
          int32_t interaction, RaycastHit* hit) {
    if (hit) *hit = {};
    if (!physics_scene_valid(handle) || !ray || !mask || !(distance > 0)) return false;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return false;
    // Unity defaults to positive infinity. PhysX requires a finite length.
    distance = cast_distance(distance);
    const auto layers = query_mask(mask, interaction);
    auto result = sphere ? scene->sweep(*sphere, Pose{ray->origin}, ray->direction, distance, layers, InitialOverlap::Exclude)
                         : scene->raycast(ray->origin, ray->direction, distance, layers, InitialOverlap::Exclude);
    if (!result) return false;
    const auto value = payload(*result);
    if (!value.collider) return false;
    if (hit) *hit = value;
    return true;
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_RaycastTest_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_raycast_test, (const int32_t* scene, const Ray* ray, float distance,
                                           int32_t mask, int32_t interaction)) {
    if (!physics_scene_valid(scene) || !ray || !mask || !(distance > 0)) return false;
    const auto* current = query_scene(uint32_t(mask));
    if (!current) return false;
    return current->raycast_any(ray->origin, ray->direction, cast_distance(distance),
                                query_mask(mask, interaction), InitialOverlap::Exclude);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_raycast, (const int32_t* scene, const Ray* ray, float distance, RaycastHit* hit,
                                     int32_t mask, int32_t interaction)) {
    return cast(scene, ray, nullptr, distance, mask, interaction, hit);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Query_SphereCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_sphere_cast, (const int32_t* scene, const Vector3* origin, float radius,
                                         const Vector3* direction, float distance, RaycastHit* hit,
                                         int32_t mask, int32_t interaction)) {
    if (!origin || !direction) {
        if (hit) *hit = {};
        return false;
    }
    const Ray ray{*origin, *direction};
    const Sphere sphere{radius};
    return cast(scene, &ray, &sphere, distance, mask, interaction, hit);
}

// Allocating calls return an empty managed array on a miss. Delay allocation
// and wrapper creation until PhysX has returned from its query callbacks.
std::vector<RaycastHit> raycast_all(const int32_t* handle, const Ray* ray, float distance,
                                    int32_t mask, int32_t interaction) {
    std::vector<RaycastHit> values;
    const auto* scene = physics_scene_valid(handle) && ray && mask ? query_scene(uint32_t(mask)) : nullptr;
    if (scene) {
        scene->raycast_all(ray->origin, ray->direction, cast_distance(distance), query_mask(mask, interaction),
            InitialOverlap::Exclude,
            [](void* ctx, const Hit& hit) {
                auto value = payload(hit);
                if (value.collider) static_cast<std::vector<RaycastHit>*>(ctx)->push_back(value);
                return true;
            }, &values);
    }
    return values;
}

RADICAL_ICALL("UnityEngine.Physics::Internal_RaycastAll_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics_raycast_all_native, (const int32_t* handle, const Ray* ray, float distance,
                                                  int32_t mask, int32_t interaction, managed::BlittableArrayWrapper* out)) {
    bindings::fill_blittable_array(out, raycast_all(handle, ray, distance, mask, interaction));
}

RADICAL_ICALL("UnityEngine.Physics::Internal_RaycastAll_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              Il2CppArray*, physics_raycast_all, (const int32_t* handle, const Ray* ray, float distance,
                                                  int32_t mask, int32_t interaction)) {
    auto values = raycast_all(handle, ray, distance, mask, interaction);
    auto* k = managed::find_class("UnityEngine", "RaycastHit");
    auto* result = k ? il2cpp::il2cpp_array_new(k, values.size()) : nullptr;
    if (result && !values.empty())
        std::memcpy(managed::array_data(result), values.data(), values.size() * sizeof(RaycastHit));
    return result;
}

RADICAL_ICALL("UnityEngine.Physics::OverlapSphere_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              Il2CppArray*, physics_overlap_sphere, (const int32_t* handle, const Vector3* center, float radius,
                                                     int32_t mask, int32_t interaction)) {
    std::vector<int32_t> ids;
    const auto* scene = physics_scene_valid(handle) && center && mask ? query_scene(uint32_t(mask)) : nullptr;
    if (scene) {
        scene->overlap_all(Sphere{radius}, Pose{*center}, query_mask(mask, interaction), [](void* ctx, const Hit& hit) {
            if (auto id = collider_instance_id(hit)) static_cast<std::vector<int32_t>*>(ctx)->push_back(id);
            return true;
        }, &ids);
    }
    auto* k = managed::find_class("UnityEngine", "Collider");
    auto* result = k ? il2cpp::il2cpp_array_new(k, ids.size()) : nullptr;
    if (!result) return nullptr;
    auto** entries = static_cast<Il2CppObject**>(managed::array_data(result));
    for (size_t i = 0; i < ids.size(); ++i)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(result), &entries[i], managed::wrapper_of(find_object(ids[i])));
    return result;
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_SphereCastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,UnityEngine.RaycastHit[],System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              int32_t, physics_sphere_cast_nonalloc, (const int32_t* handle, const Vector3* origin, float radius,
                                                       const Vector3* direction, Il2CppArray* results, float distance,
                                                       int32_t mask, int32_t interaction)) {
    if (!physics_scene_valid(handle) || !origin || !direction || !results || !mask) return 0;
    const auto capacity = il2cpp::il2cpp_array_length(results);
    const auto* scene = capacity ? query_scene(uint32_t(mask)) : nullptr;
    if (!scene) return 0;
    struct Buffer { RaycastHit* values; uint32_t capacity, count; };
    Buffer out{static_cast<RaycastHit*>(managed::array_data(results)), capacity, 0};
    scene->sweep_all(Sphere{radius}, Pose{*origin}, *direction, cast_distance(distance), query_mask(mask, interaction),
        InitialOverlap::Exclude,
        [](void* ctx, const Hit& hit) {
            auto& buffer = *static_cast<Buffer*>(ctx);
            auto value = payload(hit);
            if (value.collider) buffer.values[buffer.count++] = value;
            return buffer.count < buffer.capacity;
        }, &out);
    return int32_t(out.count);
}

}  // namespace
}  // namespace radical::physics3d
