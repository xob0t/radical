// Drive the fixed step and the real player dispatcher, substituting only the managed methods.
#include <functional>
#include <string>

#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "listeners.h"
#include "test_assert.h"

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

}  // namespace

int main() {
    install_methods();
    exercise();
    shutdown();
    return summary("physics3d_triggers");
}
