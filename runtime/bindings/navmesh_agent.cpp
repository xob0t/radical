#include "navigation/agent.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::navigation {
namespace {

// Unity 2020 passes the wrapper, Unity 6 passes its native pointer.
#ifdef RADICAL_NAVMESH
Agent* agent(Il2CppObject* self) { return object_cast<Agent>(managed::cached_ptr(self)); }
#endif

#define AGENT "UnityEngine.AI.NavMeshAgent::"
#define GET(name, type, expr)                                                                                 \
    RADICAL_ICALL(AGENT "get_" #name "_Injected(System.IntPtr)", type, get_##name, (intptr_t self)) {         \
        auto* a = object_cast<Agent>(self);                                                                   \
        return a ? type(expr) : type{};                                                                       \
    }                                                                                                         \
    RADICAL_ICALL(AGENT "get_" #name "()", type, get_##name##_direct, (Il2CppObject* self)) {                 \
        return get_##name(managed::cached_ptr(self));                                                         \
    }
#define SET(name, type, cs, stmt)                                                                             \
    RADICAL_ICALL(AGENT "set_" #name "_Injected(System.IntPtr," cs ")", void, set_##name,                     \
                  (intptr_t self, type value)) {                                                              \
        if (auto* a = object_cast<Agent>(self)) { stmt; }                                                     \
    }                                                                                                         \
    RADICAL_ICALL(AGENT "set_" #name "(" cs ")", void, set_##name##_direct, (Il2CppObject* self, type value)) { \
        set_##name(managed::cached_ptr(self), value);                                                         \
    }
#define PROP(name, type, cs, member) GET(name, type, a->member) SET(name, type, cs, a->member = value)

PROP(speed, float, "System.Single", settings.speed)
PROP(acceleration, float, "System.Single", settings.acceleration)
PROP(angularSpeed, float, "System.Single", settings.angular_speed)
PROP(stoppingDistance, float, "System.Single", settings.stopping_distance)
PROP(radius, float, "System.Single", settings.radius)
PROP(height, float, "System.Single", settings.height)
PROP(baseOffset, float, "System.Single", settings.base_offset)
PROP(autoBraking, bool, "System.Boolean", settings.auto_braking)
PROP(autoRepath, bool, "System.Boolean", settings.auto_repath)
PROP(autoTraverseOffMeshLink, bool, "System.Boolean", settings.auto_traverse)
PROP(avoidancePriority, int, "System.Int32", settings.avoidance_priority)
PROP(obstacleAvoidanceType, int, "UnityEngine.AI.ObstacleAvoidanceType", settings.avoidance_type)
PROP(agentTypeID, int, "System.Int32", settings.agent_type)
PROP(areaMask, int, "System.Int32", settings.area_mask)
PROP(updateRotation, bool, "System.Boolean", update_rotation)
PROP(updateUpAxis, bool, "System.Boolean", update_up_axis)
GET(updatePosition, bool, a->update_position)
SET(updatePosition, bool, "System.Boolean", a->set_update_position(value))
GET(isOnNavMesh, bool, a->on_mesh())
GET(pathPending, bool, a->pending)
PROP(isStopped, bool, "System.Boolean", stopped)

#ifdef RADICAL_NAVMESH
GET(hasPath, bool, a->reports_path())
GET(isPathStale, bool, a->stale())
GET(pathStatus, int, a->status())
GET(remainingDistance, float, a->remaining_distance())

// Static polygon paths contain no off-mesh links.
RADICAL_ICALL(AGENT "get_isOnOffMeshLink()", bool, on_link, (Il2CppObject*)) { return false; }

RADICAL_ICALL(AGENT "SamplePathPosition(System.Int32,System.Single,UnityEngine.AI.NavMeshHit&)", bool,
              sample_path, (Il2CppObject* self, int mask, float limit, Hit* hit)) {
    auto* a = agent(self);
    return a && hit && a->sample_path(mask, limit, *hit);
}

RADICAL_ICALL(AGENT "SetDestination_Injected(System.IntPtr,UnityEngine.Vector3&)", bool, set_destination_native,
              (intptr_t self, const Vector3* value)) {
    auto* a = object_cast<Agent>(self);
    return a && value && a->set_destination(*value);
}

#define VECTOR_GET(name, expr)                                                                                \
    RADICAL_ICALL(AGENT "get_" #name "_Injected(UnityEngine.Vector3&)", void, get_##name,                      \
                  (Il2CppObject* self, Vector3* out)) {                                                       \
        auto* a = agent(self);                                                                                \
        if (out) *out = a ? (expr) : Vector3{};                                                              \
    }                                                                                                         \
    RADICAL_ICALL(AGENT "get_" #name "_Injected(System.IntPtr,UnityEngine.Vector3&)", void, get_##name##_native, \
                  (intptr_t self, Vector3* out)) {                                                            \
        auto* a = object_cast<Agent>(self);                                                                   \
        if (out) *out = a ? (expr) : Vector3{};                                                              \
    }
VECTOR_GET(velocity, a->velocity)
VECTOR_GET(desiredVelocity, a->desired)
VECTOR_GET(nextPosition, a->next_position())
VECTOR_GET(destination, a->destination())
VECTOR_GET(steeringTarget, a->steering_target())
VECTOR_GET(pathEndPosition, a->path_end())
#undef VECTOR_GET

RADICAL_ICALL(AGENT "set_velocity_Injected(UnityEngine.Vector3&)", void, set_velocity,
              (Il2CppObject* self, const Vector3* value)) {
    if (auto* a = agent(self); a && value) a->set_velocity(*value);
}

RADICAL_ICALL(AGENT "Warp_Injected(System.IntPtr,UnityEngine.Vector3&)", bool, warp_native,
              (intptr_t self, const Vector3* value)) {
    auto* a = object_cast<Agent>(self);
    return a && value && a->warp(*value);
}

RADICAL_ICALL(AGENT "Warp_Injected(UnityEngine.Vector3&)", bool, warp, (Il2CppObject* self, const Vector3* value)) {
    return warp_native(managed::cached_ptr(self), value);
}

RADICAL_ICALL(AGENT "Move_Injected(UnityEngine.Vector3&)", void, move, (Il2CppObject* self, const Vector3* value)) {
    if (auto* a = agent(self); a && value) a->move(*value);
}

RADICAL_ICALL(AGENT "set_nextPosition_Injected(UnityEngine.Vector3&)", void, set_next_position,
              (Il2CppObject* self, const Vector3* value)) {
    if (auto* a = agent(self); a && value) a->set_next_position(*value);
}

RADICAL_ICALL(AGENT "SetDestination_Injected(UnityEngine.Vector3&)", bool, set_destination,
              (Il2CppObject* self, const Vector3* value)) {
    auto* a = agent(self);
    return a && value && a->set_destination(*value);
}

RADICAL_ICALL(AGENT "set_destination_Injected(UnityEngine.Vector3&)", void, assign_destination,
              (Il2CppObject* self, const Vector3* value)) {
    set_destination(self, value);
}

RADICAL_ICALL(AGENT "Stop()", void, stop, (Il2CppObject* self)) {
    set_isStopped_direct(self, true);
}
RADICAL_ICALL(AGENT "Resume()", void, resume, (Il2CppObject* self)) {
    set_isStopped_direct(self, false);
}
RADICAL_ICALL(AGENT "ResetPath()", void, reset_path, (Il2CppObject* self)) {
    if (auto* a = agent(self)) a->reset_path();
}

RADICAL_ICALL(AGENT "CalculatePathInternal_Injected(UnityEngine.Vector3&,UnityEngine.AI.NavMeshPath)", bool,
              calculate, (Il2CppObject* self, const Vector3* value, Il2CppObject* object)) {
    auto* a = agent(self);
    auto path = managed_path(object);
    return a && value && path && a->calculate(*value, *path);
}

RADICAL_ICALL(AGENT "SetPath(UnityEngine.AI.NavMeshPath)", bool, set_path,
              (Il2CppObject* self, Il2CppObject* object)) {
    auto* a = agent(self);
    auto path = managed_path(object);
    return a && path && a->set_path(*path);
}

RADICAL_ICALL(AGENT "CopyPathTo(UnityEngine.AI.NavMeshPath)", void, copy_path,
              (Il2CppObject* self, Il2CppObject* object)) {
    auto* a = agent(self);
    if (auto path = managed_path(object)) *path = a ? a->copy_path() : Path{};
}
#endif

#undef PROP
#undef SET
#undef GET
#undef AGENT

}  // namespace
}  // namespace radical::navigation
