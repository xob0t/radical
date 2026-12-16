// Drive the fixed step and the real player dispatcher, substituting only the managed methods.
#include <cstdlib>
#include <functional>
#include <string>

#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "player/player.h"
#include "scripting/managed.h"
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
int listener, collider;

void install_methods() {
    using namespace il2cpp;
    il2cpp_class_get_name = [](Il2CppClass*) { return "Listener"; };
    il2cpp_class_get_namespace = [](Il2CppClass*) { return "Test"; };
    il2cpp_class_get_parent = il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp_class_get_methods = [](Il2CppClass*, void** it) -> const MethodInfo* {
        static const char* names[] = {"OnTriggerEnter", "OnTriggerStay", "OnTriggerExit"};
        auto i = reinterpret_cast<uintptr_t>(*it);
        if (i == std::size(names)) return nullptr;
        *it = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<const MethodInfo*>(names[i]);
    };
    il2cpp_method_get_name = [](const MethodInfo* method) { return reinterpret_cast<const char*>(method); };
    il2cpp_method_get_param_count = [](const MethodInfo*) { return 1u; };
    il2cpp_method_get_param = [](const MethodInfo*, uint32_t) -> const Il2CppType* { return nullptr; };
    il2cpp_type_is_byref = [](const Il2CppType*) { return false; };
    il2cpp_method_is_instance = [](const MethodInfo*) { return true; };
    il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** dst, void* value) { *dst = value; };
    il2cpp_object_new = [](const Il2CppClass*) { return static_cast<Il2CppObject*>(std::calloc(1, 64)); };
    il2cpp_runtime_invoke = [](const MethodInfo* method, void* self, void** args, Il2CppException**) -> Il2CppObject* {
        auto* script = reinterpret_cast<MonoBehaviour*>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        auto* other = reinterpret_cast<Behaviour*>(managed::cached_ptr(static_cast<Il2CppObject*>(args[0])));
        calls.push_back({script, il2cpp_method_get_name(method), other});
        if (on_enter && calls.back().message == "OnTriggerEnter") on_enter();
        return nullptr;
    };
}

template<class T>
T* add(GameObject* go) {
    auto* c = new T();
    go->add_component(c);
    c->managed_class = reinterpret_cast<Il2CppClass*>(&collider);
    return c;
}

MonoBehaviour* listen(GameObject* go) {
    auto* mb = add<MonoBehaviour>(go);
    mb->managed_class = reinterpret_cast<Il2CppClass*>(&listener);
    mb->did_awake = true;
    return mb;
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
    expect(set_instance_id(capsule, 65432) && step() == 2 && received(disabled, "OnTriggerStay", capsule),
           "rebuilding and reassigning an ID maintains the same overlap");
    capsule->enabled = false;
    sync_transforms();
    capsule->enabled = true;
    expect(step() == 4 && received(disabled, "OnTriggerEnter", capsule),
           "explicit sync removes disabled collider even when it returns before the next step");
    body->move_position = Vector3{5, 0, 0};
    expect(step() == 2 && received(parent_script, "OnTriggerExit", trigger) && step() == 0,
           "kinematic target exits after simulation, once");
    capsule->is_trigger = true;
    body->move_position = Vector3{};
    expect(step() == 6 && received(child_script, "OnTriggerEnter", trigger) &&
           received(parent_script, "OnTriggerEnter", trigger), "trigger child and its body both receive messages");
    trigger->enabled = false;
    expect(step() == 0, "disable silently removes a pair");
    trigger->enabled = true;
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
    replacement->enabled = false;
    expect(step() == 0, "disabled recipient drops its pair");

    auto* ball = add<SphereCollider>(child);
    auto attached = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Collider::get_attachedRigidbody()");
    expect(attached && attached(managed::wrapper_of(ball)) == managed::wrapper_of(body),
           "sphere attachedRigidbody resolves the parent wrapper");
    ball->is_trigger = true;
    child->transform()->local_scale = {1, 3, 1};
    child->transform()->set_local_position({1.75f, 0, 0});
    expect(step() == 4 && received(disabled, "OnTriggerEnter", ball) &&
           received(child_script, "OnTriggerEnter", trigger), "scaled sphere trigger notifies both sides");
    ball->shape.radius = 0.25f;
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
}

}  // namespace

int main() {
    install_methods();
    exercise();
    shutdown();
    return summary("physics3d_triggers");
}
