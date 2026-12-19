// The real PhysX fixed step, player dispatch and Unity 2020 argument builder,
// with synthetic metadata and a recording managed listener.
#include <cmath>
#include <cstring>
#include <functional>

#include "bindings/box_collider.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#include "listeners.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::physics3d;
using namespace radical::test;

namespace {

struct Point {
    Vector3 position, normal;
    int32_t self, other;
    float separation;
};
struct Collision {
    void* header[2];
    Vector3 impulse, relative;
    Il2CppObject *body, *collider;
    int32_t count;
    Point *contacts, *legacy;
};
struct Call {
    MonoBehaviour* receiver;
    std::string message;
    Collision* arg;
};
std::vector<Call> calls;
std::function<void()> on_enter;
int collision_type, point_type;

void install_methods() {
    install_listeners();
    using namespace il2cpp;
    il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) {
        static const Il2CppAssembly* assembly = nullptr;
        *n = 1;
        return &assembly;
    };
    il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp_image_get_name = [](const Il2CppImage*) { return "UnityEngine.PhysicsModule.dll"; };
    il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char* name) -> Il2CppClass* {
        if (!std::strcmp(name, "Collision")) return reinterpret_cast<Il2CppClass*>(&collision_type);
        if (!std::strcmp(name, "ContactPoint")) return reinterpret_cast<Il2CppClass*>(&point_type);
        return nullptr;
    };
    il2cpp_class_get_field_from_name = [](Il2CppClass*, const char* name) -> FieldInfo* {
        static struct { const char* name; size_t offset; } fields[] = {
            {"m_Impulse", offsetof(Collision, impulse)}, {"m_RelativeVelocity", offsetof(Collision, relative)},
            {"m_Body", offsetof(Collision, body)}, {"m_Collider", offsetof(Collision, collider)},
            {"m_ContactCount", offsetof(Collision, count)}, {"m_ReusedContacts", offsetof(Collision, contacts)},
        };
        for (auto& f : fields)
            if (!std::strcmp(name, f.name)) return reinterpret_cast<FieldInfo*>(&f.offset);
        return nullptr;
    };
    il2cpp_field_get_offset = [](FieldInfo* f) { return *reinterpret_cast<size_t*>(f); };
    il2cpp_class_array_element_size = [](const Il2CppClass*) { return int(sizeof(Point)); };
    il2cpp_array_new = [](Il2CppClass* type, uintptr_t n) {
        check(type == reinterpret_cast<Il2CppClass*>(&point_type), "typed ContactPoint array");
        return static_cast<Il2CppArray*>(std::calloc(n + 1, sizeof(Point)));
    };
    il2cpp_array_data_ptr = [](Il2CppArray* array) { return static_cast<void*>(array); };
    il2cpp_runtime_invoke = [](const MethodInfo* m, void* self, void** args, Il2CppException**) -> Il2CppObject* {
        auto* script = reinterpret_cast<MonoBehaviour*>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        const std::string message = il2cpp_method_get_name(m);
        if (message.find("OnCollision") == 0) {
            calls.push_back({script, message, static_cast<Collision*>(args[0])});
            if (on_enter && message == "OnCollisionEnter") on_enter();
        }
        return nullptr;
    };
}

size_t step() {
    calls.clear();
    fixed_update(0.02f);
    return calls.size();
}

Collision* received(MonoBehaviour* mb, const char* message) {
    for (const auto& call : calls)
        if (call.receiver == mb && call.message == message) return call.arg;
    return nullptr;
}

void exercise() {
    auto resolve = test_icall<Il2CppObject* (*)(int32_t)>("UnityEngine.ContactPoint::GetColliderByInstanceID(System.Int32)");
    auto* floor = player::create_game_object("Floor");
    auto* base = add<BoxCollider>(floor);
    auto* disabled = listen(floor);
    disabled->enabled = false;
    floor->layer = 31;
    auto* root = player::create_game_object("Root");
    auto* child = player::create_game_object("Child");
    child->transform()->set_parent(root->transform(), false);
    auto* box = add<BoxCollider>(child);
    auto* listener = listen(root);
    listen(child);
    root->transform()->set_position({0, 1, 0});
    sync_transforms();
    expect(step() == 0, "static pair");
    auto* rb = add<Rigidbody>(root);
    rb->dynamics.kinematic = true;
    expect(step() == 0, "kinematic against static");
    rb->dynamics.kinematic = false;
    rb->dynamics.use_gravity = false;
    settings().layers[31] &= ~1u;
    expect(step() == 0, "static mask rejects");
    settings().layers[31] |= 1u;
    settings().layers[0] &= ~(1u << 31);
    expect(step() == 0, "dynamic mask rejects");
    settings().layers[0] |= 1u << 31;
    rb->velocity.linear.y = -2;
    expect(step() == 2, "one Enter on each side, no Stay or extra child callback");
    auto* a = received(disabled, "OnCollisionEnter");
    auto* b = received(listener, "OnCollisionEnter");
    expect(a && b && a != b && a->count > 0 && a->count == b->count, "both recipients get contacts");
    if (!a || !b || !a->count || !resolve) return;
    expect(a->body == managed::wrapper_of(rb) && a->collider == managed::wrapper_of(box) &&
           !b->body && b->collider == managed::wrapper_of(base), "other body and collider wrappers");
    expect_near(a->relative.y, -2, 0.001, "pre-solver relative velocity");
    expect_near(b->relative.y, 2, 0.001, "opposite relative velocity");
    expect(std::abs(a->impulse.y) > 1.9f && a->impulse.y == b->impulse.y && !a->legacy,
           "both recipients see the same pair impulse");
    for (int i = 0; i < a->count; ++i) {
        const auto& p = a->contacts[i];
        const auto& q = b->contacts[i];
        expect(resolve(p.self) == b->collider && resolve(p.other) == a->collider &&
               q.self == p.other && q.other == p.self, "ContactPoint collider identities");
        expect_near(p.position.y, 0.5, 0.001, "world contact point");
        expect_near(p.separation, 0, 0.001, "touching separation");
        expect(p.normal.y < -0.99f && q.normal.y > 0.99f, "normal towards recipient");
    }
    expect(!resolve(rb->instance_id) && !resolve(0), "non-colliders do not resolve");
    rb->dynamics.mass = 2;
    expect(set_instance_id(box, 65432) && step() == 2 && received(listener, "OnCollisionStay"),
           "rebuilt actor and reassigned ID preserve the contact");
    for (int i = 0; i < 100; ++i) step();
    expect(step() == 0, "sleep suppresses Stay");
    root->transform()->set_position({0, 3, 0});
    expect(step() == 2, "separation after sleep");
    auto* exit = received(listener, "OnCollisionExit");
    expect(exit && !exit->count && exit->contacts && exit->collider == b->collider && step() == 0,
           "single Exit with typed empty contacts and the other collider");
    root->transform()->set_position({0, 1, 0});
    expect(step() == 2 && received(listener, "OnCollisionEnter"), "re-entry");
    floor->transform()->set_position({0, -3, 0});
    expect(step() == 2 && received(listener, "OnCollisionExit"), "moving a static actor ends the contact");
    floor->transform()->set_position({});
    box->is_trigger = true;
    mark_dirty();
    expect(step() == 0, "trigger is never a solid collision");
    box->is_trigger = false;
    mark_dirty();
    expect(step() == 2 && received(listener, "OnCollisionEnter"), "restoring solid contact");
    rb->detect_collisions = false;
    expect(step() == 0, "detectCollisions silently drops contact");
    rb->detect_collisions = true;
    expect(step() == 2 && received(listener, "OnCollisionEnter"), "restored detection starts fresh");
    player::set_behaviour_enabled(box, false);
    sync_transforms();
    player::set_behaviour_enabled(box, true);
    on_enter = [&] { retire_object(box); sync_transforms(); };
    expect(step() == 1 && !resolve(65432), "callback removal suppresses the opposite side and retires the ID");
    on_enter = {};
    auto* replacement = add<BoxCollider>(child);
    expect(set_instance_id(replacement, 65432) && step() == 2 && received(listener, "OnCollisionEnter"),
           "new collider reusing an ID starts a new contact");
    auto* support = add<Rigidbody>(floor);
    support->dynamics.kinematic = true;
    expect(step() == 2 && received(listener, "OnCollisionEnter") &&
           received(listener, "OnCollisionEnter")->body == managed::wrapper_of(support),
           "kinematic body against dynamic, new body identity");
    support->dynamics.kinematic = false;
    support->dynamics.use_gravity = false;
    expect(step() == 2 && received(disabled, "OnCollisionStay"), "dynamic pair stays across mode change");
    player::set_behaviour_enabled(replacement, false);
    expect(step() == 0, "disable drops dynamic contact without Exit");
    player::set_behaviour_enabled(replacement, true);
    on_enter = [&] { settings().layers[31] &= ~1u; };
    expect(step() == 1 && step() == 0, "one-sided mask edit during dispatch suppresses later deliveries");
    on_enter = {};
    settings().layers[31] |= 1u;

    // Attaching a MonoBehaviour with OnCollision* must update contact notification on the next fixed step
    // without forcing a full structural collider walk on scene queries (Raycast / CharacterController.Move).
    auto* wall = player::create_game_object("Wall");
    wall->transform()->set_position({10, 0, 0});
    add<BoxCollider>(wall);
    auto* ball = player::create_game_object("Ball");
    ball->transform()->set_position({10, 1.0f, 0});
    add<BoxCollider>(ball);
    auto* ball_rb = add<Rigidbody>(ball);
    ball_rb->dynamics.use_gravity = false;
    sync_transforms();
    reset_sync_stats_for_test();
    auto* late_listener = listen(wall);
    expect(query_scene() != nullptr && sync_stats_for_test().full_syncs == 0,
           "attaching a collision listener does not trigger a full query sync");
    ball_rb->velocity.linear.y = -2;
    expect(step() >= 1 && received(late_listener, "OnCollisionEnter") != nullptr,
           "newly attached collision listener still receives OnCollisionEnter on fixed_update");
}

}  // namespace

int main() {
    install_methods();
    exercise();
    shutdown();
    return summary("physics3d_collisions");
}
