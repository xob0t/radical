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
#include "test_runner.h"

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
struct TriggerCall {
    MonoBehaviour* receiver;
    std::string message;
    Object* other;
};
std::vector<Call> calls;
std::vector<TriggerCall> trigger_calls;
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
        } else if (message.find("OnTrigger") == 0) {
            Object* other = args && args[0]
                                ? reinterpret_cast<Object*>(managed::cached_ptr(static_cast<Il2CppObject*>(args[0])))
                                : nullptr;
            trigger_calls.push_back({script, message, other});
        }
        return nullptr;
    };
}

size_t step() {
    calls.clear();
    trigger_calls.clear();
    fixed_update(0.02f);
    return calls.size();
}

bool received_trigger(MonoBehaviour* mb, const char* message, Object* expected_other = nullptr) {
    for (const auto& call : trigger_calls)
        if (call.receiver == mb && call.message == message &&
            (!expected_other || call.other == expected_other))
            return true;
    return false;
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

    // Physics.IgnoreCollision / GetIgnoreCollision (both direct Unity 2020 and _Injected Unity 6 icalls).
    auto ignore_direct = test_icall<void (*)(Il2CppObject*, Il2CppObject*, bool)>(
        "UnityEngine.Physics::IgnoreCollision(UnityEngine.Collider,UnityEngine.Collider,System.Boolean)");
    auto get_ignore_direct = test_icall<bool (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Physics::GetIgnoreCollision(UnityEngine.Collider,UnityEngine.Collider)");
    auto ignore_native = test_icall<void (*)(intptr_t, intptr_t, bool)>(
        "UnityEngine.Physics::IgnoreCollision_Injected(System.IntPtr,System.IntPtr,System.Boolean)");
    auto get_ignore_native = test_icall<bool (*)(intptr_t, intptr_t)>(
        "UnityEngine.Physics::GetIgnoreCollision_Injected(System.IntPtr,System.IntPtr)");
    if (!ignore_direct || !get_ignore_direct || !ignore_native || !get_ignore_native) return;

    auto* p1_go = player::create_game_object("Pellet1");
    p1_go->transform()->set_position({30, 0, 0});
    auto* p1_col = add<SphereCollider>(p1_go);
    auto* p1_rb = add<Rigidbody>(p1_go);
    p1_rb->dynamics.use_gravity = false;
    auto* p1_log = listen(p1_go);

    auto* p2_go = player::create_game_object("Pellet2");
    p2_go->transform()->set_position({30, 0, 0});
    auto* p2_col = add<SphereCollider>(p2_go);
    auto* p2_rb = add<Rigidbody>(p2_go);
    p2_rb->dynamics.use_gravity = false;

    // Null & self no-ops.
    ignore_direct(nullptr, managed::wrapper_of(p1_col), true);
    ignore_direct(managed::wrapper_of(p1_col), nullptr, true);
    ignore_direct(managed::wrapper_of(p1_col), managed::wrapper_of(p1_col), true);
    expect(!get_ignore_direct(nullptr, managed::wrapper_of(p1_col)) &&
           !get_ignore_direct(managed::wrapper_of(p1_col), managed::wrapper_of(p1_col)),
           "null and self IgnoreCollision are safe no-ops");

    // Symmetric ignore before first step keeps coincident dynamic spheres overlapped with zero events.
    ignore_direct(managed::wrapper_of(p1_col), managed::wrapper_of(p2_col), true);
    expect(get_ignore_direct(managed::wrapper_of(p1_col), managed::wrapper_of(p2_col)) &&
           get_ignore_native(intptr_t(p2_col), intptr_t(p1_col)),
           "IgnoreCollision is symmetric across direct and _Injected icalls");
    step();
    const bool ev1 = received(p1_log, "OnCollisionEnter") || received(p1_log, "OnCollisionStay");
    step();
    const bool ev2 = received(p1_log, "OnCollisionEnter") || received(p1_log, "OnCollisionStay");
    expect(!ev1 && !ev2, "ignored coincident spheres fire no collision events");
    expect_near(p1_go->transform()->position().x, 30.f, 0.001f, "ignored spheres do not separate");

    // Disable/re-enable preserves IgnoreCollision (matching Unity 2020 & Unity 6).
    player::set_behaviour_enabled(p2_col, false);
    expect(get_ignore_native(intptr_t(p1_col), intptr_t(p2_col)), "disable preserves ignore state");
    step();
    player::set_behaviour_enabled(p2_col, true);
    step();
    expect(get_ignore_native(intptr_t(p1_col), intptr_t(p2_col)) &&
               !received(p1_log, "OnCollisionEnter") && !received(p1_log, "OnCollisionStay"),
           "re-enable preserves ignore state and keeps spheres non-colliding");

    // Re-enabling collision mid-overlap fires OnCollisionEnter and separates the spheres.
    ignore_native(intptr_t(p1_col), intptr_t(p2_col), false);
    expect(!get_ignore_direct(managed::wrapper_of(p1_col), managed::wrapper_of(p2_col)), "ignore cleared");
    expect(step() >= 1 && received(p1_log, "OnCollisionEnter") != nullptr,
           "re-enabling collision mid-overlap fires OnCollisionEnter");

    // Mid-contact ignore on a sleeping dynamic body fires OnCollisionExit and wakes it to fall.
    auto* sleep_floor = player::create_game_object("SleepFloor");
    sleep_floor->transform()->set_position({50, 0, 0});
    auto* sf_col = add<BoxCollider>(sleep_floor);
    sf_col->size = {10, 1, 10};
    auto* sleep_box = player::create_game_object("SleepBox");
    sleep_box->transform()->set_position({50, 1, 0});
    auto* sb_col = add<BoxCollider>(sleep_box);
    auto* sb_rb = add<Rigidbody>(sleep_box);
    auto* sb_log = listen(sleep_box);
    for (int i = 0; i < 120; ++i) step();
    expect(sb_rb->sleeping && sleep_box->transform()->position().y > 0.9f, "box rests asleep on floor");
    ignore_native(intptr_t(sf_col), intptr_t(sb_col), true);
    expect(sb_rb->sleeping, "IgnoreCollision does not flip sleeping before next physics step");
    bool saw_exit = false;
    for (int i = 0; i < 20; ++i) {
        step();
        if (received(sb_log, "OnCollisionExit")) saw_exit = true;
    }
    expect(saw_exit && !sb_rb->sleeping && sleep_box->transform()->position().y < 0.5f,
           "IgnoreCollision on sleeping contact wakes body, fires OnCollisionExit, and lets it fall");

    // CharacterController vs static BoxCollider ignore.
    auto* cc_go = player::create_game_object("CC");
    cc_go->transform()->set_position({70, 0, 0});
    auto* cc = add<CharacterController>(cc_go);
    auto* cc_wall_go = player::create_game_object("CCWall");
    cc_wall_go->transform()->set_position({72, 0, 0});
    auto* cc_wall = add<BoxCollider>(cc_wall_go);
    cc_wall->size = {1, 4, 4};
    ignore_native(intptr_t(cc), intptr_t(cc_wall), true);
    expect(move(cc, {4, 0, 0}) == 0 && cc_go->transform()->position().x > 73.5f,
           "CharacterController passes through ignored BoxCollider");
    ignore_native(intptr_t(cc), intptr_t(cc_wall), false);
    expect((move(cc, {-4, 0, 0}) & ControllerMove::Sides) != 0 && cc_go->transform()->position().x > 72.5f,
           "CharacterController is blocked again after clearing IgnoreCollision");

    // Destroy/retire purges ignored pairs so pooled/destroyed colliders leave zero stale entries.
    const size_t before_retire = ignored_pair_count_for_test();
    expect(before_retire >= 1, "active ignored pair tracked before retire");
    retire_object(sb_col);
    expect(ignored_pair_count_for_test() == before_retire - 1 &&
           !get_ignore_native(intptr_t(sf_col), intptr_t(sb_col)),
           "retiring a collider purges its ignored pairs");

    // CharacterController ignores solid colliders on its own GameObject and descendants
    // (preventing self-ejection during PhysX overlap recovery), while preserving child trigger
    // detection, parent moving-platform collisions, and unrelated kinematic obstacles.
    {
        // 1. Scaled parent -> CharacterController (layer 16) -> child BoxCollider + kinematic Rigidbody (layer 17).
        auto* floor_go = player::create_game_object("HierFloor");
        floor_go->layer = 0;
        floor_go->transform()->set_position({120, -10.5f, 0});
        auto* floor_col = add<BoxCollider>(floor_go);
        floor_col->size = {40, 1, 40};

        auto* scale_root = player::create_game_object("HierScaleRoot");
        scale_root->transform()->set_position({120, 0, 0});
        scale_root->transform()->local_scale = {5, 5, 5};

        auto* walker_go = player::create_game_object("HierWalker");
        walker_go->layer = 16;
        walker_go->transform()->set_parent(scale_root->transform(), false);
        walker_go->transform()->set_local_position({0, 0, 0});
        auto* walker_cc = add<CharacterController>(walker_go);
        walker_cc->shape.center = {0, -0.4f, 0};
        walker_cc->shape.height = 1.6f;
        walker_cc->shape.radius = 0.2f;
        walker_cc->shape.skin_width = 0.1f;

        auto* child_go = player::create_game_object("HierChildInteractor");
        child_go->layer = 17;
        child_go->transform()->set_parent(walker_go->transform(), false);
        child_go->transform()->set_local_position({0, 0, 0});
        auto* child_box = add<BoxCollider>(child_go);
        child_box->size = {0.2f, 0.2f, 0.2f};
        child_box->is_trigger = false;
        auto* child_rb = add<Rigidbody>(child_go);
        child_rb->dynamics.kinematic = true;
        auto* child_log = listen(child_go);

        // Trigger ahead on layer 20 that collides with layer 17 (child) but not layer 16 (controller).
        auto* trig_go = player::create_game_object("HierTriggerAhead");
        trig_go->layer = 20;
        trig_go->transform()->set_position({123, 0, 0});
        auto* trig_box = add<BoxCollider>(trig_go);
        trig_box->size = {2, 6, 4};
        trig_box->is_trigger = true;
        settings().layers[20] &= ~(1u << 16);
        settings().layers[16] &= ~(1u << 20);
        settings().layers[20] |= (1u << 17);
        settings().layers[17] |= (1u << 20);
        settings().layers[16] |= (1u << 17);
        settings().layers[17] |= (1u << 16);

        // Walk forward 3.0 units in small steps: must NOT self-eject (X, Y, or Z) and must trigger child OnTriggerEnter.
        bool saw_child_trigger = false;
        for (int i = 0; i < 30; ++i) {
            const Vector3 before = walker_go->transform()->position();
            move(walker_cc, {0.1f, 0, 0});
            const Vector3 after = walker_go->transform()->position();
            expect_near(after.x - before.x, 0.1f, 0.02f, "child kinematic collider does not eject CharacterController");
            expect_near(after.y - before.y, 0.0f, 0.02f, "no vertical self-ejection");
            expect_near(after.z, 0.0f, 0.02f, "no lateral self-ejection");
            step();
            if (received_trigger(child_log, "OnTriggerEnter", trig_box)) saw_child_trigger = true;
        }
        expect(saw_child_trigger, "child kinematic collider still receives OnTriggerEnter with external trigger");

        // Drop onto static floor: grounds cleanly without self-ejection.
        int32_t drop_flags = 0;
        for (int i = 0; i < 30; ++i) drop_flags |= move(walker_cc, {0, -0.5f, 0});
        expect((drop_flags & ControllerMove::Below) != 0, "walker grounds cleanly on floor");

        // 1b. Child trigger BoxCollider + kinematic Rigidbody moving into an external solid static collider.
        auto* ct_root = player::create_game_object("ChildTrigRoot");
        ct_root->transform()->set_position({140, 2, 0});
        auto* ct_cc = add<CharacterController>(ct_root);
        auto* ct_child = player::create_game_object("ChildTrigSensor");
        ct_child->transform()->set_parent(ct_root->transform(), false);
        auto* ct_trig = add<BoxCollider>(ct_child);
        ct_trig->size = {1.2f, 1.2f, 1.2f};
        ct_trig->is_trigger = true;
        auto* ct_rb = add<Rigidbody>(ct_child);
        ct_rb->dynamics.kinematic = true;
        auto* ct_log = listen(ct_child);
        auto* ext_solid_go = player::create_game_object("ExtSolidBox");
        ext_solid_go->transform()->set_position({142.0f, 2, 0});
        auto* ext_solid = add<BoxCollider>(ext_solid_go);
        ext_solid->size = {1, 4, 4};
        bool saw_child_sensor_enter = false;
        for (int i = 0; i < 10; ++i) {
            move(ct_cc, {0.1f, 0, 0});
            step();
            if (received_trigger(ct_log, "OnTriggerEnter", ext_solid)) saw_child_sensor_enter = true;
        }
        expect(saw_child_sensor_enter, "child trigger collider fires OnTriggerEnter with external solid collider");

        // 2. Same-GameObject solid BoxCollider does not self-eject CharacterController.
        auto* same_go = player::create_game_object("SameGoCC");
        same_go->transform()->set_position({160, 2, 0});
        auto* same_cc = add<CharacterController>(same_go);
        auto* same_box = add<BoxCollider>(same_go);
        same_box->size = {1, 1, 1};
        const int32_t same_flags = move(same_cc, {0.5f, 0, 0});
        expect(same_flags == 0 && std::fabs(same_go->transform()->position().x - 160.5f) < 0.02f,
               "same-GameObject solid BoxCollider does not eject CharacterController");

        // 3. Parent moving platform (ancestor kinematic Rigidbody + BoxCollider) STILL supports controller.
        auto* plat_go = player::create_game_object("AncestorPlatform");
        plat_go->transform()->set_position({200, 0, 0});
        auto* plat_box = add<BoxCollider>(plat_go);
        plat_box->size = {10, 1, 10};
        auto* plat_rb = add<Rigidbody>(plat_go);
        plat_rb->dynamics.kinematic = true;
        auto* rider_go = player::create_game_object("PlatformRider");
        rider_go->transform()->set_parent(plat_go->transform(), false);
        rider_go->transform()->set_local_position({0, 2.0f, 0});
        auto* rider_cc = add<CharacterController>(rider_go);
        int32_t rider_flags = 0;
        for (int i = 0; i < 10; ++i) rider_flags |= move(rider_cc, {0, -0.5f, 0});
        expect((rider_flags & ControllerMove::Below) != 0 && rider_go->transform()->position().y > 1.0f,
               "ancestor kinematic platform still supports child CharacterController");

        // 4. Unrelated sibling kinematic Rigidbody + BoxCollider STILL blocks CharacterController.
        auto* sib_cc_go = player::create_game_object("SibCC");
        sib_cc_go->transform()->set_position({240, 2, 0});
        auto* sib_cc = add<CharacterController>(sib_cc_go);
        auto* sib_wall_go = player::create_game_object("SibKinWall");
        sib_wall_go->transform()->set_position({242, 2, 0});
        auto* sib_wall = add<BoxCollider>(sib_wall_go);
        sib_wall->size = {1, 4, 4};
        auto* sib_rb = add<Rigidbody>(sib_wall_go);
        sib_rb->dynamics.kinematic = true;
        const int32_t sib_flags = move(sib_cc, {4, 0, 0});
        expect((sib_flags & ControllerMove::Sides) != 0 && sib_cc_go->transform()->position().x < 241.5f,
               "unrelated kinematic BoxCollider still blocks CharacterController");

        // 5. Reparenting a static collider into and out of the SAME controller's subtree while preserving
        //    its world pose invalidates PhysX's static-geometry cache in both directions.
        auto* rep_cc_go = player::create_game_object("ReparentCC");
        rep_cc_go->transform()->set_position({280, 2, 0});
        auto* rep_cc = add<CharacterController>(rep_cc_go);
        auto* rep_wall_go = player::create_game_object("ReparentStaticWall");
        rep_wall_go->transform()->set_position({281.35f, 2, 0});
        auto* rep_wall = add<BoxCollider>(rep_wall_go);
        rep_wall->size = {1, 4, 4};
        const int32_t rep0 = move(rep_cc, {0.5f, 0, 0});
        expect((rep0 & ControllerMove::Sides) != 0 && rep_cc_go->transform()->position().x < 280.35f,
               "unparented static wall blocks CharacterController");
        rep_wall_go->transform()->set_parent(rep_cc_go->transform(), true);
        const int32_t rep1 = move(rep_cc, {0.5f, 0, 0});
        expect(rep1 == 0 && rep_cc_go->transform()->position().x > 280.7f,
               "static wall reparented under CharacterController is immediately ignored");
        rep_wall_go->transform()->set_parent(nullptr, true);
        move(rep_cc, {-0.2f, 0, 0});
        const int32_t rep2 = move(rep_cc, {0.5f, 0, 0});
        expect((rep2 & ControllerMove::Sides) != 0 && rep_cc_go->transform()->position().x < 280.85f,
               "detached static wall blocks CharacterController again immediately");

        // 6. Descendant CharacterController still blocks parent CharacterController (matching Unity).
        auto* pcc_go = player::create_game_object("ParentCC");
        pcc_go->transform()->set_position({320, 2, 0});
        auto* pcc = add<CharacterController>(pcc_go);
        auto* ccc_go = player::create_game_object("ChildCC");
        ccc_go->transform()->set_parent(pcc_go->transform(), false);
        ccc_go->transform()->set_local_position({1.5f, 0, 0});
        add<CharacterController>(ccc_go);
        const int32_t ccc_flags = move(pcc, {1.0f, 0, 0});
        expect((ccc_flags & ControllerMove::Sides) != 0 && pcc_go->transform()->position().x < 320.6f,
               "descendant CharacterController still blocks parent CharacterController");
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    install_methods();
    exercise();
    shutdown();
    return summary("physics3d_collisions");
}
