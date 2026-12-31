// Drive the fixed step and the real player dispatcher, substituting only the managed methods.
#include <chrono>
#include <functional>
#include <string>

#include "bindings/box_collider.h"
#include "core/profile.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "listeners.h"
#include "test_assert.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::physics3d;
using namespace radical::test;

namespace {

struct Call {
    MonoBehaviour* receiver;
    std::string message;
    Behaviour* other;
};
std::vector<Call> calls;
std::function<void()> on_enter;

void install_methods() {
    using namespace il2cpp;
    install_listeners();
    il2cpp_runtime_invoke = [](const MethodInfo* method, void* self, void** args, Il2CppException**) -> Il2CppObject* {
        auto* script = reinterpret_cast<MonoBehaviour*>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        auto* other = reinterpret_cast<Behaviour*>(managed::cached_ptr(static_cast<Il2CppObject*>(args[0])));
        calls.push_back({script, il2cpp_method_get_name(method), other});
        if (on_enter && calls.back().message == "OnTriggerEnter") on_enter();
        return nullptr;
    };
}

bool received(MonoBehaviour* mb, const char* message, Behaviour* other) {
    for (const auto& call : calls)
        if (call.receiver == mb && call.message == message && call.other == other) return true;
    return false;
}

size_t step() {
    calls.clear();
    fixed_update(0.02f);
    return calls.size();
}

void exercise() {
    auto* zone = player::create_game_object("Zone");
    auto* trigger = add<BoxCollider>(zone);
    trigger->is_trigger = true;
    auto* disabled = listen(zone);
    disabled->enabled = false;
    auto* root = player::create_game_object("Root");
    auto* child = player::create_game_object("Child");
    child->transform()->set_parent(root->transform(), false);
    auto* capsule = add<CapsuleCollider>(child);
    auto* parent_script = listen(root);
    auto* child_script = listen(child);
    sync_transforms();
    expect(step() == 0, "static pairs do not generate messages");
    auto* body = add<Rigidbody>(root);
    body->dynamics.kinematic = true;
    zone->layer = 31;
    settings().layers[31] &= ~1u;
    expect(step() == 0, "one-sided rejection by the trigger mask");
    settings().layers[31] |= 1u;
    settings().layers[0] &= ~(1u << 31);
    expect(step() == 0, "one-sided rejection by the moving mask");
    settings().layers[0] |= 1u << 31;
    expect(step() == 4 && received(disabled, "OnTriggerEnter", capsule) &&
           received(parent_script, "OnTriggerEnter", trigger) && received(parent_script, "OnTriggerStay", trigger),
           "disabled script and solid child's Rigidbody receive Enter and Stay with other collider");
    capsule->shape.radius = 0.4f;
    mark_dirty();
    expect(set_instance_id(capsule, 65432) && step() == 2 && received(disabled, "OnTriggerStay", capsule),
           "rebuilding and reassigning an ID maintains the same overlap");
    player::set_behaviour_enabled(capsule, false);
    sync_transforms();
    player::set_behaviour_enabled(capsule, true);
    expect(step() == 4 && received(disabled, "OnTriggerEnter", capsule),
           "explicit sync removes disabled collider even when it returns before the next step");
    body->move_position = Vector3{5, 0, 0};
    expect(step() == 2 && received(parent_script, "OnTriggerExit", trigger) && step() == 0,
           "kinematic target exits after simulation, once");
    capsule->is_trigger = true;
    mark_dirty();
    body->move_position = Vector3{};
    expect(step() == 6 && received(child_script, "OnTriggerEnter", trigger) &&
           received(parent_script, "OnTriggerEnter", trigger), "trigger child and its body both receive messages");
    player::set_behaviour_enabled(trigger, false);
    expect(step() == 0, "disable silently removes a pair");
    player::set_behaviour_enabled(trigger, true);
    body->detect_collisions = false;
    expect(step() == 0, "detectCollisions excludes triggers");
    body->detect_collisions = true;
    on_enter = [&] {
        retire_object(capsule);
        sync_transforms();
    };
    expect(step() == 1 && received(disabled, "OnTriggerEnter", capsule),
           "reentrant retirement suppresses remaining messages for this pair");
    on_enter = {};
    auto* replacement = add<CapsuleCollider>(child);
    expect(set_instance_id(replacement, 65432) && step() == 4 && received(disabled, "OnTriggerEnter", replacement),
           "new collider with reused instance ID gets fresh Enter");
    retire_object(parent_script);
    expect(step() == 1 && received(disabled, "OnTriggerStay", replacement), "retired scripts are skipped");
    player::set_behaviour_enabled(replacement, false);
    expect(step() == 0, "disabled recipient drops its pair");

    auto* ball = add<SphereCollider>(child);
    auto attached = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Collider::get_attachedRigidbody()");
    expect(attached && attached(managed::wrapper_of(ball)) == managed::wrapper_of(body),
           "sphere attachedRigidbody resolves the parent wrapper");
    ball->is_trigger = true;
    mark_dirty();
    child->transform()->local_scale = {1, 3, 1};
    child->transform()->set_local_position({1.75f, 0, 0});
    expect(step() == 4 && received(disabled, "OnTriggerEnter", ball) &&
           received(child_script, "OnTriggerEnter", trigger), "scaled sphere trigger notifies both sides");
    ball->shape.radius = 0.25f;
    mark_dirty();
    expect(step() == 2 && received(disabled, "OnTriggerExit", ball), "shrinking sphere exits the trigger");
    retire_object(ball);
    expect(step() == 0, "separated sphere does not send another exit");

    auto* walker = player::create_game_object("Walker");
    walker->transform()->set_position({-3, 0, 0});
    auto* controller = add<CharacterController>(walker);
    auto* walker_script = listen(walker);
    expect(move(controller, {3, 0, 0}) == 0 && calls.empty(), "controller passes into trigger without blocking");
    expect(step() == 4 && received(disabled, "OnTriggerEnter", controller) &&
           received(walker_script, "OnTriggerEnter", trigger), "controller participates at the fixed step");
    expect(move(controller, {3, 0, 0}) == 0 && step() == 2 && received(walker_script, "OnTriggerExit", trigger),
           "controller leaves trigger without blocking");
    // The trigger ends at x=0.5. Only the full movement capsule reaches it
    // from x=0.95, even once the smaller query shape has caught up.
    expect(move(controller, {-2.05f, 0, 0}) == 0 && step() == 4 &&
           received(walker_script, "OnTriggerEnter", trigger) && step() == 2,
           "trigger sampling retains the full controller radius");

    // Dynamic trigger vs dynamic actors incremental cache coverage:
    // stationary overlap persistence, moving enter/exit, detect_collisions toggle,
    // and actor removal without moving the dynamic trigger itself.
    auto* dyn_trig_go = player::create_game_object("DynTrig");
    dyn_trig_go->transform()->set_position({20, 0, 0});
    auto* dyn_trig_rb = add<Rigidbody>(dyn_trig_go);
    dyn_trig_rb->dynamics.kinematic = true;
    auto* dyn_trig_col = add<BoxCollider>(dyn_trig_go);
    dyn_trig_col->is_trigger = true;
    auto* dyn_trig_script = listen(dyn_trig_go);

    auto* stay_go = player::create_game_object("StayDyn");
    stay_go->transform()->set_position({20, 0, 0});
    auto* stay_rb = add<Rigidbody>(stay_go);
    stay_rb->dynamics.kinematic = true;
    auto* stay_col = add<BoxCollider>(stay_go);
    auto* stay_script = listen(stay_go);

    auto* mover_go = player::create_game_object("MoverDyn");
    mover_go->transform()->set_position({25, 0, 0});
    auto* mover_rb = add<Rigidbody>(mover_go);
    mover_rb->dynamics.kinematic = true;
    auto* mover_col = add<BoxCollider>(mover_go);
    auto* mover_script = listen(mover_go);

    expect(step() >= 4 && received(dyn_trig_script, "OnTriggerEnter", stay_col) &&
           received(stay_script, "OnTriggerEnter", dyn_trig_col),
           "stationary dynamic trigger enters stationary dynamic solid");
    expect(step() >= 2 && received(dyn_trig_script, "OnTriggerStay", stay_col) &&
           received(stay_script, "OnTriggerStay", dyn_trig_col),
           "cached stationary dynamic trigger pair persists on subsequent step");

    // Moving solid enters and exits stationary dynamic trigger while stay_go remains cached.
    mover_go->transform()->set_position({20.2f, 0, 0});
    expect(step() >= 6 && received(dyn_trig_script, "OnTriggerEnter", mover_col) &&
           received(mover_script, "OnTriggerEnter", dyn_trig_col) &&
           received(dyn_trig_script, "OnTriggerStay", stay_col),
           "moving dynamic solid enters stationary dynamic trigger alongside cached pair");
    mover_go->transform()->set_position({25, 0, 0});
    expect(step() >= 4 && received(dyn_trig_script, "OnTriggerExit", mover_col) &&
           received(mover_script, "OnTriggerExit", dyn_trig_col) &&
           received(dyn_trig_script, "OnTriggerStay", stay_col),
           "moving dynamic solid exits stationary dynamic trigger while cached pair stays");

    // set_detect_collisions(false) on stationary solid removes cached pair without moving trigger.
    stay_rb->set_detect_collisions(false);
    step();
    expect(!received(dyn_trig_script, "OnTriggerStay", stay_col) &&
           !received(dyn_trig_script, "OnTriggerExit", stay_col),
           "detectCollisions=false drops cached dynamic trigger pair cleanly");
    stay_rb->set_detect_collisions(true);
    expect(step() >= 4 && received(dyn_trig_script, "OnTriggerEnter", stay_col),
           "detectCollisions=true re-enters cached dynamic trigger pair");

    // Removing a dynamic solid clears its cached pair from stationary dynamic triggers.
    retire_object(stay_go);
    step();
    expect(!received(dyn_trig_script, "OnTriggerStay", stay_col),
           "retiring dynamic solid removes cached dynamic trigger pair");

    // Trigger fast-path coverage: mask mismatch skip, layer change into/out of trigger masks,
    // bounds union mismatch skip, and adding/removing static & dynamic triggers.
    auto* st_trig_go = player::create_game_object("FastStaticTrig");
    st_trig_go->layer = 10;
    st_trig_go->transform()->set_position({60, 0, 0});
    auto* st_trig_col = add<BoxCollider>(st_trig_go);
    st_trig_col->is_trigger = true;
    auto* st_trig_script = listen(st_trig_go);

    auto* dt_trig_go = player::create_game_object("FastDynTrig");
    dt_trig_go->layer = 10;
    dt_trig_go->transform()->set_position({70, 0, 0});
    auto* dt_trig_rb = add<Rigidbody>(dt_trig_go);
    dt_trig_rb->dynamics.kinematic = true;
    auto* dt_trig_col = add<BoxCollider>(dt_trig_go);
    dt_trig_col->is_trigger = true;
    auto* dt_trig_script = listen(dt_trig_go);

    // Restrict layer 10 triggers to collide only with layer 11 (not layer 12).
    settings().layers[10] = (1u << 11);
    settings().layers[11] = (1u << 10);
    settings().layers[12] = 0u;
    mark_dirty();

    auto* dyn_actor_go = player::create_game_object("FastDynActor");
    dyn_actor_go->layer = 12;
    dyn_actor_go->transform()->set_position({60, 0, 0});
    auto* dyn_actor_rb = add<Rigidbody>(dyn_actor_go);
    dyn_actor_rb->dynamics.kinematic = true;
    auto* dyn_actor_col = add<BoxCollider>(dyn_actor_go);
    auto* dyn_actor_script = listen(dyn_actor_go);

    // Mask mismatch fast skip (on top of static trigger at x=60, non-matching layer 12).
    step();
    expect(!received(st_trig_script, "OnTriggerEnter", dyn_actor_col) &&
           !received(dyn_actor_script, "OnTriggerEnter", st_trig_col),
           "mask-mismatched dynamic actor is skipped against static trigger");

    // Switch dynamic actor layer 12 -> 11: must immediately enter static trigger.
    dyn_actor_go->layer = 11;
    bump_layer_generation_for(dyn_actor_go);
    expect(step() >= 4 && received(st_trig_script, "OnTriggerEnter", dyn_actor_col) &&
           received(dyn_actor_script, "OnTriggerEnter", st_trig_col),
           "layer change into static trigger mask enters immediately");

    // Switch layer 11 -> 12: must exit static trigger cleanly.
    dyn_actor_go->layer = 12;
    bump_layer_generation_for(dyn_actor_go);
    expect(step() >= 2 && received(st_trig_script, "OnTriggerExit", dyn_actor_col) &&
           received(dyn_actor_script, "OnTriggerExit", st_trig_col),
           "layer change out of static trigger mask exits cleanly");

    // Move onto stationary dynamic trigger at x=70 while still on non-matching layer 12.
    dyn_actor_go->transform()->set_position({70, 0, 0});
    step();
    expect(!received(dt_trig_script, "OnTriggerEnter", dyn_actor_col),
           "mask-mismatched dynamic actor is skipped against stationary dynamic trigger");

    // Switch layer 12 -> 11 while overlapping stationary dynamic trigger: must enter.
    dyn_actor_go->layer = 11;
    bump_layer_generation_for(dyn_actor_go);
    expect(step() >= 4 && received(dt_trig_script, "OnTriggerEnter", dyn_actor_col) &&
           received(dyn_actor_script, "OnTriggerEnter", dt_trig_col),
           "layer change into stationary dynamic trigger mask enters immediately");

    // Switch layer 11 -> 12: must exit stationary dynamic trigger and clear cached pair.
    dyn_actor_go->layer = 12;
    bump_layer_generation_for(dyn_actor_go);
    expect(step() >= 2 && received(dt_trig_script, "OnTriggerExit", dyn_actor_col) &&
           received(dyn_actor_script, "OnTriggerExit", dt_trig_col),
           "layer change out of stationary dynamic trigger mask exits cleanly");

    // Bounds union mismatch skip -> move into second static trigger -> enter -> remove trigger.
    auto* st_trig2_go = player::create_game_object("FastStaticTrig2");
    st_trig2_go->layer = 10;
    st_trig2_go->transform()->set_position({90, 0, 0});
    auto* st_trig2_col = add<BoxCollider>(st_trig2_go);
    st_trig2_col->is_trigger = true;
    auto* st_trig2_script = listen(st_trig2_go);

    dyn_actor_go->layer = 11;
    bump_layer_generation_for(dyn_actor_go);
    dyn_actor_go->transform()->set_position({120, 0, 0});  // outside union AABB [59.5..90.5]
    step();
    expect(!received(st_trig_script, "OnTriggerEnter", dyn_actor_col) &&
           !received(st_trig2_script, "OnTriggerEnter", dyn_actor_col) &&
           !received(dt_trig_script, "OnTriggerEnter", dyn_actor_col),
           "actor outside trigger union bounds generates no overlaps");

    dyn_actor_go->transform()->set_position({90, 0, 0});
    expect(step() >= 4 && received(st_trig2_script, "OnTriggerEnter", dyn_actor_col),
           "actor moving from outside union bounds into trigger enters");

    retire_object(st_trig2_go);
    retire_object(dt_trig_go);
    step();
    expect(!received(st_trig2_script, "OnTriggerStay", dyn_actor_col) &&
           !received(dt_trig_script, "OnTriggerStay", dyn_actor_col),
           "removing static and dynamic triggers clears cached overlaps cleanly");
}

void exercise_idle_simulation_skip() {
    shutdown();
    reset_sync_stats_for_test();

    // 1. Empty 3D physics world: fixed_update skips simulation step and trigger evals.
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 0 && sync_stats_for_test().trigger_evals == 0,
           "idle skip: empty world runs 0 sim steps and 0 trigger evals");

    // 2. Static-only BoxCollider: skips PhysX step while still syncing transforms for queries
    //    even with auto_sync_transforms == false.
    settings().auto_sync_transforms = false;
    auto* static_go = player::create_game_object("StaticOnly");
    static_go->transform()->set_position({0, 0, 0});
    add<BoxCollider>(static_go);
    sync_transforms();
    reset_sync_stats_for_test();
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 0 && sync_stats_for_test().trigger_evals == 0,
           "idle skip: static-only collider skips PhysX step and trigger evals");
    expect(query_scene()->raycast({0, 0, -5}, {0, 0, 1}, 10).has_value(),
           "idle skip: raycast hits static-only collider");

    // Move static collider with auto_sync_transforms=false, run fixed_update, verify query sees new pose.
    static_go->transform()->set_position({10, 0, 0});
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 0,
           "idle skip: moving static collider still skips PhysX step");
    expect(!query_scene()->raycast({0, 0, -5}, {0, 0, 1}, 10).has_value() &&
               query_scene()->raycast({10, 0, -5}, {0, 0, 1}, 10).has_value(),
           "idle skip: fixed_update still syncs moved static collider for queries");

    // 3. Single kinematic Rigidbody + trigger SphereCollider (e.g. volume proxy alone in a 2D scene):
    //    removing static_go triggers one cleanup step to flush PhysX pool slots, then steady-state is 0 steps and 0 trigger evals.
    retire_object(static_go);
    fixed_update(0.02f);  // flushes static_go removal

    auto* proxy_go = player::create_game_object("KinProxy");
    proxy_go->transform()->set_position({1, 0, 0});
    auto* proxy_rb = add<Rigidbody>(proxy_go);
    proxy_rb->dynamics.kinematic = true;
    proxy_rb->dynamics.use_gravity = false;
    auto* proxy_sphere = add<SphereCollider>(proxy_go);
    proxy_sphere->is_trigger = true;
    auto* proxy_script = listen(proxy_go);
    fixed_update(0.02f);
    reset_sync_stats_for_test();
    for (int i = 0; i < 5; ++i) {
        proxy_go->transform()->set_position({float(i + 2), 0, 0});
        fixed_update(0.02f);
    }
    expect(sync_stats_for_test().sim_steps == 0 && sync_stats_for_test().trigger_evals == 0,
           "idle skip: lone moving kinematic trigger proxy skips both PhysX step and trigger_pairs");

    // 4. Adding a second static trigger wakes trigger_pairs while STILL skipping PhysX step,
    //    and delivers OnTriggerEnter/Stay/Exit accurately.
    auto* vol_go = player::create_game_object("StaticVol");
    vol_go->transform()->set_position({6, 0, 0});
    auto* vol_box = add<BoxCollider>(vol_go);
    vol_box->is_trigger = true;
    auto* vol_script = listen(vol_go);
    reset_sync_stats_for_test();
    expect(step() >= 4 && received(proxy_script, "OnTriggerEnter", vol_box) &&
               received(vol_script, "OnTriggerEnter", proxy_sphere),
           "idle skip: kinematic proxy enters static trigger volume with sim_steps skipped");
    expect(sync_stats_for_test().sim_steps == 0 && sync_stats_for_test().trigger_evals == 1,
           "idle skip: kinematic-vs-static trigger runs trigger_pairs with 0 PhysX sim steps");

    proxy_go->transform()->set_position({20, 0, 0});
    expect(step() >= 2 && received(proxy_script, "OnTriggerExit", vol_box) &&
               received(vol_script, "OnTriggerExit", proxy_sphere),
           "idle skip: kinematic proxy exits static trigger cleanly");
    expect(sync_stats_for_test().sim_steps == 0,
           "idle skip: kinematic trigger exit still runs 0 PhysX sim steps");

    // 5. Kinematic MovePosition & MoveRotation wake PhysX step for target + velocity-clear steps,
    //    report accurate linear & angular velocities, then return to idle.
    reset_sync_stats_for_test();
    proxy_rb->move_position = Vector3{22, 0, 0};
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 1 &&
               std::abs(proxy_go->transform()->position().x - 22.f) < 1e-3f &&
               std::abs(proxy_rb->velocity.linear.x - 100.f) < 1e-2f,
           "idle skip: kinematic MovePosition wakes PhysX step, reaches target, and sets linear velocity");
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 2 &&
               std::abs(proxy_rb->velocity.linear.x) < 1e-4f &&
               std::abs(proxy_rb->velocity.linear.y) < 1e-4f &&
               std::abs(proxy_rb->velocity.linear.z) < 1e-4f,
           "idle skip: post-MovePosition step runs once and resets kinematic linear velocity to zero");
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 2,
           "idle skip: kinematic body returns to idle after velocity reset step");

    // Kinematic MoveRotation: wakes for target + velocity-clear, sets then clears angular velocity, returns to idle.
    reset_sync_stats_for_test();
    constexpr float kHalfSqrt2 = 0.70710678f;
    proxy_rb->move_rotation = Quaternion{0, kHalfSqrt2, 0, kHalfSqrt2};  // 90 deg around Y
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 1 && std::abs(proxy_rb->velocity.angular.y) > 10.f,
           "idle skip: kinematic MoveRotation wakes PhysX step and sets angular velocity");
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 2 &&
               std::abs(proxy_rb->velocity.angular.x) < 1e-4f &&
               std::abs(proxy_rb->velocity.angular.y) < 1e-4f &&
               std::abs(proxy_rb->velocity.angular.z) < 1e-4f,
           "idle skip: post-MoveRotation step resets kinematic angular velocity to zero");
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 2,
           "idle skip: kinematic body returns to idle after MoveRotation velocity reset");

    // 5b. Rejected invalid kinematic target (zero quaternion) is consumed on its fixed step and must
    //     never block a subsequent valid MovePosition.
    reset_sync_stats_for_test();
    proxy_rb->move_rotation = Quaternion{0, 0, 0, 0};
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 0 && !proxy_rb->move_rotation.has_value(),
           "idle skip: rejected invalid kinematic MoveRotation is consumed without stepping");
    proxy_rb->move_position = Vector3{25, 0, 0};
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 1 &&
               std::abs(proxy_go->transform()->position().x - 25.f) < 1e-3f,
           "idle skip: subsequent valid MovePosition succeeds after rejected MoveRotation");
    fixed_update(0.02f);  // velocity clear step
    fixed_update(0.02f);  // back to idle
    expect(sync_stats_for_test().sim_steps == 2,
           "idle skip: returns to idle after recovery MovePosition");

    // 6. Switching isKinematic false -> wakes PhysX step immediately and applies gravity;
    //    switching back to true -> returns to idle.
    proxy_rb->dynamics.kinematic = false;
    proxy_rb->dynamics.use_gravity = true;
    note_body_dirty(proxy_rb);
    const float y_before = proxy_go->transform()->position().y;
    reset_sync_stats_for_test();
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 1 && proxy_go->transform()->position().y < y_before,
           "idle skip: switching to dynamic wakes PhysX step immediately");
    proxy_rb->dynamics.kinematic = true;
    note_body_dirty(proxy_rb);
    fixed_update(0.02f);
    reset_sync_stats_for_test();
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 0,
           "idle skip: switching back to kinematic returns to idle");

    // 7. Adding/enabling CharacterController wakes PhysX step; disabling returns to idle (after removal flush).
    auto* cc_go = player::create_game_object("IdleCC");
    auto* cc = add<CharacterController>(cc_go);
    reset_sync_stats_for_test();
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 1,
           "idle skip: active CharacterController wakes PhysX step");
    player::set_behaviour_enabled(cc, false);
    fixed_update(0.02f);  // flushes controller removal
    reset_sync_stats_for_test();
    fixed_update(0.02f);
    expect(sync_stats_for_test().sim_steps == 0,
           "idle skip: disabling CharacterController returns to idle");

    retire_object(cc_go);
    retire_object(vol_go);
    retire_object(proxy_go);
    shutdown();
}

void exercise_incremental_static_triggers() {
    shutdown();
    // Large stationary sphere trigger, rotated box trigger, and small moving static trigger.
    auto* arena_go = player::create_game_object("ArenaSphereTrigger");
    auto* arena_trig = add<SphereCollider>(arena_go);
    arena_trig->shape.radius = 10.f;
    arena_trig->is_trigger = true;
    auto* arena_script = listen(arena_go);

    auto* small_go = player::create_game_object("MovingStaticTrigger");
    small_go->transform()->set_position({4.f, 0.f, 0.f});
    auto* small_trig = add<BoxCollider>(small_go);
    small_trig->size = {1.f, 1.f, 1.f};
    small_trig->is_trigger = true;
    auto* small_script = listen(small_go);

    auto* rot_go = player::create_game_object("RotatedBoxTrigger");
    rot_go->transform()->set_position({-4.f, 0.f, 0.f});
    rot_go->transform()->set_rotation(Quaternion{0.f, 0.3826834f, 0.f, 0.9238795f});  // 45 deg Y
    auto* rot_trig = add<BoxCollider>(rot_go);
    rot_trig->size = {1.f, 1.f, 1.f};
    rot_trig->is_trigger = true;
    auto* rot_script = listen(rot_go);

    // Stationary kinematic actor inside arena sphere, outside small & rotated triggers.
    auto* stat_go = player::create_game_object("StationaryBody");
    stat_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* stat_rb = add<Rigidbody>(stat_go);
    stat_rb->dynamics.kinematic = true;
    auto* stat_col = add<BoxCollider>(stat_go);
    auto* stat_script = listen(stat_go);

    // Moving kinematic actor inside arena sphere.
    auto* mov_go = player::create_game_object("MovingBody");
    mov_go->transform()->set_position({2.f, 0.f, 0.f});
    auto* mov_rb = add<Rigidbody>(mov_go);
    mov_rb->dynamics.kinematic = true;
    auto* mov_col = add<BoxCollider>(mov_go);
    auto* mov_script = listen(mov_go);

    // Step 1: both actors enter arena sphere trigger (sphere fast-accept path).
    expect(step() >= 4 && received(arena_script, "OnTriggerEnter", stat_col) &&
               received(arena_script, "OnTriggerEnter", mov_col) &&
               !received(small_script, "OnTriggerEnter", stat_col) &&
               !received(rot_script, "OnTriggerEnter", mov_col),
           "incremental static triggers: initial sphere trigger fast-accept");

    // Step 2: move ONLY the small static trigger onto the stationary actor.
    small_go->transform()->set_position({0.25f, 0.f, 0.f});
    expect(step() >= 4 && received(small_script, "OnTriggerEnter", stat_col) &&
               received(stat_script, "OnTriggerEnter", small_trig) &&
               received(arena_script, "OnTriggerStay", stat_col) &&
               received(arena_script, "OnTriggerStay", mov_col),
           "incremental static triggers: moving static trigger enters stationary actor while keeping arena Stay");

    // Step 3: move small static trigger away -> Exit on stationary actor; move mov_go into rotated box trigger.
    small_go->transform()->set_position({6.f, 0.f, 0.f});
    mov_go->transform()->set_position({-4.f, 0.f, 0.f});
    expect(step() >= 4 && received(small_script, "OnTriggerExit", stat_col) &&
               received(rot_script, "OnTriggerEnter", mov_col) &&
               received(mov_script, "OnTriggerEnter", rot_trig) &&
               received(arena_script, "OnTriggerStay", mov_col),
           "incremental static triggers: moving static trigger exits and dynamic actor enters rotated trigger");

    // Step 4: move mov_go outside arena sphere -> exits both arena sphere and rotated box.
    mov_go->transform()->set_position({25.f, 0.f, 0.f});
    expect(step() >= 4 && received(arena_script, "OnTriggerExit", mov_col) &&
               received(rot_script, "OnTriggerExit", mov_col) &&
               received(arena_script, "OnTriggerStay", stat_col),
           "incremental static triggers: dynamic actor exits both sphere and rotated box triggers");

    // Step 5: disable arena sphere trigger -> silently drops remaining pair without Exit.
    player::set_behaviour_enabled(arena_trig, false);
    expect(step() == 0, "incremental static triggers: disabling static trigger drops cached pair silently");

    retire_object(mov_go);
    retire_object(stat_go);
    retire_object(rot_go);
    retire_object(small_go);
    retire_object(arena_go);
    shutdown();
}

void exercise_listener_churn(int sync_mode) {
    shutdown();
    auto* zone = player::create_game_object("Zone");
    add<BoxCollider>(zone)->is_trigger = true;
    auto* pending = new MonoBehaviour();
    zone->add_component(pending);
    auto* other = player::create_game_object("Kinematic");
    add<Rigidbody>(other)->dynamics.kinematic = true;
    auto* box = add<BoxCollider>(other);
    auto churn = [] {
        for (int i = 0; i < 2100; ++i) delete new MonoBehaviour();
    };
    sync_transforms();
    churn();
    sync_transforms();
    reset_sync_stats_for_test();
    delete new MonoBehaviour();
    expect(step() == 0 && sync_stats_for_test().listener_events == 2,
           "world sync consumes the pending overflow before the first fixed step");
    auto previous_get_class = il2cpp::il2cpp_object_get_class;
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) { return reinterpret_cast<Il2CppClass*>(&listener); };
    managed::bind_wrapper(pending, il2cpp::il2cpp_object_new(reinterpret_cast<Il2CppClass*>(&listener)));
    il2cpp::il2cpp_object_get_class = previous_get_class;
    pending->did_awake = true;
    if (sync_mode == 1) sync_transforms();
    if (sync_mode == 2) {
        mark_dirty();
        query_scene();
    }
    expect(step() == 1 && received(pending, "OnTriggerStay", box),
           "late binding on an existing script seeds Stay for an established overlap");
    other->transform()->set_position({10, 0, 0});
    expect(step() == 1 && received(pending, "OnTriggerExit", box),
           "late-bound listener observes separation");
    retire_object(zone);
    retire_object(other);
    shutdown();
}

void exercise_listener_aware_trigger_filtering() {
    shutdown();
    settings().auto_sync_transforms = true;

    // 1. Overlapping trigger + dynamic body with no OnTrigger* scripts on either side: 0 callbacks.
    auto* trig_go = player::create_game_object("SilentTrig");
    trig_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* trig_col = add<BoxCollider>(trig_go);
    trig_col->is_trigger = true;

    auto* dyn_go = player::create_game_object("SilentDyn");
    dyn_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* dyn_rb = add<Rigidbody>(dyn_go);
    dyn_rb->dynamics.kinematic = true;
    auto* dyn_col = add<BoxCollider>(dyn_go);

    // Sync before first fixed step, then attach a listener BEFORE the first step:
    // must still receive OnTriggerEnter on the first step (not misclassified as pre-existing overlap).
    sync_transforms();
    for (int i = 0; i < 2100; ++i) delete new MonoBehaviour();  // exceed the lifecycle queue
    auto* pre_script = listen(trig_go);
    expect(step() == 2 && received(pre_script, "OnTriggerEnter", dyn_col) &&
               received(pre_script, "OnTriggerStay", dyn_col),
           "listener attached after sync_transforms but before first step still gets OnTriggerEnter");
    retire_object(pre_script);

    // 2. Post-step AddComponent mid-overlap: actor already existed in an earlier step while overlapping
    //    with no listener, then a listener is attached mid-overlap -> Stay (no spurious Enter), then Exit on separation.
    auto* late_trig_go = player::create_game_object("LateTrig");
    late_trig_go->transform()->set_position({10.f, 0.f, 0.f});
    auto* late_trig_col = add<BoxCollider>(late_trig_go);
    late_trig_col->is_trigger = true;

    auto* late_dyn_go = player::create_game_object("LateDyn");
    late_dyn_go->transform()->set_position({10.f, 0.f, 0.f});
    auto* late_dyn_rb = add<Rigidbody>(late_dyn_go);
    late_dyn_rb->dynamics.kinematic = true;
    auto* late_dyn_col = add<BoxCollider>(late_dyn_go);

    expect(step() == 0, "no listeners on late pair produces zero callbacks");
    // Exercise pure MonoBehaviour removal path (next_object_creation unchanged) before attaching new listener.
    auto* decoy_go = player::create_game_object("Decoy");
    auto* decoy_mb = listen(decoy_go);
    expect(step() == 0, "decoy listener step");
    retire_object(decoy_mb);
    expect(step() == 0, "pure MonoBehaviour removal keeps listener delta tracking in sync");

    // Exercise mixed churn. The removed address can also be reused immediately.
    std::vector<MonoBehaviour*> idle;
    for (int i = 0; i < 256; ++i) idle.push_back(new MonoBehaviour());
    expect(step() == 0, "idle behaviour population");
    reset_sync_stats_for_test();
    delete idle.back();
    idle.pop_back();
    delete new MonoBehaviour();
    auto* late_script = listen(late_trig_go);
    note_object_reclassified(late_script);
    expect(step() == 1 && !received(late_script, "OnTriggerEnter", late_dyn_col) &&
               received(late_script, "OnTriggerStay", late_dyn_col),
           "listener attached mid-overlap after prior step seeds Stay without spurious Enter");
    expect(sync_stats_for_test().listener_events == 6,
           "listener refresh visits only the six lifecycle events, not the idle scripts");
    for (auto* mb : idle) delete mb;
    late_dyn_go->transform()->set_position({25.f, 0.f, 0.f});
    expect(step() == 1 && received(late_script, "OnTriggerExit", late_dyn_col),
           "late listener receives OnTriggerExit upon separation");
    late_dyn_go->transform()->set_position({10.f, 0.f, 0.f});
    expect(step() == 2 && received(late_script, "OnTriggerEnter", late_dyn_col) &&
               received(late_script, "OnTriggerStay", late_dyn_col),
           "re-entering after separation fires OnTriggerEnter and OnTriggerStay");
    retire_object(late_dyn_go);
    retire_object(late_trig_go);

    // 3. CharacterController direct cached trigger overlap: rotated box, capsule, sphere, dynamic trigger,
    //    one-sided listening (only trigger listens vs only controller listens), and layer mismatch.
    auto* cap_trig_go = player::create_game_object("CapTrig");
    cap_trig_go->transform()->set_position({40.f, 0.f, 0.f});
    auto* cap_trig = add<CapsuleCollider>(cap_trig_go);
    cap_trig->is_trigger = true;
    auto* cap_script = listen(cap_trig_go);

    auto* rot_trig_go = player::create_game_object("RotBoxTrig");
    rot_trig_go->transform()->set_position({43.f, 0.f, 0.f});
    rot_trig_go->transform()->set_rotation({0.f, 0.3826834f, 0.f, 0.9238795f});
    auto* rot_trig = add<BoxCollider>(rot_trig_go);
    rot_trig->is_trigger = true;
    // Deliberately NO listener on rot_trig_go!

    auto* dt_go = player::create_game_object("DynTrigCtrl");
    dt_go->transform()->set_position({46.f, 0.f, 0.f});
    auto* dt_rb = add<Rigidbody>(dt_go);
    dt_rb->dynamics.kinematic = true;
    auto* dt_col = add<SphereCollider>(dt_go);
    dt_col->is_trigger = true;
    dt_col->shape.radius = 1.f;
    auto* dt_script = listen(dt_go);

    auto* ctrl_go = player::create_game_object("SilentCtrl");
    ctrl_go->transform()->set_position({40.f, 0.f, 0.f});
    auto* ctrl = add<CharacterController>(ctrl_go);

    // Controller has NO listener yet; overlaps listening capsule trigger -> cap_script gets Enter.
    expect(step() >= 2 && received(cap_script, "OnTriggerEnter", ctrl),
           "non-listening CharacterController triggers listening static CapsuleCollider");
    // Move to non-listening rotated box trigger -> 0 callbacks.
    expect(move(ctrl, {3.f, 0.f, 0.f}) == 0 && step() >= 1 && received(cap_script, "OnTriggerExit", ctrl),
           "CharacterController exits capsule trigger into silent rotated box");
    expect(step() == 0, "non-listening controller in non-listening rotated box produces zero callbacks");

    // Attach listener to CharacterController dynamically mid-overlap -> Stay on rotated box, then Enter on dynamic sphere.
    auto* ctrl_script = listen(ctrl_go);
    expect(step() == 1 && !received(ctrl_script, "OnTriggerEnter", rot_trig) &&
               received(ctrl_script, "OnTriggerStay", rot_trig),
           "dynamically attached controller listener seeds Stay in non-listening rotated box trigger");
    expect(move(ctrl, {3.f, 0.f, 0.f}) == 0 && step() >= 3 &&
               received(ctrl_script, "OnTriggerExit", rot_trig) &&
               received(ctrl_script, "OnTriggerEnter", dt_col) &&
               received(dt_script, "OnTriggerEnter", ctrl),
           "CharacterController exits rotated box and enters dynamic sphere trigger");

    retire_object(ctrl_go);
    retire_object(dt_go);
    retire_object(rot_trig_go);
    retire_object(cap_trig_go);
    retire_object(decoy_go);
    retire_object(dyn_go);
    retire_object(trig_go);
    shutdown();
}

void exercise_stationary_controller_static_trigger_lifecycle() {
    shutdown();
    settings().auto_sync_transforms = true;

    auto* ctrl_go = player::create_game_object("StationaryCtrl");
    ctrl_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* ctrl = add<CharacterController>(ctrl_go);
    auto* ctrl_script = listen(ctrl_go);

    auto* trig_a_go = player::create_game_object("StaticTrigA");
    trig_a_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* trig_a = add<BoxCollider>(trig_a_go);
    trig_a->is_trigger = true;
    auto* trig_a_script = listen(trig_a_go);

    // Initial step: stationary controller enters StaticTrigA.
    expect(step() == 4 && received(ctrl_script, "OnTriggerEnter", trig_a) &&
               received(ctrl_script, "OnTriggerStay", trig_a) &&
               received(trig_a_script, "OnTriggerEnter", ctrl) &&
               received(trig_a_script, "OnTriggerStay", ctrl),
           "stationary controller: initial OnTriggerEnter + OnTriggerStay");

    // Multiple stationary steps: cached static-trigger overlap keeps emitting OnTriggerStay.
    for (int i = 0; i < 3; ++i) {
        expect(step() == 2 && !received(ctrl_script, "OnTriggerEnter", trig_a) &&
                   received(ctrl_script, "OnTriggerStay", trig_a) &&
                   received(trig_a_script, "OnTriggerStay", ctrl),
               "stationary controller: cached overlap emits OnTriggerStay across idle steps");
    }

    // Add a second static trigger overlapping the stationary controller -> Enter on B + Stay on A.
    auto* trig_b_go = player::create_game_object("StaticTrigB");
    trig_b_go->transform()->set_position({0.25f, 0.f, 0.f});
    auto* trig_b = add<BoxCollider>(trig_b_go);
    trig_b->is_trigger = true;
    auto* trig_b_script = listen(trig_b_go);
    expect(step() == 6 && received(ctrl_script, "OnTriggerEnter", trig_b) &&
               received(trig_b_script, "OnTriggerEnter", ctrl) &&
               received(ctrl_script, "OnTriggerStay", trig_a) &&
               received(trig_a_script, "OnTriggerStay", ctrl),
           "stationary controller: newly added static trigger fires Enter while existing stays");

    // Move StaticTrigB away while controller stays stationary -> Exit on B + Stay on A.
    trig_b_go->transform()->set_position({10.f, 0.f, 0.f});
    expect(step() == 4 && received(ctrl_script, "OnTriggerExit", trig_b) &&
               received(trig_b_script, "OnTriggerExit", ctrl) &&
               received(ctrl_script, "OnTriggerStay", trig_a),
           "stationary controller: moving static trigger away fires OnTriggerExit");

    // Move StaticTrigB back onto stationary controller -> fresh Enter on B + Stay on A.
    trig_b_go->transform()->set_position({0.f, 0.f, 0.f});
    expect(step() == 6 && received(ctrl_script, "OnTriggerEnter", trig_b) &&
               received(trig_b_script, "OnTriggerEnter", ctrl) &&
               received(ctrl_script, "OnTriggerStay", trig_a),
           "stationary controller: moving static trigger back fires OnTriggerEnter");

    // Retire StaticTrigA while stationary -> A drops cleanly, B stays.
    retire_object(trig_a_go);
    expect(step() == 2 && !received(ctrl_script, "OnTriggerStay", trig_a) &&
               received(ctrl_script, "OnTriggerStay", trig_b) &&
               received(trig_b_script, "OnTriggerStay", ctrl),
           "stationary controller: retiring overlapping static trigger leaves other cached trigger intact");

    // Retire StaticTrigB (last static trigger in scene) -> 0 callbacks.
    retire_object(trig_b_go);
    expect(step() == 0, "stationary controller: retiring last static trigger drops all overlaps cleanly");

    // Add StaticTrigC at stationary controller position -> enters cleanly after empty-trigger phase.
    auto* trig_c_go = player::create_game_object("StaticTrigC");
    trig_c_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* trig_c = add<BoxCollider>(trig_c_go);
    trig_c->is_trigger = true;
    auto* trig_c_script = listen(trig_c_go);
    expect(step() == 4 && received(ctrl_script, "OnTriggerEnter", trig_c) &&
               received(trig_c_script, "OnTriggerEnter", ctrl),
           "stationary controller: static trigger added after empty state fires OnTriggerEnter");

    retire_object(trig_c_go);
    retire_object(ctrl_go);
    shutdown();
}

void exercise_in_place_child_collider_triggers() {
    shutdown();
    settings().auto_sync_transforms = true;

    // Actor A: kinematic Rigidbody with one animated solid child bone and one trigger child.
    auto* actor_a = player::create_game_object("AnimActorA");
    actor_a->transform()->set_position({0.f, 0.f, 0.f});
    auto* rb_a = add<Rigidbody>(actor_a);
    rb_a->dynamics.kinematic = true;
    auto* script_a = listen(actor_a);

    auto* solid_bone = player::create_game_object("SolidBone");
    solid_bone->transform()->set_parent(actor_a->transform(), false);
    solid_bone->transform()->set_local_position({0.f, 0.f, 0.f});
    auto* solid_col = add<BoxCollider>(solid_bone);

    auto* own_trig_go = player::create_game_object("OwnTrig");
    own_trig_go->transform()->set_parent(actor_a->transform(), false);
    own_trig_go->transform()->set_local_position({0.f, 0.f, 5.f});
    auto* own_trig = add<BoxCollider>(own_trig_go);
    own_trig->is_trigger = true;
    auto* own_trig_script = listen(own_trig_go);

    // Static solid overlapping Actor A's own trigger at z=5.
    auto* st_solid_go = player::create_game_object("StaticSolid");
    st_solid_go->transform()->set_position({0.f, 0.f, 5.f});
    auto* st_solid = add<BoxCollider>(st_solid_go);

    // Static trigger at x=4.
    auto* st_trig_go = player::create_game_object("StaticTrig");
    st_trig_go->transform()->set_position({4.f, 0.f, 0.f});
    auto* st_trig = add<BoxCollider>(st_trig_go);
    st_trig->is_trigger = true;
    auto* st_trig_script = listen(st_trig_go);

    // Actor B: stationary kinematic Rigidbody with a dynamic trigger at x=8.
    auto* actor_b = player::create_game_object("DynTrigActorB");
    actor_b->transform()->set_position({8.f, 0.f, 0.f});
    auto* rb_b = add<Rigidbody>(actor_b);
    rb_b->dynamics.kinematic = true;
    auto* dyn_trig = add<BoxCollider>(actor_b);
    dyn_trig->is_trigger = true;
    auto* script_b = listen(actor_b);

    // Initial step: OwnTrig enters StaticSolid; capture Actor A's BodyId.
    expect(step() >= 2 && received(own_trig_script, "OnTriggerEnter", st_solid),
           "in-place triggers: Actor A own trigger initially enters static solid");
    auto hit_a0 = query_scene()->raycast({0.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
    expect(hit_a0.has_value(), "in-place triggers: initial raycast hits Actor A solid bone");
    const BodyId id_a = hit_a0 ? hit_a0->body : no_body;
    const uint64_t full_evals_before = query_scene()->dynamic_trigger_full_evals_for_test();

    // Move Actor A's solid bone into StaticTrig (x=4): StaticTrig enters, OwnTrig stays (no false Enter/Exit),
    // BodyId unchanged, and Actor A's own DynamicTriggerCache is NOT rebuilt!
    solid_bone->transform()->set_local_position({4.f, 0.f, 0.f});
    expect(step() >= 4 && received(st_trig_script, "OnTriggerEnter", solid_col) &&
               received(script_a, "OnTriggerEnter", st_trig) &&
               received(own_trig_script, "OnTriggerStay", st_solid) &&
               !received(own_trig_script, "OnTriggerEnter", st_solid),
           "in-place triggers: moved solid bone enters static trigger while own trigger stays");
    auto hit_a1 = query_scene()->raycast({4.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
    expect(hit_a1 && hit_a1->body == id_a, "in-place triggers: Actor A BodyId preserved on solid bone move");
    expect(query_scene()->dynamic_trigger_full_evals_for_test() == full_evals_before,
           "in-place triggers: moving solid bone does not invalidate Actor A own DynamicTriggerCache");

    // Move Actor A's solid bone from StaticTrig (x=4) into Actor B's dynamic trigger (x=8):
    // StaticTrig exits, Actor B's dynamic trigger enters, OwnTrig still stays!
    solid_bone->transform()->set_local_position({8.f, 0.f, 0.f});
    expect(step() >= 6 && received(st_trig_script, "OnTriggerExit", solid_col) &&
               received(script_b, "OnTriggerEnter", solid_col) &&
               received(script_a, "OnTriggerEnter", dyn_trig) &&
               received(own_trig_script, "OnTriggerStay", st_solid),
           "in-place triggers: moved solid bone exits static trigger and enters Actor B dynamic trigger");
    expect(query_scene()->dynamic_trigger_full_evals_for_test() == full_evals_before,
           "in-place triggers: solid bone entering dynamic trigger still avoids rebuilding Actor A own trigger cache");

    // Move Actor A's solid bone back to origin -> Actor B exits cleanly.
    solid_bone->transform()->set_local_position({0.f, 0.f, 0.f});
    expect(step() >= 3 && received(script_b, "OnTriggerExit", solid_col) &&
               received(script_a, "OnTriggerExit", dyn_trig) &&
               received(own_trig_script, "OnTriggerStay", st_solid),
           "in-place triggers: moving solid bone out exits Actor B dynamic trigger");

    // Move Actor A's trigger child out of StaticSolid -> OnTriggerExit fires, BodyId still preserved.
    own_trig_go->transform()->set_local_position({0.f, 0.f, 15.f});
    expect(step() >= 1 && received(own_trig_script, "OnTriggerExit", st_solid),
           "in-place triggers: moving trigger child out fires OnTriggerExit");
    auto hit_a2 = query_scene()->raycast({0.f, 3.f, 0.f}, {0.f, -1.f, 0.f}, 6.f);
    expect(hit_a2 && hit_a2->body == id_a, "in-place triggers: Actor A BodyId preserved on trigger child move");
    expect(query_scene()->dynamic_trigger_full_evals_for_test() == full_evals_before + 1,
           "in-place triggers: moving trigger child invalidates Actor A DynamicTriggerCache");

    // Move Actor A's trigger child back into StaticSolid -> OnTriggerEnter fires.
    own_trig_go->transform()->set_local_position({0.f, 0.f, 5.f});
    expect(step() >= 2 && received(own_trig_script, "OnTriggerEnter", st_solid),
           "in-place triggers: moving trigger child back fires OnTriggerEnter");

    retire_object(actor_b);
    retire_object(st_trig_go);
    retire_object(st_solid_go);
    retire_object(actor_a);
    shutdown();
}

void exercise_simultaneous_child_pose_and_layer_exit() {
    shutdown();
    settings().auto_sync_transforms = true;
    const auto saved_layers = settings().layers;
    // Exclude layer 8 from colliding/triggering with layer 0.
    settings().layers[0] &= ~(1u << 8);
    settings().layers[8] &= ~(1u << 0);

    // Stationary dynamic trigger on layer 0.
    auto* trig_go = player::create_game_object("StationaryDynTrig");
    trig_go->layer = 0;
    trig_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* trig_rb = add<Rigidbody>(trig_go);
    trig_rb->dynamics.kinematic = true;
    auto* trig_col = add<BoxCollider>(trig_go);
    trig_col->is_trigger = true;
    auto* trig_script = listen(trig_go);

    // Kinematic Rigidbody with a child solid collider initially overlapping the trigger on layer 0.
    auto* actor_go = player::create_game_object("CompoundMover");
    actor_go->layer = 0;
    actor_go->transform()->set_position({0.f, 0.f, 0.f});
    auto* actor_rb = add<Rigidbody>(actor_go);
    actor_rb->dynamics.kinematic = true;
    auto* actor_script = listen(actor_go);

    auto* child_go = player::create_game_object("ChildSolid");
    child_go->layer = 0;
    child_go->transform()->set_parent(actor_go->transform(), false);
    child_go->transform()->set_local_position({0.f, 0.f, 0.f});
    auto* child_col = add<BoxCollider>(child_go);

    // Step 1: initial overlap populates stationary trigger's dyn_pairs while actor_go still has
    // dyn_pose_valid == false.
    expect(step() == 4 && received(trig_script, "OnTriggerEnter", child_col) &&
               received(trig_script, "OnTriggerStay", child_col) &&
               received(actor_script, "OnTriggerEnter", trig_col) &&
               received(actor_script, "OnTriggerStay", trig_col),
           "simultaneous pose+layer exit: initial step fires Enter + Stay");

    // Immediately move the child solid out AND switch its layer to excluded layer 8 in the same step.
    child_go->transform()->set_local_position({10.f, 0.f, 0.f});
    child_go->layer = 8;
    bump_layer_generation_for(child_go);

    // Step 2: must emit OnTriggerExit cleanly (not Stay).
    expect(step() == 2 && received(trig_script, "OnTriggerExit", child_col) &&
               received(actor_script, "OnTriggerExit", trig_col) &&
               !received(trig_script, "OnTriggerStay", child_col) &&
               !received(actor_script, "OnTriggerStay", trig_col),
           "simultaneous pose+layer exit: next step fires OnTriggerExit");

    // Steps 3-4: no further trigger callbacks.
    expect(step() == 0, "simultaneous pose+layer exit: step 3 emits no callbacks");
    expect(step() == 0, "simultaneous pose+layer exit: step 4 emits no callbacks");

    retire_object(actor_go);
    retire_object(trig_go);
    settings().layers = saved_layers;
    shutdown();
}

void exercise_dirty_rig() {
    shutdown();
    settings().auto_sync_transforms = true;
    auto* root = player::create_game_object("Root");
    add<Rigidbody>(root)->dynamics.kinematic = true;
    auto* script = listen(root);
    auto* spare = player::create_game_object("Branch");
    spare->transform()->set_parent(root->transform(), false);
    auto* bone = player::create_game_object("Bone");
    bone->transform()->set_parent(root->transform(), false);
    auto* shape = add<BoxCollider>(bone);
    std::vector<BoxCollider*> zones;
    for (int i = 0; i < 41; ++i) {
        auto* go = player::create_game_object("Zone");
        go->transform()->set_position({float(i * 3), 0, 0});
        auto* zone = add<BoxCollider>(go);
        zone->is_trigger = true;
        zones.push_back(zone);
    }
    sync_transforms();
    expect(!spare->transform()->physics3d_watched, "non-physical rig branch starts unwatched");
    expect(step() == 2 && calls[0].message == "OnTriggerEnter" && calls[1].message == "OnTriggerStay",
           "enter precedes stay on the initial step");
    reset_sync_stats_for_test();
    bone->transform()->set_local_position({120, 0, 0});
    expect(step() == 3 && calls[0].message == "OnTriggerExit" && calls[0].other == zones.front() &&
           calls[1].message == "OnTriggerEnter" && calls[1].other == zones.back() &&
           calls[2].message == "OnTriggerStay" && calls[2].other == zones.back(),
           "crossing trigger groups exits before enter and stay");
    expect(!sync_stats_for_test().full_syncs, "moving a child stays incremental");
    auto* added = add<BoxCollider>(spare);
    expect(step() == 3 && received(script, "OnTriggerEnter", zones.front()) &&
           spare->transform()->physics3d_watched, "adding a sibling discovers a previously unwatched branch");
    auto ray = [](float x) {
        const auto hit = query_scene(1)->raycast({x, 3, 0}, {0, -1, 0}, 6, {1, 0});
        return hit ? hit->collider : 0u;
    };
    spare->transform()->set_local_position({6, 0, 0});
    expect(ray(6) == added->creation && ray(120) == shape->creation, "both attachments survive dirty sync");
    spare->transform()->set_parent(nullptr, true);
    root->transform()->set_position({3, 0, 0});
    expect(ray(6) == added->creation && ray(123) == shape->creation && !ray(9),
           "detached sibling remains static when former parent moves");
    retire_object(added);
    expect(!ray(6), "removed sibling no longer appears in cached rays");
    retire_object(spare);
    retire_object(root);
    for (auto* zone : zones) retire_object(zone->game_object);
    shutdown();
}

void benchmark_mixed_motion() {
    auto scene = Scene::create({}, kDefaultContactOffset, kDefaultBounceThreshold, 1);
    const Box unit{{0.5f, 0.5f, 0.5f}};
    std::vector<BodyId> moving;
    for (unsigned i = 0; i < 256; ++i) {
        const Pose pose{{float(i * 3), 0, 0}};
        auto id = scene->add({unit, pose, Motion::Kinematic, 1, 0, ~0u, i + 1, i < 20});
        if (i < 10) moving.push_back(id);
        if (i < 20) scene->add({unit, pose, Motion::Static, 1, 0, ~0u, i + 300});
    }
    for (unsigned i = 0; i < 20; ++i) {
        auto id = scene->add({unit, {{float(i * 3), 10, 0}}, Motion::Dynamic, 1, 0, ~0u, i + 400});
        scene->set_sleeping(id, true);
    }
    using Clock = std::chrono::steady_clock;
    Clock::duration simulation{}, sampling{};
    constexpr int n = 4000;
    size_t overlaps = 0;
    for (int i = 0; i < n + 100; ++i) {
        for (size_t j = 0; j < moving.size(); ++j)
            scene->set_pose(moving[j], {{float(j * 3) + (i & 1) * 0.125f, 0, 0}});
        const auto start = Clock::now();
        if (!scene->step(0.02f)) {
            expect(false, "mixed scene step failed");
            return;
        }
        const auto after_step = Clock::now();
        const auto count = scene->sample_trigger_pairs().size();
        const auto end = Clock::now();
        if (i >= 100) {
            simulation += after_step - start;
            sampling += end - after_step;
            overlaps += count;
        }
    }
    expect(overlaps == 20 * n, "ten moving and ten stationary triggers retain their pairs");
    std::printf("mixed us/step simulation %.3f trigger_pairs %.3f\n",
                std::chrono::duration<double, std::micro>(simulation).count() / n,
                std::chrono::duration<double, std::micro>(sampling).count() / n);
}

// Run with RADICAL_PROFILE=1 and --benchmark. No wall-clock thresholds in CTest.
void benchmark(bool sync_cases) {
    profile::set_main_thread();
    expect(profile::enabled(), "benchmark requires RADICAL_PROFILE=1");
    if (!profile::enabled()) return;
    struct CastHit {
        Vector3 point, normal;
        uint32_t face;
        float distance;
        Vector2 uv;
        int32_t collider;
    };
    auto cast = test_icall<bool (*)(const int32_t*, const Vector3*, const Vector3*, const Vector3*,
                                    const Quaternion*, float, CastHit*, int32_t, int32_t)>(
        "UnityEngine.PhysicsScene::Query_BoxCast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
    if (!cast) return;
    static int component_type, body_type;
    managed::classes.component = reinterpret_cast<Il2CppClass*>(&component_type);
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* c) {
        return c == reinterpret_cast<Il2CppClass*>(&body_type) ? "Rigidbody" : "Listener";
    };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) { return "UnityEngine"; };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass*, Il2CppClass* base, bool) {
        return base == managed::classes.component;
    };
    settings().auto_sync_transforms = true;
    std::vector<GameObject*> objects;
    auto create = [&](Vector3 position) {
        auto* go = player::create_game_object("Body");
        objects.push_back(go);
        go->transform()->set_position(position);
        return go;
    };
    if (sync_cases) {
        benchmark_mixed_motion();
        struct Ray { Vector3 origin, direction; };
        auto raycast = test_icall<bool (*)(const int32_t*, const Ray*, float, CastHit*, int32_t, int32_t)>(
            "UnityEngine.PhysicsScene::Internal_Raycast_Injected(UnityEngine.PhysicsScene&,UnityEngine.Ray&,System.Single,UnityEngine.RaycastHit&,System.Int32,UnityEngine.QueryTriggerInteraction)");
        if (!raycast) return;
        constexpr int n = 10000;
        for (int i = 0; i < 500; ++i)
            add<BoxCollider>(create({float(i * 3), 0, 0}))->is_trigger = true;
        std::vector<Transform*> bones;
        for (int i = 0; i < 20; ++i) {
            auto* root = create({float(i * 3), 0, 0});
            add<Rigidbody>(root)->dynamics.kinematic = true;
            listen(root);
            auto* bone = create({});
            bone->transform()->set_parent(root->transform(), false);
            add<BoxCollider>(bone);
            bones.push_back(bone->transform());
            // Non-physical branches on the same rig.
            for (int j = 0; j < 8; ++j) {
                auto* branch = root->transform();
                for (int k = 0; k < 5; ++k) {
                    auto* node = create({})->transform();
                    node->set_parent(branch, false);
                    branch = node;
                }
            }
        }
        sync_transforms();
        for (int i = 0; i < 32; ++i) step();
        auto* sync = profile::counter("physics3d: fixed_sync");
        auto* pairs = profile::counter("physics3d: trigger_pairs");
        const auto s = sync->total_ns.load(), p = pairs->total_ns.load();
        reset_sync_stats_for_test();
        size_t callbacks = 0;
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < 10; ++j)
                bones[j]->set_position({float(j * 3) + (i & 1) * 0.125f, 0, 0});
            callbacks += step();
        }
        std::printf("us/step fixed_sync %.3f trigger_pairs %.3f full_syncs %llu\n",
                    double(sync->total_ns - s) / (1000 * n), double(pairs->total_ns - p) / (1000 * n),
                    static_cast<unsigned long long>(sync_stats_for_test().full_syncs));
        expect(callbacks == 20 * n && !sync_stats_for_test().full_syncs, "20 stays per incremental step");
        for (auto* go : objects) retire_object(go);
        objects.clear();
        shutdown();
        settings().auto_sync_transforms = true;
        BoxCollider* wall = nullptr;
        for (int i = 0; i < 500; ++i) {
            auto* box = add<BoxCollider>(create({4.f, float(i * 3), 0}));
            if (!i) wall = box;
        }
        std::vector<Transform*> movers;
        for (int i = 0; i < 20; ++i) {
            auto* go = create({1.f, float(i * 3 + 3), 0});
            add<BoxCollider>(go);
            add<Rigidbody>(go)->dynamics.use_gravity = false;
            movers.push_back(go->transform());
        }
        const int32_t scene = 0;
        const Vector3 half{0.25f, 0.25f, 0.25f};
        const Quaternion rotation{0, 0, 0, 1};
        sync_transforms();
        reset_sync_stats_for_test();
        for (bool box : {false, true}) {
            for (bool moving : {false, true}) {
                constexpr int casts = n * 4;
                int hits = 0;
                std::chrono::steady_clock::time_point start;
                for (int i = 0; i < casts + 200; ++i) {
                    if (i == 200) start = std::chrono::steady_clock::now();
                    const Ray ray{{moving ? (i & 1) * 0.125f : 0.f, 0, 0}, {1, 0, 0}};
                    if (moving) movers[i % 20]->set_position({1.f + ((i / 20) & 1) * 0.25f, float(i % 20 * 3 + 3), 0});
                    CastHit hit{};
                    const bool ok = box ? cast(&scene, &ray.origin, &half, &ray.direction, &rotation, 8, &hit, 1, 1)
                                        : raycast(&scene, &ray, 8, &hit, 1, 1);
                    if (i >= 200) hits += ok && hit.collider == wall->instance_id;
                }
                const auto elapsed = std::chrono::steady_clock::now() - start;
                std::printf("%s us/%s %.3f\n", moving ? "moving" : "repeat", box ? "BoxCast" : "Raycast",
                            std::chrono::duration<double, std::micro>(elapsed).count() / casts);
                expect(hits == casts && !sync_stats_for_test().full_syncs, "incremental queries hit the wall");
            }
        }
        for (auto* go : objects) retire_object(go);
        shutdown();
        return;
    }
    for (int i = 0; i < 512; ++i) {
        auto* zone = create({float(i * 3), 0, 0});
        add<BoxCollider>(zone)->is_trigger = true;
        if (i < 16) listen(zone);
        if (i < 256) {
            auto* body = create({float(i * 3), 0, 0});
            add<BoxCollider>(body);
            auto* rb = fast_object_cast<Rigidbody>(player::add_component(
                body, reinterpret_cast<Il2CppClass*>(&body_type)));
            rb->dynamics.kinematic = true;
        }
    }
    auto* wall = add<BoxCollider>(create({4, 8, 0}));
    auto* mover = objects[1]->transform();
    const int32_t scene = 0;
    const Vector3 half{0.25f, 0.25f, 0.25f}, dir{1, 0, 0};
    const Quaternion rotation{0, 0, 0, 1};
    auto sweep = [&](float x) {
        const Vector3 origin{x, 8, 0};
        CastHit hit{};
        return cast(&scene, &origin, &half, &dir, &rotation, 8.f, &hit, 1, 1) &&
               hit.collider == wall->instance_id;
    };
    auto* sync = profile::counter("physics3d: fixed_sync");
    auto* pairs = profile::counter("physics3d: trigger_pairs");
    auto* dispatch = profile::counter("physics3d: dispatch");
    for (int i = 0; i < 32; ++i) step();
    expect(step() == 16 && sweep(0), "benchmark has 16 persistent overlaps and a box hit");
    constexpr int n = 10000;
    reset_sync_stats_for_test();
    for (bool moving : {false, true}) {
        const auto s = sync->total_ns.load(), p = pairs->total_ns.load(), d = dispatch->total_ns.load();
        for (int i = 0; i < n; ++i) {
            if (moving) mover->set_position({(i & 1) * 0.125f, 0, 0});
            step();
        }
        std::printf("%s ns/step fixed_sync %.1f trigger_pairs %.1f dispatch %.1f\n",
                    moving ? "moving" : "idle", double(sync->total_ns - s) / n,
                    double(pairs->total_ns - p) / n, double(dispatch->total_ns - d) / n);
    }
    for (bool varying : {false, true}) {
        int hits = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i) hits += sweep(varying ? (i & 1) * 0.125f : 0.f);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::printf("%s ns/BoxCast %.1f\n", varying ? "varying" : "repeat",
                    std::chrono::duration<double, std::nano>(elapsed).count() / n);
        expect(hits == n, "all benchmark sweeps hit the wall");
    }
    expect(!sync_stats_for_test().full_syncs, "no full resync after warmup");
    for (auto* go : objects) retire_object(go);
    shutdown();
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    install_methods();
    if (argc == 2 && (std::string(argv[1]) == "--benchmark" || std::string(argv[1]) == "--benchmark-sync")) {
        benchmark(std::string(argv[1]) == "--benchmark-sync");
        return summary("physics3d_benchmark");
    }
    exercise_dirty_rig();
    exercise_idle_simulation_skip();
    exercise_incremental_static_triggers();
    for (int mode : {0, 1, 2}) exercise_listener_churn(mode);
    exercise_listener_aware_trigger_filtering();
    exercise_stationary_controller_static_trigger_lifecycle();
    exercise_in_place_child_collider_triggers();
    exercise_simultaneous_child_pose_and_layer_exit();
    exercise();
    shutdown();
    return summary("physics3d_triggers");
}
