// Unity 2020 PhysicsScene bindings. All loaded levels share the default scene.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>

#include "bindings/box_collider.h"
#include "bindings/direct.h"
#include "bindings/marshal.h"
#include "core/unity_math.h"
#include "physics3d/world.h"
#include "player/active.h"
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

RADICAL_ICALL("UnityEngine.Physics::get_queriesHitBackfaces()", bool, queries_hit_backfaces, ()) {
    return settings().queries_hit_backfaces;
}

RADICAL_ICALL("UnityEngine.Physics::set_queriesHitBackfaces(System.Boolean)", void, set_queries_hit_backfaces, (bool value)) {
    settings().queries_hit_backfaces = value;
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
    const bool backfaces = settings().queries_hit_backfaces;
    auto result = sphere ? scene->sweep(*sphere, Pose{ray->origin}, ray->direction, distance, layers,
                                        InitialOverlap::Exclude, backfaces)
                         : scene->raycast(ray->origin, ray->direction, distance, layers,
                                          InitialOverlap::Exclude, backfaces);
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
                                query_mask(mask, interaction), InitialOverlap::Exclude,
                                settings().queries_hit_backfaces);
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

bool make_capsule_query(const Vector3& p1, const Vector3& p2, float radius, Shape& shape, Pose& pose) {
    if (!(radius > 0.f) || !std::isfinite(radius)) return false;
    if (!std::isfinite(p1.x) || !std::isfinite(p1.y) || !std::isfinite(p1.z) ||
        !std::isfinite(p2.x) || !std::isfinite(p2.y) || !std::isfinite(p2.z))
        return false;
    const Vector3 diff{p2.x - p1.x, p2.y - p1.y, p2.z - p1.z};
    const Vector3 center{0.5f * (p1.x + p2.x), 0.5f * (p1.y + p2.y), 0.5f * (p1.z + p2.z)};
    const float len = unity_math::length(diff);
    if (len <= 1e-6f) {
        shape = Sphere{radius};
        pose = Pose{center, {0, 0, 0, 1}};
    } else {
        shape = Capsule{radius, 0.5f * len};
        pose = Pose{center, unity_math::from_to({0, 1, 0}, diff)};
    }
    return true;
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Query_CapsuleCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_capsule_cast, (const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius,
                                           const Vector3* direction, float distance, RaycastHit* hit,
                                           int32_t mask, int32_t interaction)) {
    if (hit) *hit = {};
    if (!physics_scene_valid(handle) || !p1 || !p2 || !direction || !mask || !(distance > 0)) return false;
    Shape shape;
    Pose pose;
    if (!make_capsule_query(*p1, *p2, radius, shape, pose)) return false;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return false;
    auto result = scene->sweep(shape, pose, *direction, cast_distance(distance),
                               query_mask(mask, interaction), InitialOverlap::Exclude,
                               settings().queries_hit_backfaces);
    if (!result) return false;
    const auto value = payload(*result);
    if (!value.collider) return false;
    if (hit) *hit = value;
    return true;
}

std::vector<RaycastHit> capsule_cast_all(const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius,
                                         const Vector3* direction, float distance, int32_t mask, int32_t interaction) {
    std::vector<RaycastHit> values;
    if (!physics_scene_valid(handle) || !p1 || !p2 || !direction || !mask || !(distance > 0)) return values;
    Shape shape;
    Pose pose;
    if (!make_capsule_query(*p1, *p2, radius, shape, pose)) return values;
    const auto* scene = query_scene(uint32_t(mask));
    if (scene) {
        scene->sweep_all(shape, pose, *direction, cast_distance(distance), query_mask(mask, interaction),
            InitialOverlap::Exclude,
            [](void* ctx, const Hit& hit) {
                auto value = payload(hit);
                if (value.collider) static_cast<std::vector<RaycastHit>*>(ctx)->push_back(value);
                return true;
            }, &values, settings().queries_hit_backfaces);
    }
    return values;
}

RADICAL_ICALL("UnityEngine.Physics::Query_CapsuleCastAll_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, physics_capsule_cast_all_native,
              (const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius, const Vector3* direction,
               float distance, int32_t mask, int32_t interaction, managed::BlittableArrayWrapper* out)) {
    bindings::fill_blittable_array(out, capsule_cast_all(handle, p1, p2, radius, direction, distance, mask, interaction));
}

RADICAL_ICALL("UnityEngine.Physics::Query_CapsuleCastAll_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              Il2CppArray*, physics_capsule_cast_all,
              (const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius, const Vector3* direction,
               float distance, int32_t mask, int32_t interaction)) {
    auto values = capsule_cast_all(handle, p1, p2, radius, direction, distance, mask, interaction);
    auto* k = managed::find_class("UnityEngine", "RaycastHit");
    auto* result = k ? il2cpp::il2cpp_array_new(k, values.size()) : nullptr;
    if (result && !values.empty())
        std::memcpy(managed::array_data(result), values.data(), values.size() * sizeof(RaycastHit));
    return result;
}

int32_t capsule_cast_nonalloc_impl(const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius,
                                   const Vector3* direction, RaycastHit* dst, uint32_t capacity, float distance,
                                   int32_t mask, int32_t interaction) {
    if (!physics_scene_valid(handle) || !p1 || !p2 || !direction || !dst || !capacity || !mask || !(distance > 0))
        return 0;
    Shape shape;
    Pose pose;
    if (!make_capsule_query(*p1, *p2, radius, shape, pose)) return 0;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return 0;
    struct Buffer { RaycastHit* values; uint32_t capacity, count; };
    Buffer out{dst, capacity, 0};
    scene->sweep_all(shape, pose, *direction, cast_distance(distance), query_mask(mask, interaction),
        InitialOverlap::Exclude,
        [](void* ctx, const Hit& hit) {
            auto& buffer = *static_cast<Buffer*>(ctx);
            auto value = payload(hit);
            if (value.collider) buffer.values[buffer.count++] = value;
            return buffer.count < buffer.capacity;
        }, &out, settings().queries_hit_backfaces);
    return int32_t(out.count);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_CapsuleCastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,UnityEngine.RaycastHit[],System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              int32_t, physics_capsule_cast_nonalloc,
              (const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius, const Vector3* direction,
               Il2CppArray* results, float distance, int32_t mask, int32_t interaction)) {
    if (!results) return 0;
    return capsule_cast_nonalloc_impl(handle, p1, p2, radius, direction,
                                      static_cast<RaycastHit*>(managed::array_data(results)),
                                      il2cpp::il2cpp_array_length(results), distance, mask, interaction);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_CapsuleCastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              int32_t, physics_capsule_cast_nonalloc_native,
              (const int32_t* handle, const Vector3* p1, const Vector3* p2, float radius, const Vector3* direction,
               managed::ManagedSpanWrapper* results, float distance, int32_t mask, int32_t interaction)) {
    if (!results || !results->begin || results->length <= 0) return 0;
    return capsule_cast_nonalloc_impl(handle, p1, p2, radius, direction,
                                      static_cast<RaycastHit*>(results->begin), uint32_t(results->length),
                                      distance, mask, interaction);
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
            }, &values, settings().queries_hit_backfaces);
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

bool finite_vec3(const Vector3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool finite_quat(const Quaternion& q) {
    return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
}

bool make_box_query(const Vector3& center, const Vector3& half_extents, const Quaternion& orientation,
                    Shape& shape, Pose& pose) {
    if (!finite_vec3(center) || !finite_vec3(half_extents) || !finite_quat(orientation)) return false;
    if (!(half_extents.x > 0.f) || !(half_extents.y > 0.f) || !(half_extents.z > 0.f)) return false;
    shape = Box{half_extents};
    pose = Pose{center, unity_math::qnormalize(orientation)};
    return true;
}

bool overlap_any(const int32_t* handle, const Shape& shape, const Pose& pose, int32_t mask, int32_t interaction) {
    if (!physics_scene_valid(handle) || !mask) return false;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return false;
    bool found = false;
    scene->overlap_all(shape, pose, query_mask(mask, interaction),
        [](void* ctx, const Hit& hit) {
            if (collider_instance_id(hit)) {
                *static_cast<bool*>(ctx) = true;
                return false;
            }
            return true;
        }, &found);
    return found;
}

RADICAL_ICALL("UnityEngine.Physics::CheckBox_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_check_box,
              (const int32_t* handle, const Vector3* center, const Vector3* half_extents, const Quaternion* orientation,
               int32_t mask, int32_t interaction)) {
    if (!center || !half_extents || !orientation) return false;
    Shape shape;
    Pose pose;
    if (!make_box_query(*center, *half_extents, *orientation, shape, pose)) return false;
    return overlap_any(handle, shape, pose, mask, interaction);
}

RADICAL_ICALL("UnityEngine.Physics::CheckSphere_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_check_sphere,
              (const int32_t* handle, const Vector3* center, float radius, int32_t mask, int32_t interaction)) {
    if (!center || !finite_vec3(*center) || !(radius > 0.f) || !std::isfinite(radius)) return false;
    return overlap_any(handle, Sphere{radius}, Pose{*center}, mask, interaction);
}

RADICAL_ICALL("UnityEngine.Physics::CheckCapsule_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_check_capsule,
              (const int32_t* handle, const Vector3* start, const Vector3* end, float radius, int32_t mask,
               int32_t interaction)) {
    if (!start || !end) return false;
    Shape shape;
    Pose pose;
    if (!make_capsule_query(*start, *end, radius, shape, pose)) return false;
    return overlap_any(handle, shape, pose, mask, interaction);
}

RADICAL_ICALL("UnityEngine.Physics::OverlapBox_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              Il2CppArray*, physics_overlap_box,
              (const int32_t* handle, const Vector3* center, const Vector3* half_extents, const Quaternion* orientation,
               int32_t mask, int32_t interaction)) {
    std::vector<int32_t> ids;
    Shape shape;
    Pose pose;
    if (physics_scene_valid(handle) && center && half_extents && orientation && mask &&
        make_box_query(*center, *half_extents, *orientation, shape, pose)) {
        if (const auto* scene = query_scene(uint32_t(mask))) {
            scene->overlap_all(shape, pose, query_mask(mask, interaction), [](void* ctx, const Hit& hit) {
                if (auto id = collider_instance_id(hit)) static_cast<std::vector<int32_t>*>(ctx)->push_back(id);
                return true;
            }, &ids);
        }
    }
    auto* k = managed::find_class("UnityEngine", "Collider");
    auto* result = k ? il2cpp::il2cpp_array_new(k, ids.size()) : nullptr;
    if (!result) return nullptr;
    auto** entries = static_cast<Il2CppObject**>(managed::array_data(result));
    for (size_t i = 0; i < ids.size(); ++i)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(result), &entries[i],
                           managed::wrapper_of(find_object(ids[i])));
    return result;
}

RADICAL_ICALL("UnityEngine.PhysicsScene::OverlapBoxNonAlloc_Internal_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Collider[],UnityEngine.Quaternion&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              int32_t, physics_overlap_box_nonalloc,
              (const int32_t* handle, const Vector3* center, const Vector3* half_extents, Il2CppArray* results,
               const Quaternion* orientation, int32_t mask, int32_t interaction)) {
    if (!physics_scene_valid(handle) || !center || !half_extents || !results || !orientation || !mask) return 0;
    const auto capacity = il2cpp::il2cpp_array_length(results);
    if (!capacity) return 0;
    Shape shape;
    Pose pose;
    if (!make_box_query(*center, *half_extents, *orientation, shape, pose)) return 0;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return 0;
    struct Buffer { std::vector<int32_t> ids; uint32_t capacity; };
    Buffer out{{}, capacity};
    out.ids.reserve(std::min<uint32_t>(capacity, 32));
    scene->overlap_all(shape, pose, query_mask(mask, interaction),
        [](void* ctx, const Hit& hit) {
            auto& buf = *static_cast<Buffer*>(ctx);
            if (auto id = collider_instance_id(hit)) buf.ids.push_back(id);
            return buf.ids.size() < buf.capacity;
        }, &out);
    auto** entries = static_cast<Il2CppObject**>(managed::array_data(results));
    for (size_t i = 0; i < out.ids.size(); ++i)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(results), &entries[i],
                           managed::wrapper_of(find_object(out.ids[i])));
    return int32_t(out.ids.size());
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Query_BoxCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_box_cast,
              (const int32_t* handle, const Vector3* center, const Vector3* half_extents, const Vector3* direction,
               const Quaternion* orientation, float distance, RaycastHit* hit, int32_t mask, int32_t interaction)) {
    if (hit) *hit = {};
    if (!physics_scene_valid(handle) || !center || !half_extents || !direction || !orientation || !mask ||
        !(distance > 0))
        return false;
    Shape shape;
    Pose pose;
    if (!make_box_query(*center, *half_extents, *orientation, shape, pose)) return false;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return false;
    auto result = scene->sweep(shape, pose, *direction, cast_distance(distance),
                               query_mask(mask, interaction), InitialOverlap::Exclude,
                               settings().queries_hit_backfaces);
    if (!result) return false;
    const auto value = payload(*result);
    if (!value.collider) return false;
    if (hit) *hit = value;
    return true;
}

int32_t raycast_nonalloc_impl(const int32_t* handle, const Ray* ray, RaycastHit* dst, uint32_t capacity,
                              float distance, int32_t mask, int32_t interaction) {
    if (!physics_scene_valid(handle) || !ray || !dst || !capacity || !mask || !(distance > 0)) return 0;
    const auto* scene = query_scene(uint32_t(mask));
    if (!scene) return 0;
    struct Buffer { RaycastHit* values; uint32_t capacity, count; };
    Buffer out{dst, capacity, 0};
    scene->raycast_all(ray->origin, ray->direction, cast_distance(distance), query_mask(mask, interaction),
        InitialOverlap::Exclude,
        [](void* ctx, const Hit& hit) {
            auto& buffer = *static_cast<Buffer*>(ctx);
            auto value = payload(hit);
            if (value.collider) buffer.values[buffer.count++] = value;
            return buffer.count < buffer.capacity;
        }, &out, settings().queries_hit_backfaces);
    return int32_t(out.count);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_RaycastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,UnityEngine.RaycastHit[],System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              int32_t, physics_raycast_nonalloc,
              (const int32_t* handle, const Ray* ray, Il2CppArray* results, float distance, int32_t mask,
               int32_t interaction)) {
    if (!results) return 0;
    return raycast_nonalloc_impl(handle, ray, static_cast<RaycastHit*>(managed::array_data(results)),
                                 il2cpp::il2cpp_array_length(results), distance, mask, interaction);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_RaycastNonAlloc_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              int32_t, physics_raycast_nonalloc_native,
              (const int32_t* handle, const Ray* ray, managed::ManagedSpanWrapper* results, float distance,
               int32_t mask, int32_t interaction)) {
    if (!results || !results->begin || results->length <= 0) return 0;
    return raycast_nonalloc_impl(handle, ray, static_cast<RaycastHit*>(results->begin), uint32_t(results->length),
                                 distance, mask, interaction);
}

Behaviour* as_collider(Object* obj) {
    if (auto* c = fast_object_cast<BoxCollider>(obj)) return c;
    if (auto* c = fast_object_cast<SphereCollider>(obj)) return c;
    if (auto* c = fast_object_cast<CapsuleCollider>(obj)) return c;
    if (auto* c = fast_object_cast<MeshCollider>(obj)) return c;
    return fast_object_cast<CharacterController>(obj);
}

RADICAL_ICALL("UnityEngine.Collider::Raycast_Injected(System.IntPtr,UnityEngine.Ray&,System.Single,System.Boolean&,UnityEngine.RaycastHit&)",
              void, collider_raycast_native,
              (intptr_t self, const Ray* ray, float max_distance, bool* has_hit, RaycastHit* ret)) {
    if (has_hit) *has_hit = false;
    if (ret) *ret = {};
    auto* c = as_collider(object_from_ptr(self));
    if (!c || c->is_destroyed() || !c->enabled || !c->game_object || !player::active_in_hierarchy(c->game_object) ||
        unsigned(c->game_object->layer) >= 32 || !ray || !(max_distance > 0.f))
        return;
    const uint32_t layer_bit = 1u << c->game_object->layer;
    const auto* scene = query_scene(layer_bit);
    if (!scene) return;
    struct State {
        uint32_t target_creation;
        bool found = false;
        Hit best{};
    };
    State state{c->creation};
    scene->raycast_all(ray->origin, ray->direction, cast_distance(max_distance), QueryMask{layer_bit, layer_bit},
        InitialOverlap::Exclude,
        [](void* ctx, const Hit& hit) {
            auto& s = *static_cast<State*>(ctx);
            if (hit.collider == s.target_creation && (!s.found || hit.distance < s.best.distance)) {
                s.best = hit;
                s.found = true;
            }
            return true;
        }, &state, settings().queries_hit_backfaces);
    if (!state.found) return;
    const auto value = payload(state.best);
    if (!value.collider) return;
    if (has_hit) *has_hit = true;
    if (ret) *ret = value;
}

RADICAL_DIRECT_VOID4("UnityEngine.Collider::Raycast_Injected(UnityEngine.Ray&,System.Single,System.Boolean&,UnityEngine.RaycastHit&)",
                     collider_raycast, collider_raycast_native, const Ray*, float, bool*, RaycastHit*)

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
        }, &out, settings().queries_hit_backfaces);
    return int32_t(out.count);
}

}  // namespace
}  // namespace radical::physics3d
