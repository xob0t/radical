// Unity 2020 PhysicsScene bindings. All loaded levels share the default scene.
#include <cstddef>
#include <limits>

#include "physics3d/world.h"
#include "scripting/icalls.h"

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

// Only solid boxes are synchronized. QueryTriggerInteraction has no effect on these.
bool cast(const int32_t* handle, const Ray* ray, const Sphere* sphere, float distance, int32_t mask, RaycastHit* hit) {
    if (hit) *hit = {};
    if (!physics_scene_valid(handle) || !ray || !mask || !(distance > 0)) return false;
    const auto* scene = query_scene();
    if (!scene) return false;
    // Unity defaults to positive infinity. PhysX requires a finite length.
    if (distance == std::numeric_limits<float>::infinity()) distance = std::numeric_limits<float>::max();
    auto result = sphere ? scene->sweep(*sphere, Pose{ray->origin}, ray->direction, distance, mask, InitialOverlap::Exclude)
                         : scene->raycast(ray->origin, ray->direction, distance, mask, InitialOverlap::Exclude);
    if (!result) return false;
    const auto id = collider_instance_id(result->body);
    if (!id) return false;
    if (hit) *hit = {result->point, result->normal, ~0u, result->distance, {}, id};
    return true;
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_RaycastTest_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_raycast_test, (const int32_t* scene, const Ray* ray, float distance, int32_t mask, int32_t)) {
    return cast(scene, ray, nullptr, distance, mask, nullptr);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_raycast, (const int32_t* scene, const Ray* ray, float distance, RaycastHit* hit,
                                     int32_t mask, int32_t)) {
    return cast(scene, ray, nullptr, distance, mask, hit);
}

RADICAL_ICALL("UnityEngine.PhysicsScene::Query_SphereCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)",
              bool, physics_sphere_cast, (const int32_t* scene, const Vector3* origin, float radius,
                                         const Vector3* direction, float distance, RaycastHit* hit, int32_t mask, int32_t)) {
    if (!origin || !direction) {
        if (hit) *hit = {};
        return false;
    }
    const Ray ray{*origin, *direction};
    const Sphere sphere{radius};
    return cast(scene, &ray, &sphere, distance, mask, hit);
}

}  // namespace
}  // namespace radical::physics3d
