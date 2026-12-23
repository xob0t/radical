// Unity 2020 passes NavMeshPath objects. Unity 6 unwraps m_Ptr and passes the handle directly.
// A path owns only its result, never a scene or a Detour reference.
#include "navigation/navmesh.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "bindings/marshal.h"
#include "core/mutex.h"
#include "scripting/icalls.h"

namespace radical::navigation {
namespace {

using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

// NavMeshTriangulation is a managed value type with three array references in both Unity 2020 and 6.
struct ManagedTriangulation {
    Il2CppArray* vertices;
    Il2CppArray* indices;
    Il2CppArray* areas;
};

template<class T>
Il2CppArray* copy_array(Il2CppClass* element, const std::vector<T>& values) {
    if (!element) return nullptr;
    auto* array = il2cpp::il2cpp_array_new(element, values.size());
    if (array && !values.empty())
        std::memcpy(managed::array_data(array), values.data(), values.size() * sizeof(T));
    return array;
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::CalculateTriangulation_Injected(UnityEngine.AI.NavMeshTriangulation&)",
              void, triangulate, (ManagedTriangulation* result)) {
    if (!result) return;
#ifdef RADICAL_NAVMESH
    const auto mesh = calculate_triangulation();
#else
    const Triangulation mesh;
#endif
    auto* integer = managed::find_class("System", "Int32");
    result->vertices = copy_array(managed::find_class("UnityEngine", "Vector3"), mesh.vertices);
    result->indices = copy_array(integer, mesh.indices);
    result->areas = copy_array(integer, mesh.areas);
}

// DestroyNavMeshPath runs on the finalizer thread. Hold a reference through each call, including
// managed array allocation, even if the managed wrapper becomes unreachable in the meantime.
platform::Mutex path_mutex;
std::unordered_map<intptr_t, std::shared_ptr<Path>> paths;
intptr_t next_id = 0;

std::shared_ptr<Path> lookup(intptr_t id) {
    std::lock_guard<platform::Mutex> guard(path_mutex);
    auto it = paths.find(id);
    return it != paths.end() ? it->second : nullptr;
}

intptr_t handle(Il2CppObject* self) {
    intptr_t id = 0;
    managed::instance_field(self, "m_Ptr", &id);
    return id;
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()", intptr_t, create_path, ()) {
    std::lock_guard<platform::Mutex> guard(path_mutex);
    paths.emplace(++next_id, std::make_shared<Path>());
    return next_id;
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::DestroyNavMeshPath(System.IntPtr)", void, destroy_path, (intptr_t id)) {
    std::lock_guard<platform::Mutex> guard(path_mutex);
    paths.erase(id);
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::ClearCornersInternal_Injected(System.IntPtr)", void, clear, (intptr_t id)) {
    if (auto p = lookup(id)) *p = {};
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::ClearCornersInternal()", void, clear_managed, (Il2CppObject* self)) {
    clear(handle(self));
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::get_status_Injected(System.IntPtr)", int, status, (intptr_t id)) {
    auto p = lookup(id);
    return int(p ? p->status : Status::Invalid);
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::get_status()", int, status_managed, (Il2CppObject* self)) {
    return status(handle(self));
}

int copy_corners(const Path* path, void* dst, size_t capacity) {
    if (!path || !dst) return 0;
    const auto n = std::min(capacity, path->corners.size());
    if (n) std::memcpy(dst, path->corners.data(), n * sizeof(Vector3));
    return int(n);
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::GetCornersNonAlloc(UnityEngine.Vector3[])", int, get_corners,
              (Il2CppObject* self, Il2CppArray* dst)) {
    if (!dst) return 0;
    return copy_corners(lookup(handle(self)).get(), managed::array_data(dst), il2cpp::il2cpp_array_length(dst));
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::CalculateCornersInternal()", Il2CppArray*, corners,
              (Il2CppObject* self)) {
    auto p = lookup(handle(self));
    auto* klass = managed::find_class("UnityEngine", "Vector3");
    if (!klass) return nullptr;
    const size_t n = p ? p->corners.size() : 0;
    auto* result = il2cpp::il2cpp_array_new(klass, n);
    if (result && n) copy_corners(p.get(), managed::array_data(result), n);
    return result;
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::GetCornersNonAlloc_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              int, get_corners_native, (intptr_t id, BlittableArrayWrapper* dst)) {
    if (!dst || dst->size <= 0) return 0;
    return copy_corners(lookup(id).get(), dst->data, dst->size);
}

RADICAL_ICALL("UnityEngine.AI.NavMeshPath::CalculateCornersInternal_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, corners_native, (intptr_t id, BlittableArrayWrapper* dst)) {
    auto p = lookup(id);
    bindings::fill_blittable_array(dst, p ? p->corners.data() : nullptr, p ? p->corners.size() : 0, sizeof(Vector3));
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::SamplePositionFilter_Injected(UnityEngine.Vector3&,UnityEngine.AI.NavMeshHit&,System.Single,System.Int32,System.Int32)",
              bool, sample_filter, (const Vector3* point, Hit* hit, float distance, int type, int mask)) {
    if (!hit) return false;
#ifdef RADICAL_NAVMESH
    if (point) return sample_position(*point, distance, mask, *hit, type);
#endif
    *hit = {};
    return false;
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::SamplePosition_Injected(UnityEngine.Vector3&,UnityEngine.AI.NavMeshHit&,System.Single,System.Int32)",
              bool, sample, (const Vector3* point, Hit* hit, float distance, int mask)) {
    return sample_filter(point, hit, distance, -1, mask);
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::RaycastFilter_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.AI.NavMeshHit&,System.Int32,System.Int32)",
              bool, raycast_filter, (const Vector3* source, const Vector3* target, Hit* hit, int type, int mask)) {
    if (!hit) return false;
#ifdef RADICAL_NAVMESH
    if (source && target) return raycast(*source, *target, mask, *hit, type);
#endif
    *hit = {};
    return false;
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::Raycast_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.AI.NavMeshHit&,System.Int32)",
              bool, raycast_all, (const Vector3* source, const Vector3* target, Hit* hit, int mask)) {
    return raycast_filter(source, target, hit, -1, mask);
}

bool calculate(const Vector3* from, const Vector3* to, int mask, intptr_t id, int type = -1,
               const float* costs = nullptr) {
    auto p = lookup(id);
    if (!p) return false;
#ifdef RADICAL_NAVMESH
    if (from && to) return calculate_path(*from, *to, mask, *p, type, costs);
#endif
    *p = {};
    return false;
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::CalculatePathInternal_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Int32,UnityEngine.AI.NavMeshPath)",
              bool, calculate_managed, (const Vector3* from, const Vector3* to, int mask, Il2CppObject* path)) {
    return calculate(from, to, mask, handle(path));
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::CalculatePathInternal_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Int32,System.IntPtr)",
              bool, calculate_native, (const Vector3* from, const Vector3* to, int mask, intptr_t id)) {
    return calculate(from, to, mask, id);
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::CalculatePathFilterInternal_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.AI.NavMeshPath,System.Int32,System.Int32,System.Single[])",
              bool, calculate_filter, (const Vector3* from, const Vector3* to, Il2CppObject* path, int type, int mask,
                                       Il2CppArray* costs)) {
    const auto* values = costs && il2cpp::il2cpp_array_length(costs) == 32
        ? static_cast<const float*>(managed::array_data(costs)) : nullptr;
    return calculate(from, to, mask, handle(path), type, values);
}

RADICAL_ICALL("UnityEngine.AI.NavMesh::CalculatePathFilterInternal_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.IntPtr,System.Int32,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, calculate_filter_native, (const Vector3* from, const Vector3* to, intptr_t id, int type, int mask,
                                              const ManagedSpanWrapper* costs)) {
    return calculate(from, to, mask, id, type,
                     costs && costs->length == 32 ? static_cast<const float*>(costs->begin) : nullptr);
}

}  // namespace

std::shared_ptr<Path> managed_path(Il2CppObject* object) { return lookup(handle(object)); }

}  // namespace radical::navigation
