#include <cstring>

#include "core/unity_math.h"
#include "navigation/agent.h"
#include "navigation/obstacle.h"
#include "navigation/surface.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::navigation;
using namespace radical::test;

namespace {

// A single sloping quad, rising one unit per four along +Z. Exercise the same tile reader as a scene load.
std::shared_ptr<Surface> ramp() {
    Bake bake;
    bake.radius = 0.5f;
    bake.height = 2;
    bake.climb = 0.3f;
    bake.tile_size = 8;
    bake.cell_size = 1;
    auto& bytes = bake.tiles.emplace_back();
    auto append = [&](auto value) {
        auto* p = reinterpret_cast<const uint8_t*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    for (int i : {DT_NAVMESH_MAGIC, 16, 0, 0, 0, 1, 4, 1, 0, 2, 0}) append(i);
    for (int i : {0, 0, 0, 8, 2, 8, 1}) append(float(i));
    for (int i : {0, 0, 0, 0, 2, 8, 8, 2, 8, 8, 0, 0}) append(float(i));
    for (int i : {0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0, 0}) append(uint16_t(i));
    for (int i : {1, 4, 0, 0}) append(i);
    for (int i : {0, 2, 0, 1, 2, 5, 0, 2, 3, 20}) append(uint16_t(i));
    return decode(bake);
}

struct Actor {
    Transform transform;
    Agent a;
    GameObject go;
    // Before managed initialization the m_CachedPtr offset is zero.
    intptr_t ptr = intptr_t(&a);
    Il2CppObject* self = reinterpret_cast<Il2CppObject*>(&ptr);

    Actor() {
        go.add_component(&transform);
        go.add_component(&a);
        transform.set_position({1, 1, 4});
    }
};

void direct_calls() {
    Actor actor;
    auto* self = actor.self;
    auto on_mesh = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AI.NavMeshAgent::get_isOnNavMesh()");
    auto pending = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AI.NavMeshAgent::get_pathPending()");
    auto warp = test_icall<bool (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.AI.NavMeshAgent::Warp_Injected(UnityEngine.Vector3&)");
    auto set_speed = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.AI.NavMeshAgent::set_speed(System.Single)");
    auto set_rotation = test_icall<void (*)(Il2CppObject*, bool)>(
        "UnityEngine.AI.NavMeshAgent::set_updateRotation(System.Boolean)");
    auto set_velocity = test_icall<void (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.AI.NavMeshAgent::set_velocity_Injected(UnityEngine.Vector3&)");
    auto get_velocity = test_icall<void (*)(Il2CppObject*, Vector3*)>(
        "UnityEngine.AI.NavMeshAgent::get_velocity_Injected(UnityEngine.Vector3&)");
    auto destination = test_icall<bool (*)(Il2CppObject*, const Vector3*)>(
        "UnityEngine.AI.NavMeshAgent::SetDestination_Injected(UnityEngine.Vector3&)");
    if (g_failures) return;
    check(on_mesh(self), "active agent placed on ramp");
    const Vector3 start{2, 1, 4}, far{30, 0, 4}, goal{7, 1, 4};
    check(warp(self, &start) && !warp(self, &far), "Warp accepts near and rejects distant positions");
    expect_near(actor.transform.position().x, 2, 1e-5, "failed Warp kept the old position");
    set_speed(self, 2);
    set_rotation(self, false);
    check(destination(self, &goal) && pending(self), "destination pending until AIUpdate");
    update_agents(0.25f);
    check(!pending(self) && actor.a.has_path(), "path resolved");
    expect_near(actor.transform.position().x, 2, 1e-5, "first tick plans motion");
    update_agents(0.25f);
    expect_near(actor.transform.position().x, 2.5, 1e-5, "speed and scaled time control travel");
    expect_near(actor.transform.rotation().y, 0, 1e-5, "rotation disabled");
    Vector3 v{};
    get_velocity(self, &v);
    expect_near(v.x, 2, 1e-5, "simulated velocity");
    check(warp(self, &start) && !actor.a.has_path(), "Warp clears the route");
    const Vector3 manual{0, 0, 4};
    set_velocity(self, &manual);
    get_velocity(self, &v);
    expect_near(v.z, 0, 1e-5, "velocity write waits for simulation");
    update_agents(0.25f);
    get_velocity(self, &v);
    expect_near(v.z, 4, 1e-5, "manual velocity overrides speed");
    expect_near(v.y, 1, 1e-5, "surface projection gives vertical velocity");
    expect_near(actor.transform.position().y, 1.25, 1e-5, "manual movement follows ramp");
}

void paused_projection() {
    Actor placed, moved, warped;
    placed.transform.set_position({1, 1.5f, 4});
    update_agents(0);
    check(placed.a.on_mesh(), "paused scene agent bound");
    expect_near(placed.a.position.y, 1, 1e-5, "paused nextPosition already on ramp");
    expect_near(placed.transform.position().y, 1.5, 1e-5, "paused scene keeps authored height");

    auto next = test_icall<void (*)(Il2CppObject*, Vector3*)>(
        "UnityEngine.AI.NavMeshAgent::get_nextPosition_Injected(UnityEngine.Vector3&)");
    if (!next) return;
    moved.transform.set_position({3, 0.25f, 6});
    Vector3 value{};
    next(moved.self, &value);
    expect_near(value.y, 1.5, 1e-5, "nextPosition reads a scripted transform edit immediately");
    check(warped.a.warp({4, 1.75f, 2}), "Warp works while paused");
    expect_near(warped.transform.position().x, 4, 1e-5, "Warp immediately places the transform");
    expect_near(warped.a.position.y, 0.5, 1e-5, "Warp projects the simulation position");
    for (int i = 0; i < 2; ++i) {
        sync_agents();
        update_agents(0);
    }
    expect_near(placed.transform.position().y, 1.5, 1e-5, "additional paused ticks keep the scene pose");
    expect_near(moved.transform.position().y, 0.25, 1e-5, "paused sync keeps the script pose");
    expect_near(warped.transform.position().y, 1.75, 1e-5, "paused sync keeps the Warp pose");
    update_agents(0.02f);
    expect_near(placed.transform.position().y, 1, 1e-5, "first advancing tick places scene agent");
    expect_near(moved.transform.position().y, 1.5, 1e-5, "first advancing tick projects scripted move");
    expect_near(warped.transform.position().y, 0.5, 1e-5, "first advancing tick projects Warp");

    warped.a.set_update_position(false);
    check(warped.a.warp({5, 1.75f, 4}), "Warp still places a decoupled transform");
    update_agents(0.02f);
    expect_near(warped.transform.position().y, 1.75, 1e-5, "decoupled transform keeps the Warp height");
    expect_near(warped.a.position.y, 1, 1e-5, "decoupled simulation follows the ramp");
}

void path_bindings() {
    // A minimal managed NavMeshPath exposing only m_Ptr. Exercise the actual Unity 2020 call signatures.
    auto create = test_icall<intptr_t (*)()>("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()");
    auto destroy = test_icall<void (*)(intptr_t)>("UnityEngine.AI.NavMeshPath::DestroyNavMeshPath(System.IntPtr)");
    auto calculate = test_icall<bool (*)(Il2CppObject*, const Vector3*, Il2CppObject*)>(
        "UnityEngine.AI.NavMeshAgent::CalculatePathInternal_Injected(UnityEngine.Vector3&,UnityEngine.AI.NavMeshPath)");
    auto assign = test_icall<bool (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.AI.NavMeshAgent::SetPath(UnityEngine.AI.NavMeshPath)");
    auto copy = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.AI.NavMeshAgent::CopyPathTo(UnityEngine.AI.NavMeshPath)");
    if (g_failures) return;
    Actor actor;
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) { return reinterpret_cast<Il2CppClass*>(o); };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* c, const char* field) {
        return std::strcmp(field, "m_Ptr") ? nullptr : reinterpret_cast<FieldInfo*>(c);
    };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* o, FieldInfo*, void* out) {
        std::memcpy(out, o, sizeof(intptr_t));
    };
    intptr_t id = create();
    auto* wrapper = reinterpret_cast<Il2CppObject*>(&id);
    const Vector3 goal{6, 1, 4};
    check(calculate(actor.self, &goal, wrapper) && assign(actor.self, wrapper), "assign managed path");
    destroy(id);
    check(actor.a.has_path() && !assign(actor.self, wrapper), "agent owns its path after handle release");
    id = create();
    copy(actor.self, wrapper);
    auto result = managed_path(wrapper);
    check(result && result->corners.size() == 2 && result->corners.back().x == 6, "copy to another managed path");
    destroy(id);
    il2cpp::il2cpp_field_get_value = nullptr;
    il2cpp::il2cpp_class_get_field_from_name = nullptr;
    il2cpp::il2cpp_object_get_class = nullptr;
}

void path_following() {
    Actor actor;
    auto& a = actor.a;
    a.settings.base_offset = 0.25f;
    a.settings.speed = 4;
    a.settings.stopping_distance = 0.5f;
    Path p;
    check(a.calculate({6, 1, 4}, p) && !a.has_path(), "CalculatePath is independent of the agent route");
    check(a.set_path(p) && !a.pending, "SetPath installs synchronously");
    p = {};
    expect_near(a.remaining_distance(), 5, 1e-5, "path owns its corners");
    Hit hit;
    check(!a.sample_path(-1, 2, hit) && hit.position.x == 3 && hit.distance == 2, "sample along route");
    check(a.sample_path(-1, 7, hit) && hit.position.x == 6 && hit.distance == 5, "sample stops at end");
    check(a.sample_path(2, 2, hit) && hit.distance == 0, "sample stops at excluded area");
    a.stopped = true;
    update_agents(0.25f);
    expect_near(a.position.x, 1, 1e-5, "stopped agent keeps its path");
    a.stopped = false;
    a.set_update_position(false);
    update_agents(0.25f);
    expect_near(a.position.x, 1, 1e-5, "first tick after resuming plans motion");
    update_agents(0.25f);
    expect_near(a.position.x, 1.5, 1e-5, "acceleration limits the first step");
    expect_near(a.position.y, 1.25, 1e-5, "base offset applied once");
    expect_near(actor.transform.position().x, 1, 1e-5, "decoupled transform");
    expect_near(actor.transform.rotation().y, 0.258819, 1e-5, "angular speed limits yaw");
    a.set_update_position(true);
    expect_near(actor.transform.position().x, 1.5, 1e-5, "reenabling writes next position");
    for (int i = 0; i < 20; ++i) update_agents(0.125f);
    expect_near(actor.transform.position().x, 6, 1e-5, "automatic braking reaches the endpoint");
    check(!a.has_path() && a.velocity.x == 0, "stationary after arrival");
    actor.transform.set_position({3, 1.25f, 4});
    sync_agents();
    expect_near(a.position.x, 3, 1e-5, "post-script transform sync");
    check(a.set_destination({6, 1, 4}), "queue another destination");
    a.reset_path();
    update_agents(0.25f);
    check(!a.pending && !a.has_path() && a.position.x == 3, "reset cancels pending movement");
}

void changing_obstacles() {
    Actor actor;
    Agent& a = actor.a;
    a.settings.auto_repath = false;
    a.settings.speed = 6;
    a.settings.acceleration = 100;
    check(a.set_destination({7, 1, 4}), "route before carving");
    update_agents(0.25f);
    const auto before = revision();
    CarveBox box{{40, 1, 4}, {0.1f, 1, 0.3f}, {0, 0, 0, 1}};
    set_carve_boxes({box});
    check(revision() == before, "boxes outside the surface leave it unchanged");
    box.center = {4, 1, 1};
    set_carve_boxes({box});
    update_agents(0.25f);
    check(!a.stale() && a.position.x > 2, "a remote cut keeps the route with auto-repath disabled");
    const float x = a.position.x;
    box.center = {x + 0.75f, 1, 4};
    set_carve_boxes({box});
    update_agents(0.25f);
    check(a.stale() && a.position.x == x, "an intersecting cut invalidates the old route");
    set_carve_boxes({});
    a.settings.auto_repath = true;
    update_agents(0.25f);
    set_carve_boxes({box});
    update_agents(0.25f);
    check(a.has_path() && a.position.x < box.center.x, "carried velocity cannot cross the new cut");
    set_carve_boxes({});
}

void lifecycle() {
    Actor actor;
    Agent& a = actor.a;
    actor.go.persistent_asset = true;
    check(!a.on_mesh(), "prefabs excluded");
    actor.go.persistent_asset = false;
    a.settings.agent_type = 42;
    check(!a.on_mesh(), "agent type filter");
    a.settings.agent_type = 0;
    a.settings.area_mask = 2;
    check(!a.on_mesh(), "walkable area excluded");
    a.settings.area_mask = 1;
    check(a.set_destination({7, 1, 4}), "bind after filter change");
    player::set_behaviour_enabled(&a, false);
    player::set_behaviour_enabled(&a, true);
    check(a.on_mesh() && !a.pending, "same-frame disable and enable discard the request");
    a.set_destination({7, 1, 4});
    update_agents(0.25f);
    check(a.has_path(), "agent moving before removal");
    a.settings.area_mask = ~0u;
    check(a.stale(), "area mask invalidates the route");
    update_agents(0.25f);
    check(!a.stale() && a.has_path() && !a.pending, "auto repath refreshes the route");
    player::set_active(&actor.go, false);
    player::set_active(&actor.go, true);
    check(!a.has_path() && a.on_mesh(), "same-frame reactivation drops the previous route");
    a.set_destination({7, 1, 4});
    update_agents(0.25f);
    deactivate(1);
    check(!a.on_mesh() && !a.has_path(), "removing the scene detaches agents");
}

void steering() {
    Actor actor;
    auto& a = actor.a;
    a.settings.speed = 4;
    a.settings.acceleration = 10;
    a.settings.auto_braking = false;
    a.settings.avoidance_type = 0;
    check(a.set_destination({7, 1, 4}), "initial request");
    update_agents(0);
    check(a.pending, "zero delta leaves the request pending");
    update_agents(0.1f);
    expect_near(a.desired.x, 4, 1e-5, "desired direction available immediately");
    expect_near(a.velocity.x, 0, 1e-5, "first translation waits a tick");
    update_agents(0.02f);
    expect_near(a.position.x, 1.02, 1e-5, "new delta scales the carried velocity");
    expect_near(a.velocity.x, 1, 1e-5, "acceleration used the previous delta");
    const Vector3 goal{a.position.x, 1.75f, 7};
    check(a.set_destination(goal), "right-angle change");
    update_agents(0.1f);
    expect_near(a.velocity.x, 1.2, 1e-5, "destination change preserves momentum");
    expect_near(a.desired.z, 16 / std::sqrt(17.f), 1e-5, "steering follows 3D slope");
    expect_near(a.desired.y, 4 / std::sqrt(17.f), 1e-5, "avoidance off retains uphill component");
    check(a.set_destination(goal), "repeated request");
    update_agents(0.05f);
    // A 1 unit/s change along the difference vector, not one per component.
    const float norm = std::sqrt(1.2f * 1.2f + 16.f);
    expect_near(a.velocity.x, 1.2f - 1.2f / norm, 1e-5, "turn reduces previous component");
    expect_near(a.velocity.z, 16 / std::sqrt(17.f) / norm, 1e-5, "turn accelerates new component");
    a.reset_path();
    check(a.set_destination({6, 1, 4}), "route after reset");
    update_agents(0.05f);
    check(a.velocity.x == 0 && a.velocity.z == 0, "reset clears planned velocity");
}

void wall_samples() {
    // A narrow approach opens out to the left. Two quads share the portal
    // at z=0, so a heading toward its left end just grazes the side wall.
    Bake bake;
    bake.radius = 0.5f;
    bake.height = 2;
    bake.climb = 0.3f;
    bake.tile_size = 16;
    bake.cell_size = 1;
    auto& bytes = bake.tiles.emplace_back();
    auto append = [&](auto value) {
        auto* p = reinterpret_cast<const uint8_t*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    for (int i : {DT_NAVMESH_MAGIC, 16, -1, -1, 0, 2, 6, 2, 0, 4, 0}) append(i);
    for (int i : {-3, 0, -10, 1, 2, 3, 1}) append(float(i));
    for (float x : {-0.5f, 0.f, -9.333333f, -0.5f, 0.f, 0.f, 0.5f, 0.f, 0.f,
                    0.5f, 0.f, -9.333333f, -3.f, 0.f, 2.5f, 0.5f, 0.f, 2.5f}) append(x);
    for (int i : {0, 1, 2, 3, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 4, 0,
                  1, 4, 5, 2, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 4, 0}) append(uint16_t(i));
    for (int i : {0, 0, 2 << 16, 0, 2, 2 << 16}) append(i);
    for (int q = 0; q < 2; ++q)
        for (int i : {0, 1, 2, 5, 0, 2, 3, 20}) append(uint16_t(i));
    auto surface = decode(bake);
    check(bool(surface), "synthetic bend decoded");
    if (!surface) return;
    activate(1, std::move(surface));

    // Replay individual Unity 2020 ramp decisions with the preceding plan.
    // Use the measured XZ velocities so projection and acceleration errors
    // cannot mask a different ray intersection or velocity sample.
    auto sample = [&](Vector3 p, Vector3 current, Vector3 heading, Vector3 expected) {
        const auto v = avoid_walls(p, current, heading, 4, -1, 0, nullptr, 0, 5);
        expect_near(v.x, expected.x, 1e-5, "grazing approach lateral velocity");
        expect_near(v.z, expected.z, 1e-5, "grazing approach forward velocity");
    };
    const Vector3 flat{-0.266287863f, 0, 4.992904f};
    sample({-0.238691643f, 0, -4.899538f}, flat, {-0.2662879f, 0, 4.992904f}, {-0.15263231f, 0, 4.898581f});
    const Vector3 descent{-0.255767435f, 0, 4.7956295f};
    sample({-0.246482462f, 0, -4.753444f}, descent, {-0.25576743f, 0, 4.7956295f}, {-0.17007704f, 0, 4.759166f});
    sample({-0.403117776f, 0, -1.31204093f}, {-0.02735937f, 0, 3.84205985f},
           {-0.3682018f, 0, 4.986424f}, {-0.17752723f, 0, 3.809013f});
    // Near the bend, clamping the separation still admits more directions
    // than the exact wall position, including a sharper turn on the slope.
    sample({-0.489267319f, 0, -0.03059044f}, {-0.7474834f, 0, 2.548519f},
           {-1.6553277f, 0, 4.7180386f}, {-1.2652946f, 0, 2.4392996f});
    sample({-0.48271504f, 0, -0.05651776f}, {-0.4910869f, 0, 2.580912f},
           {-1.4090873f, 0, 4.6073847f}, {-0.8320656f, 0, 2.5462406f});
    // A cut behind the approach leaves the grazing contact and the near-wall
    // clearance at the other end of this polygon unchanged.
    set_carve_boxes({{{0, 0, -8}, {0.25f, 1, 0.25f}, {0, 0, 0, 1}}});
    sample({-0.238691643f, 0, -4.899538f}, flat, {-0.2662879f, 0, 4.992904f}, {-0.15263231f, 0, 4.898581f});
    sample({-0.489267319f, 0, -0.03059044f}, {-0.7474834f, 0, 2.548519f},
           {-1.6553277f, 0, 4.7180386f}, {-1.2652946f, 0, 2.4392996f});
    set_carve_boxes({});
    deactivate(1);
}

void wall_avoidance() {
    Actor actor;
    Agent& a = actor.a;
    a.settings.speed = 5;
    a.settings.acceleration = 100;
    a.settings.auto_braking = false;
    // The edge at z=0 is parallel to travel. The wall at x=8 is 3.5 units
    // ahead, beyond the turn. Unity 2020 single-agent sweep, one row per quality.
    const Vector3 start{4.5f, 0, 0};
    const Path turn{Status::Complete, {start, {7, 0, 0}, {7, 0.25f, 1}}};
    const Vector3 expected[] = {{5, 0, 0}, {3.26824f, 0, 0.51329f}, {3.15236f, 0, 0.15665f},
                                {3.41197f, 0, 0.04087f}, {3.45811f, 0, 0.04373f}};
    for (int quality = 0; quality <= 4; ++quality) {
        a.settings.avoidance_type = quality;
        check(a.warp(start) && a.set_path(turn), "wall approach");
        update_agents(1 / 60.f);
        expect_near(a.velocity.x, 0, 1e-5, "agent starts from rest");
        expect_near(a.desired.x, expected[quality].x, 1e-4, "wall approach speed by quality");
        expect_near(a.desired.z, expected[quality].z, 1e-4, "wall deflection by quality");
        update_agents(1 / 60.f);
        expect_near(std::hypot(a.velocity.x, a.velocity.z), 100 / 60.f, 1e-4,
                    "avoidance steers the first accelerated step");
    }
    check(a.warp(start) && a.set_destination({7, 0, 0}), "direct approach");
    for (int i = 0; i < 6; ++i) update_agents(1 / 60.f);
    expect_near(a.desired.x, 5, 1e-5, "wall past the final goal is ignored");

    check(a.warp({1, 1, 4}) && a.set_path({Status::Complete, {{1, 1, 4}, {7, 1, 4}, {7, 1.25f, 5}}}),
          "unobstructed approach to a bend");
    for (int i = 0; i < 6; ++i) update_agents(1 / 60.f);
    expect_near(a.desired.x, 5, 1e-5, "clear heading keeps full speed");
    expect_near(a.desired.z, 0, 1e-5, "clear heading has no lateral bias");

    // A heading grazing an exposed corner can continue at nearly full
    // speed. Unlike the first approach there is no wall across the exit.
    for (int side : {-1, 1}) {
        set_carve_boxes({{{3.5f, 1, 4 - side * 1.5f}, {0.1f, 2, 1}, {0, 0, 0, 1}}});
        for (float offset : {0.f, 0.5f, 1.f, 1.5f}) {
            const Vector3 from{1.46f, 1, 4 + offset * side};
            Vector3 heading{2.64f, 0, -side * offset};
            heading = unity_math::scale(unity_math::normalized(heading), 5);
            Boundary cache;
            const auto v = avoid_walls(from, heading, heading, 4, -1, 0, &cache, 5.5f);
            check(unity_math::dot(v, heading) > 24.75f, "glancing turn keeps speed across carved seams");
        }
    }
    set_carve_boxes({});
}

void arrival() {
    Actor actor;
    auto& a = actor.a;
    a.settings.speed = 4;
    a.settings.acceleration = 20;
    a.settings.avoidance_type = 0;
    const Vector3 start{1, 1, 4}, near{1.7f, 1, 4};
    check(a.set_destination(near), "short path from rest");
    a.stopped = true;
    update_agents(0.02f);
    check(a.has_path() && a.desired.x == 0, "stopped agent keeps the short path");
    a.stopped = false;
    for (int i = 0; i < 6; ++i) update_agents(0.02f);
    expect_near(a.position.x, 1.12, 1e-5, "start inside two radii still accelerates");
    expect_near(a.desired.x, 4, 1e-5, "braking range grows with carried speed");
    check(a.set_destination(near), "reissue short destination");
    update_agents(0.02f);
    expect_near(a.velocity.x, 2.4, 1e-5, "request preserves carried speed");
    expect_near(a.desired.x, 2.30069, 1e-5, "brake using distance before translation");
    a.settings.stopping_distance = 0.3f;
    for (int i = 0; i < 24; ++i) update_agents(0.02f);
    expect_near(a.position.x, near.x, 1e-5, "braking continues inside stopping distance");
    check(!a.has_path() && a.velocity.x == 0, "automatic arrival ends at rest");

    check(a.warp(start) && a.set_destination(near), "restart near the goal");
    a.settings.stopping_distance = 0.75f;
    update_agents(0.02f);
    check(a.has_path() && a.desired.x == 0 && a.position.x == 1, "inside stop range retains path");
    a.settings.stopping_distance = 0;
    a.settings.radius = 0.25f;
    for (int i = 0; i < 7; ++i) update_agents(0.02f);
    expect_near(a.desired.x, 4, 1e-5, "smaller radius delays braking");

    // At low acceleration the required deceleration exceeds the normal steering limit.
    check(a.warp(start) && a.set_destination({4.5f, 1, 4}), "low acceleration approach");
    a.settings.radius = 0.5f;
    a.settings.acceleration = 6;
    for (int i = 0; i < 51; ++i) update_agents(0.02f);
    expect_near(a.velocity.x, 3.832215, 1e-4, "braking is independent of acceleration cap");

    // On a bent path only the direct distance is within the braking range.
    check(a.warp(start) && a.set_destination({6, 1, 4}), "accelerate before a turn");
    a.settings.acceleration = 40;
    update_agents(0.1f);
    const Path bent{Status::Complete, {start, {1.6f, 1, 4}, {1.6f, 1.15f, 4.6f}}};
    check(a.set_path(bent) && a.remaining_distance() > 1, "install two short legs");
    update_agents(0.02f);
    expect_near(a.desired.x, 4 - 0.16 / std::sqrt(0.7425), 1e-5, "brake before the final corner");

    check(a.warp(start) && a.set_destination({4.5f, 1, 4}), "coasting approach");
    a.settings.auto_braking = false;
    a.settings.acceleration = 20;
    a.settings.stopping_distance = 0.3f;
    for (int i = 0; i < 46; ++i) update_agents(0.02f);
    expect_near(a.desired.x, 4, 1e-5, "braking disabled keeps cruising speed");
    update_agents(0.02f);
    check(a.has_path() && a.desired.x == 0, "inside stop range requests zero velocity");
    update_agents(0.02f);
    expect_near(a.velocity.x, 3.6, 1e-4, "coast down under acceleration limit");
}

void corner_distance() {
    Actor actor;
    auto& a = actor.a;
    a.settings.speed = 4;
    a.settings.acceleration = 100;
    a.settings.auto_braking = false;
    a.settings.avoidance_type = 0;
    const Vector3 start{1, 1, 4}, bend{2, 1, 4}, end{2, 2, 8};
    for (float gap : {0.011f, 0.009f}) {
        check(a.warp(start) && a.set_path({Status::Complete, {start, bend, end}}), "approach a right angle");
        update_agents(0.1f);
        update_agents((1 - gap) / a.settings.speed);
        expect_near(a.position.x, 2 - gap, 1e-5, "turn leaves the carried displacement intact");
        check(a.steering_target().z == (gap < 0.01f ? end.z : bend.z), "switch targets within a centimetre");
    }
    // Unity 2020 retains the route even when hasPath temporarily goes false.
    check(a.warp(start) && a.set_destination(bend), "approach a goal without braking");
    update_agents(0.1f);
    update_agents(0.248f);
    expect_near(a.remaining_distance(), 0.008f, 1e-5, "nearby goal still has remaining distance");
    check(!a.reports_path() && a.copy_path().corners.size() == 2, "hasPath hides the last centimetre");
    update_agents(0.025f);
    expect_near(a.position.x, 2.092f, 1e-5, "coast beyond the goal");
    check(a.reports_path(), "hasPath returns beyond the goal");
}

void corners() {
    Actor actor;
    auto& a = actor.a;
    a.settings.speed = 4;
    a.settings.acceleration = 100;
    const Path route{Status::Partial, {{1, 1, 4}, {2, 1, 4}, {2, 2, 8}}};
    check(a.set_path(route) && a.status() == Status::Partial, "accept a partial path");
    update_agents(0);
    check(a.position.x == 1 && a.position.z == 4, "paused time keeps position");
    update_agents(0.1f);
    update_agents(0.375f);
    expect_near(a.position.x, 2.5, 1e-5, "carried velocity crosses the first corner");
    expect_near(a.position.z, 4, 1e-5, "motion does not snap onto the outgoing segment");
    check(a.steering_target().z == 8, "crossing the outgoing line exposes the next corner");
    update_agents(0.125f);
    check(a.desired.x < 0 && a.desired.z > 0 && a.desired.y == 0, "horizontal avoidance steers back to the path");
    update_agents(0.125f);
    check(a.velocity.x < 0 && a.velocity.z > 0 && a.velocity.y > 0, "projection follows the ramp");
    const Path remaining = a.copy_path();
    check(remaining.status == Status::Partial && remaining.corners.size() == 2 &&
          remaining.corners.front().z == a.position.z, "copy only the remaining path");
    check(!a.set_path(route), "reject path starting far behind agent");
    a.reset_path();
    a.settings.acceleration = 1;
    const float start = a.position.x;
    check(a.set_destination({7, 1, 4}), "request while time is slowed");
    for (int i = 0; i < 100; ++i) update_agents(0.0001f);
    check(a.position.x > start, "acceleration survives sub-ULP first steps");
}

void parented_transform_sync() {
    GameObject parent_go, unrelated_go;
    Transform parent_tr, unrelated_tr;
    parent_go.add_component(&parent_tr);
    unrelated_go.add_component(&unrelated_tr);
    parent_tr.set_position({1, 0, 2});

    Actor child;
    child.transform.set_parent(&parent_tr, false);
    child.transform.set_local_position({1, 0.5f, 2});  // world (2, 0.5, 4) -> ramp y=1
    update_agents(0.02f);
    check(child.a.on_mesh(), "parented agent binds on ramp");
    expect_near(child.a.position.x, 2, 1e-5, "parented agent world x");
    expect_near(child.a.position.y, 1, 1e-5, "parented agent projected y");

    // Moving an unrelated transform must not disturb stationary parented agent sync.
    unrelated_tr.set_position({99, 0, 0});
    sync_agents();
    expect_near(child.a.position.x, 2, 1e-5, "unrelated transform keeps parented agent position");

    // Moving the parent moves the parented agent's world position on sync.
    parent_tr.set_position({3, 0, 2});
    sync_agents();
    expect_near(child.a.position.x, 4, 1e-5, "parent move updates parented agent world x");

    // Parented obstacle updates carve position when parent moves and stays steady when unrelated moves.
    GameObject obs_go;
    Transform obs_tr;
    Obstacle obs;
    obs_go.add_component(&obs_tr);
    obs_go.add_component(&obs);
    obs_tr.set_parent(&parent_tr, false);
    obs_tr.set_local_position({2, 1.0f, 2});  // world (5, 1, 4)
    obs.settings.shape = 1;
    obs.settings.extents = {0.2f, 1.0f, 0.2f};
    obs.settings.carve = true;
    obs.settings.only_stationary = false;
    update_obstacles(0);
    Hit hit;
    check(!sample_position({5, 1, 4}, 0.1f, -1, hit), "parented obstacle carves at world position");
    const auto rev_before = revision();
    unrelated_tr.set_position({100, 0, 0});
    update_obstacles(0.02f);
    check(revision() == rev_before, "unrelated transform leaves parented obstacle revision unchanged");
    parent_tr.set_position({4, 0, 2});  // obstacle world moves to (6, 1, 4)
    update_obstacles(0.02f);
    check(sample_position({5, 1, 4}, 0.1f, -1, hit), "parent move clears old obstacle hole");
    check(!sample_position({6, 1, 4}, 0.1f, -1, hit), "parent move carves new obstacle hole");
    obs.enabled = false;
    update_obstacles(0);
    set_carve_boxes({});
}

}  // namespace

RADICAL_TEST_MAIN() {
    wall_samples();
    auto surface = ramp();
    check(bool(surface), "synthetic ramp decoded");
    if (!surface) return summary("navmesh_agent");
    activate(1, surface);
    direct_calls();
    paused_projection();
    path_bindings();
    path_following();
    steering();
    wall_avoidance();
    arrival();
    corner_distance();
    corners();
    parented_transform_sync();
    changing_obstacles();
    lifecycle();
    return summary("navmesh_agent");
}
