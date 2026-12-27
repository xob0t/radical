// Unit tests for Object registry exception safety and ObjectSnapshot thread/move invariants:
// - all_objects() and objects_of_class_raw() do not leak g_active_snapshots on bad_alloc;
// - Object::register_object() does not corrupt g_live_count or tables on bad_alloc;
// - ObjectSnapshot is non-movable;
// - two threads each holding an ObjectSnapshot and each destroying an Object do not AB-BA deadlock;
// - the graveyard lifetime model, SetParent's scale under rotation and AnimationCurve evaluation.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <thread>
#include <type_traits>

#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "animation/data.h"
#include "core/animation_curve.h"
#include "core/class_cache.h"
#include "core/native_handle_table.h"
#include "core/object.h"
#include "core/profile.h"
#include "core/property_name.h"
#include "core/profile.h"
#include "core/rect_offset.h"
#include "player/director.h"
#include "render/camera.h"

namespace {

std::atomic<int> g_fail_allocs{0};
std::atomic<bool> g_fail_thread_set{false};
std::thread::id g_fail_thread;
std::atomic<size_t> g_alloc_calls{0};
std::atomic<size_t> g_alloc_bytes{0};

void arm_alloc_failure(int count) {
    g_fail_thread = std::this_thread::get_id();
    g_fail_thread_set.store(true, std::memory_order_release);
    g_fail_allocs.store(count, std::memory_order_release);
}

void disarm_alloc_failure() {
    g_fail_allocs.store(0, std::memory_order_release);
    g_fail_thread_set.store(false, std::memory_order_release);
}

bool should_fail_alloc() {
    if (g_fail_allocs.load(std::memory_order_relaxed) <= 0) return false;
    if (!g_fail_thread_set.load(std::memory_order_acquire)) return false;
    if (std::this_thread::get_id() != g_fail_thread) return false;
    int prev = g_fail_allocs.load(std::memory_order_relaxed);
    while (prev > 0) {
        if (g_fail_allocs.compare_exchange_weak(prev, prev - 1, std::memory_order_acq_rel)) return true;
    }
    return false;
}

}  // namespace

__attribute__((noinline)) void* operator new(std::size_t n) {
    if (should_fail_alloc()) throw std::bad_alloc();
    g_alloc_calls.fetch_add(1, std::memory_order_relaxed);
    g_alloc_bytes.fetch_add(n, std::memory_order_relaxed);
    if (n == 0) n = 1;
    void* p = std::malloc(n);
    if (!p) throw std::bad_alloc();
    return p;
}

__attribute__((noinline)) void operator delete(void* p) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
        std::fflush(stdout);
    }
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

bool wait_until(std::function<bool()> pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        sleep_ms(1);
    }
    return true;
}

}  // namespace

int main() {
    using namespace radical;

    // 0. PropertyName ids: a player build serializes a PropertyName as its decimal id, which reads back as itself;
    //    a run-time name is hashed, never decoded.
    expect(serialized_property_name_id("-1188503878") == -1188503878, "PropertyName: a serialized negative decimal is its id");
    expect(serialized_property_name_id("756468500") == 756468500, "PropertyName: a serialized decimal is its id");
    expect(serialized_property_name_id("99999999999") == property_name_hash("99999999999"),
           "PropertyName: a serialized number past int32 is a name");
    expect(serialized_property_name_id("") == 0 && property_name_hash("") == 0, "PropertyName: the empty name is 0");
    expect(property_name_hash("1") != property_name_hash("01") && property_name_hash("1") != 1,
           "PropertyName: run-time names \"1\" and \"01\" are two names, neither decoded");
    expect(property_name_hash("MainCamera") == property_name_hash(std::string("Main") + "Camera") &&
               property_name_hash("MainCamera") != property_name_hash("MainCamera2") && property_name_hash("MainCamera") != 0,
           "PropertyName: names hash, stably and distinctly");

    // 1. ObjectSnapshot must be non-movable (C++17 guaranteed elision covers returns).
    expect(!std::is_move_constructible_v<ObjectSnapshot> && !std::is_move_assignable_v<ObjectSnapshot>,
           "ObjectSnapshot deletes move construction and move assignment");

    // 2. all_objects() bad_alloc must not leak g_active_snapshots and deadlock later destroy on another thread.
    {
        auto* a = new Placeholder();
        auto* b = new Placeholder();
        bool threw = false;
        arm_alloc_failure(1);
        try {
            const ObjectSnapshot snap = all_objects();
            (void)snap;
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        disarm_alloc_failure();
        expect(threw, "all_objects() threw simulated bad_alloc");

        std::atomic<bool> destroyed{false};
        std::thread destroyer([&] {
            delete a;
            destroyed.store(true, std::memory_order_release);
        });
        const bool ok = wait_until([&] { return destroyed.load(std::memory_order_acquire); }, 500);
        if (ok) {
            destroyer.join();
        } else {
            destroyer.detach();
        }
        expect(ok, "all_objects() bad_alloc does not leak snapshot count and deadlock destroy");
        if (ok) delete b;
    }

    // 3. objects_of_class_raw() bad_alloc must not leak g_active_snapshots and deadlock later destroy.
    {
        auto* a = new Placeholder();
        auto* b = new Placeholder();
        bool threw = false;
        arm_alloc_failure(1);
        try {
            const ObjectSnapshot snap = objects_of_class_raw(ClassID::Placeholder);
            (void)snap;
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        disarm_alloc_failure();
        expect(threw, "objects_of_class_raw() threw simulated bad_alloc");

        std::atomic<bool> destroyed{false};
        std::thread destroyer([&] {
            delete a;
            destroyed.store(true, std::memory_order_release);
        });
        const bool ok = wait_until([&] { return destroyed.load(std::memory_order_acquire); }, 500);
        if (ok) {
            destroyer.join();
        } else {
            destroyer.detach();
        }
        expect(ok, "objects_of_class_raw() bad_alloc does not leak snapshot count and deadlock destroy");
        if (ok) delete b;
    }

    // 4. register_object() bad_alloc must not underflow g_live_count or corrupt the registry.
    {
        const size_t before = live_object_count();
        bool threw = false;
        // First TextAsset ever created must allocate a new g_classes[TextAsset] entry (and vector buffer).
        arm_alloc_failure(1);
        try {
            TextAsset stack_ta;
            (void)stack_ta;
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        disarm_alloc_failure();
        const size_t after = live_object_count();
        expect(threw, "register_object() threw simulated bad_alloc");
        expect(after == before, "register_object() bad_alloc does not underflow or corrupt live_object_count");
    }

    // 5. AB-BA: two threads each holding an ObjectSnapshot and each destroying an Object must not deadlock.
    {
        set_allow_destroy_under_snapshot_for_test(true);
        auto* o1 = new Placeholder();
        auto* o2 = new Placeholder();
        std::atomic<int> holding{0};
        std::atomic<int> done{0};

        std::thread t1([&] {
            const ObjectSnapshot snap = all_objects();
            (void)snap;
            holding.fetch_add(1, std::memory_order_acq_rel);
            while (holding.load(std::memory_order_acquire) < 2) sleep_ms(1);
            delete o1;
            done.fetch_add(1, std::memory_order_acq_rel);
        });
        std::thread t2([&] {
            const ObjectSnapshot snap = all_objects();
            (void)snap;
            holding.fetch_add(1, std::memory_order_acq_rel);
            while (holding.load(std::memory_order_acquire) < 2) sleep_ms(1);
            delete o2;
            done.fetch_add(1, std::memory_order_acq_rel);
        });
        const bool ok = wait_until([&] { return done.load(std::memory_order_acquire) == 2; }, 1000);
        if (ok) {
            t1.join();
            t2.join();
        } else {
            t1.detach();
            t2.detach();
        }
        set_allow_destroy_under_snapshot_for_test(false);
        expect(ok, "two threads each holding an ObjectSnapshot and destroying an Object do not AB-BA deadlock");
    }

    // 6. Main-thread tracking (profile::set_main_thread / profile::on_main) works even without RADICAL_PROFILE=1.
    {
        profile::set_main_thread();
        const bool main_ok = profile::main_thread_set() && profile::on_main();
        std::atomic<bool> worker_on_main{true};
        std::thread worker([&] { worker_on_main.store(profile::on_main(), std::memory_order_release); });
        worker.join();
        expect(main_ok && !worker_on_main.load(std::memory_order_acquire),
               "profile::on_main() returns true on the main thread and false on worker threads");
    }

    // 7. Registering many objects of the same class must grow g_classes[id] geometrically, not O(N^2).
    // (cv.reserve(cv.size() + 1) in libstdc++ reallocates on every push_back, taking >4,000 allocs and >64 MiB here.)
    {
        const size_t n = 4096;
        const size_t calls_before = g_alloc_calls.load(std::memory_order_relaxed);
        const size_t bytes_before = g_alloc_bytes.load(std::memory_order_relaxed);
        {
            auto objs = std::make_unique<Placeholder[]>(n);
            const size_t calls = g_alloc_calls.load(std::memory_order_relaxed) - calls_before;
            const size_t bytes = g_alloc_bytes.load(std::memory_order_relaxed) - bytes_before;
            expect(calls < 200, "registering 4096 same-class Objects does O(log N) allocations, not O(N)");
            expect(bytes < 4 * 1024 * 1024, "registering 4096 same-class Objects allocates O(N) bytes, not O(N^2)");
            (void)objs;
        }
    }

    // 8. object_from_ptr() thread-local live cache invalidates on same-thread and cross-thread destroy.
    {
        auto* a = new Placeholder();
        auto* b = new Placeholder();
        const intptr_t pa = reinterpret_cast<intptr_t>(a);
        const intptr_t pb = reinterpret_cast<intptr_t>(b);
        expect(object_from_ptr(pa) == a && object_from_ptr(pb) == b, "object_from_ptr() finds live cached objects");
        delete a;
        expect(object_from_ptr(pa) == nullptr, "object_from_ptr() invalidates cache after same-thread destroy");
        expect(object_from_ptr(pb) == b, "object_from_ptr() still finds surviving object after another destroy");
        // Warm cache on this thread, then destroy b on another thread.
        std::thread killer([b] { delete b; });
        killer.join();
        expect(object_from_ptr(pb) == nullptr, "object_from_ptr() invalidates cache after cross-thread destroy");
    }

    // 9. RectTransform as GameObject's Transform and Transform::set_parent scene_handle propagation.
    {
        auto* parent_go = new GameObject();
        parent_go->scene_handle = -1;  // DontDestroyOnLoad
        auto* parent_rt = new RectTransform();
        parent_rt->size_delta = {200.0f, 100.0f};
        parent_rt->pivot = {0.5f, 0.5f};
        parent_go->add_component(parent_rt);

        auto* child_go = new GameObject();
        child_go->scene_handle = 1;
        auto* child_t = new Transform();
        child_go->add_component(child_t);

        auto* grand_go = new GameObject();
        grand_go->scene_handle = 1;
        auto* grand_t = new Transform();
        grand_go->add_component(grand_t);
        grand_t->set_parent(child_t, false);

        expect(parent_go->transform() == parent_rt && parent_rt->is_component(),
               "RectTransform serves as GameObject::transform() and is a Component");
        const Rect r = parent_rt->rect();
        expect(r.x == -100.0f && r.y == -50.0f && r.width == 200.0f && r.height == 100.0f,
               "RectTransform::rect() computes bounds from size_delta and pivot");

        child_t->set_parent(parent_rt, false);
        expect(child_t->is_child_of(parent_rt) && grand_t->is_child_of(parent_rt),
               "Transform::set_parent links hierarchy and is_child_of");
        expect(child_go->scene_handle == -1 && grand_go->scene_handle == -1,
               "Transform::set_parent propagates parent's scene_handle to the moved subtree");

        delete grand_go;
        delete child_go;
        delete parent_go;
    }

    // 10. AnimatorOverrideController clip resolution (the state machines are tests/animation/animator_test.cpp's).
    {
        auto* clip_orig = new AnimationClip();
        auto* clip_over = new AnimationClip();
        auto* base_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        base_ctrl->data = std::make_shared<anim::ControllerData>();
        base_ctrl->clips.push_back(clip_orig);
        auto* over_ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        over_ctrl->base_controller = base_ctrl;
        over_ctrl->overrides.push_back({clip_orig, clip_over});
        expect(over_ctrl->effective_data() == base_ctrl->data.get() && base_ctrl->resolve_clip(0) == clip_orig &&
                   over_ctrl->resolve_clip(0) == clip_over && over_ctrl->resolve_clip(1) == nullptr,
               "AnimatorOverrideController plays its base's state machines with its clips");
        delete clip_over;
        expect(over_ctrl->overrides.empty() && over_ctrl->resolve_clip(0) == clip_orig,
               "a destroyed override clip leaves the original");
        delete base_ctrl;
        expect(over_ctrl->base_controller == nullptr && over_ctrl->effective_data() == nullptr,
               "a destroyed base controller leaves the override controller empty");
        delete over_ctrl;
        delete clip_orig;
    }

    // 11. Transform::set_parent(..., world_position_stays=true) preserves position, rotation, and lossy scale.
    {
        auto approx = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        auto* p = new Transform();
        p->local_position = {10.0f, -5.0f, 2.0f};
        p->local_scale = {2.0f, 4.0f, 0.5f};

        auto* c = new Transform();
        c->local_position = {14.0f, 3.0f, 5.0f};
        c->local_scale = {3.0f, 6.0f, 1.5f};

        c->set_parent(p, true);
        Vector3 wp = c->position();
        Vector3 ws = c->lossy_scale();
        expect(approx(wp.x, 14.0f) && approx(wp.y, 3.0f) && approx(wp.z, 5.0f),
               "Transform::set_parent(parent, true) preserves world position");
        expect(approx(ws.x, 3.0f) && approx(ws.y, 6.0f) && approx(ws.z, 1.5f),
               "Transform::set_parent(parent, true) preserves lossy scale");
        expect(approx(c->local_scale.x, 1.5f) && approx(c->local_scale.y, 1.5f) && approx(c->local_scale.z, 3.0f),
               "Transform::set_parent(parent, true) computes local_scale relative to parent");

        c->set_parent(nullptr, true);
        wp = c->position();
        ws = c->lossy_scale();
        expect(approx(wp.x, 14.0f) && approx(wp.y, 3.0f) && approx(wp.z, 5.0f) &&
                   approx(ws.x, 3.0f) && approx(ws.y, 6.0f) && approx(ws.z, 1.5f),
               "Transform::set_parent(nullptr, true) preserves world position and lossy scale");

        delete c;
        delete p;
    }

    // 13. NativeRectOffset and NativeAnimationCurve storage, evaluation, and lifetime safety.
    {
        auto approx = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        intptr_t ro_ptr = create_rect_offset(30, 10, 5, 15);
        NativeRectOffset* found_ro = rect_offset_from_ptr(ro_ptr);
        expect(found_ro != nullptr && found_ro->left == 30 && found_ro->right == 10 && found_ro->top == 5 &&
                   found_ro->bottom == 15,
               "NativeRectOffset stores padding values and resolves by handle");
        destroy_rect_offset(ro_ptr);
        expect(rect_offset_from_ptr(ro_ptr) == nullptr, "NativeRectOffset invalidates after destroy");

        NativeKeyframe ks[2] = {};
        ks[0].time = 0.0f;
        ks[0].value = 0.0f;
        ks[0].out_tangent = 2.0f;
        ks[1].time = 1.0f;
        ks[1].value = 2.0f;
        ks[1].in_tangent = 2.0f;
        intptr_t c_ptr = create_animation_curve(ks, 2, 8, 2);
        NativeAnimationCurve* curve = animation_curve_from_ptr(c_ptr);
        expect(curve != nullptr && approx(curve->evaluate(0.5f), 1.0f) && approx(curve->evaluate(-1.0f), 0.0f) &&
                   approx(curve->evaluate(1.25f), 0.5f),
               "NativeAnimationCurve evaluates linear/Hermite segments and wrap modes");
        destroy_animation_curve(c_ptr);
        expect(animation_curve_from_ptr(c_ptr) == nullptr, "NativeAnimationCurve invalidates after destroy");
    }

    // 14. Destroyed instance_id is never resolved after slot reuse.
    {
        auto* first = new Placeholder();
        const int32_t first_id = first->instance_id;
        delete first;
        auto* second = new Placeholder();
        expect(find_object(first_id) == nullptr && find_object(second->instance_id) == second &&
                   second->instance_id < first_id,
               "find_object() rejects destroyed instance_id and runtime ids stay strictly decreasing on slot reuse");
        // Creating another object once the free list empties again must STILL stay strictly decreasing
        // (never jumping back to a higher -(slot+1) id).
        auto* third = new GameObject();
        expect(third->instance_id < second->instance_id && find_object(third->instance_id) == third,
               "runtime instance_ids remain strictly decreasing after free slots empty");
        retire_object(third);
        delete second;
    }

    // 15. Graveyard lifetime: a retired object is logically gone at once (lookups fail, lists drop it,
    //     holders keyed by id see nothing) but its memory stays readable until flush_graveyard().
    {
        flush_graveyard();
        auto* go = new GameObject();
        auto* t = new Transform();
        go->add_component(t);
        auto* child_go = new GameObject();
        auto* child_t = new Transform();
        child_go->add_component(child_t);
        child_t->set_parent(t, false);
        auto* pd = new PlayableDirector();
        go->add_component(pd);
        auto* asset = new Placeholder();
        pd->set_playable_asset(asset);
        expect(pd->playable_asset() == asset, "PlayableDirector resolves a live playable asset by id");

        const int32_t child_id = child_go->instance_id;
        const intptr_t child_ptr = reinterpret_cast<intptr_t>(child_go);
        retire_object(child_t);
        retire_object(child_go);
        retire_object(asset);
        expect(child_go->is_destroyed() && child_t->is_destroyed() && asset->is_destroyed(),
               "retire_object() marks objects destroyed");
        expect(find_object(child_id) == nullptr && object_from_ptr(child_ptr) == nullptr,
               "a retired object no longer resolves by instance id or pointer");
        expect(t->children.empty() && child_t->parent == nullptr && child_go->components.empty(),
               "a retired Transform leaves its parent's children and its GameObject's components");
        expect(pd->playable_asset() == nullptr, "a director's retired playable asset reads as absent");
        expect(graveyard_size() == 3, "retired objects wait in the graveyard");
        // Memory still valid: reading fields of the retired objects is defined until the flush.
        expect(child_go->name.empty() && child_t->local_scale.x == 1.0f,
               "retired objects stay readable before the flush");
        retire_object(child_go);
        expect(graveyard_size() == 3, "retiring an object twice is a no-op");
        flush_graveyard();
        expect(graveyard_size() == 0, "flush_graveyard() frees every retired object");

        retire_object(pd);
        expect(go->components.size() == 1 && go->components[0] == t, "a retired component leaves its GameObject");
        flush_graveyard();
        delete t;
        delete go;
    }

    // 16. SetParent(parent, true) with rotation under a non-uniform parent: the new local scale is
    //     measured along the new local axes of parent^-1 * childWorld, as Unity does.
    {
        auto approx = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        auto len = [](const Vector3& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); };
        auto* p = new Transform();
        p->local_scale = {2.0f, 1.0f, 1.0f};
        auto* c = new Transform();
        const float h = std::sqrt(0.5f);
        c->local_rotation = {0.0f, 0.0f, h, h};  // 90 degrees around Z
        c->local_position = {1.0f, 2.0f, 3.0f};
        c->set_parent(p, true);
        const Vector3 bx = c->transform_vector({1.0f, 0.0f, 0.0f});
        const Vector3 by = c->transform_vector({0.0f, 1.0f, 0.0f});
        const Vector3 bz = c->transform_vector({0.0f, 0.0f, 1.0f});
        expect(approx(len(bx), 1.0f) && approx(len(by), 1.0f) && approx(len(bz), 1.0f),
               "SetParent(true): a 90-degree Z child under a (2,1,1) parent keeps world basis lengths (1,1,1)");
        expect(approx(c->local_scale.x, 1.0f) && approx(c->local_scale.y, 0.5f) && approx(c->local_scale.z, 1.0f),
               "SetParent(true): local scale (1,0.5,1) along the rotated local axes");
        const Vector3 wp = c->position();
        expect(approx(wp.x, 1.0f) && approx(wp.y, 2.0f) && approx(wp.z, 3.0f), "SetParent(true): world position kept");
        const Quaternion wr = c->rotation();
        expect(approx(std::fabs(wr.z), h) && approx(std::fabs(wr.w), h), "SetParent(true): world rotation kept");
        delete c;
        delete p;
    }

    // 17. AnimationCurve: stepped boundaries and weighted (Bezier) tangents, against hand-computed values.
    {
        auto approx = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        const float inf = INFINITY;
        // Stepped: 0 on [0,1), 5 on [1,2), 10 at 2 (the next key's value at exactly its time).
        NativeKeyframe st[3] = {};
        st[0].time = 0.0f, st[0].value = 0.0f, st[0].out_tangent = inf;
        st[1].time = 1.0f, st[1].value = 5.0f, st[1].in_tangent = inf, st[1].out_tangent = inf;
        st[2].time = 2.0f, st[2].value = 10.0f, st[2].in_tangent = inf;
        intptr_t stepped = create_animation_curve(st, 3);
        expect(approx(evaluate_animation_curve(stepped, 0.5f), 0.0f) &&
                   approx(evaluate_animation_curve(stepped, 0.999f), 0.0f),
               "stepped curve holds the previous key's value inside a segment");
        expect(approx(evaluate_animation_curve(stepped, 1.0f), 5.0f),
               "stepped curve takes the next key's value at its exact time");
        expect(approx(evaluate_animation_curve(stepped, 1.5f), 5.0f) &&
                   approx(evaluate_animation_curve(stepped, 2.0f), 10.0f),
               "stepped curve takes the final key's value at its exact time");
        destroy_animation_curve(stepped);

        // Weights 1/3 on both sides are Unity's unweighted Hermite: smoothstep for flat tangents.
        NativeKeyframe wk[2] = {};
        wk[0].time = 0.0f, wk[0].value = 0.0f, wk[0].weighted_mode = 2, wk[0].out_weight = 1.0f / 3.0f;
        wk[1].time = 1.0f, wk[1].value = 1.0f, wk[1].weighted_mode = 1, wk[1].in_weight = 1.0f / 3.0f;
        intptr_t third = create_animation_curve(wk, 2);
        expect(approx(evaluate_animation_curve(third, 0.25f), 0.15625f) &&
                   approx(evaluate_animation_curve(third, 0.5f), 0.5f),
               "weights of 1/3 evaluate as the unweighted Hermite segment");
        destroy_animation_curve(third);

        // outWeight 1, inWeight 0, flat tangents: x(s) = 1 - (1-s)^3, y(s) = 3s^2 - 2s^3.
        //   s = 0.5 -> (0.875, 0.5); s = 0.2 -> (0.488, 0.104).
        wk[0].out_weight = 1.0f;
        wk[1].in_weight = 0.0f;
        intptr_t skew = create_animation_curve(wk, 2);
        expect(approx(evaluate_animation_curve(skew, 0.875f), 0.5f) &&
                   approx(evaluate_animation_curve(skew, 0.488f), 0.104f),
               "weighted tangents evaluate as a cubic Bezier in time and value");
        destroy_animation_curve(skew);

        // Same weights, outTangent 2: P1.y = 0 + 1*1*2 = 2, so at s = 0.5:
        //   y = 3(0.25)(0.5)(2) + 3(0.5)(0.25)(1) + 0.125 = 0.75 + 0.375 + 0.125 = 1.25 at x = 0.875.
        wk[0].out_tangent = 2.0f;
        intptr_t sloped_ptr = create_animation_curve(wk, 2);
        expect(approx(evaluate_animation_curve(sloped_ptr, 0.875f), 1.25f),
               "weighted tangent slope scales the Bezier control point");
        // A held curve outlives Internal_Destroy until its holder lets go.
        std::shared_ptr<NativeAnimationCurve> held = acquire_animation_curve(sloped_ptr);
        destroy_animation_curve(sloped_ptr);
        expect(held && acquire_animation_curve(sloped_ptr) == nullptr && approx(held->evaluate(0.875f), 1.25f),
               "acquire_animation_curve() keeps a destroyed curve alive for its holder");
    }

    // 11. Paged persistent & recycled instance ID tables: O(1) lookup, empty page reclamation, sparse fallback.
    {
        const ObjectTableMemory before = object_table_memory();
        const int kCount = 2048;
        std::vector<std::unique_ptr<Placeholder>> objs;
        objs.reserve(kCount);
        bool all_ok = true;
        for (int i = 0; i < kCount; i++) {
            auto p = std::make_unique<Placeholder>();
            const int32_t pid = (i + 1) * 2;
            if (!set_instance_id(p.get(), pid) || find_object(pid) != p.get()) all_ok = false;
            objs.push_back(std::move(p));
        }
        expect(all_ok, "paged persistent IDs set and resolve for 2048 objects");
        // Sparse ID far beyond active pages falls back to g_moved cleanly without giant allocations.
        auto sparse = std::make_unique<Placeholder>();
        const int32_t sparse_id = 200000000;
        expect(set_instance_id(sparse.get(), sparse_id) && find_object(sparse_id) == sparse.get(),
               "sparse positive even ID falls back to overflow map");
        const ObjectTableMemory mid = object_table_memory();
        expect(mid.moved.requested < 64 * 1024, "2048 paged persistent IDs + 1 sparse ID stay under 64 KiB");
        sparse.reset();
        objs.clear();
        const ObjectTableMemory after = object_table_memory();
        expect(find_object(2) == nullptr && find_object(sparse_id) == nullptr,
               "destroyed persistent and sparse objects no longer resolve");
        expect(after.moved_count == before.moved_count && after.moved.requested <= before.moved.requested + 256,
               "empty persistent ID pages are reclaimed when their objects are destroyed");

        // Regression: after unloading a large (>65k) scene while a low anchor stays live, subsequent
        // monotonically growing persistent IDs must still land in paged storage rather than g_moved.
        auto anchor = std::make_unique<Placeholder>();
        expect(set_instance_id(anchor.get(), 2), "anchor object gets persistent id 2");
        {
            const int kSceneCount = 70000;
            std::vector<std::unique_ptr<Placeholder>> scene;
            scene.reserve(kSceneCount);
            for (int i = 0; i < kSceneCount; i++) {
                auto p = std::make_unique<Placeholder>();
                set_instance_id(p.get(), (i + 2) * 2);
                scene.push_back(std::move(p));
            }
        }
        const ObjectTableMemory after_unload = object_table_memory();
        const int kNextCount = 2000;
        std::vector<std::unique_ptr<Placeholder>> next_scene;
        next_scene.reserve(kNextCount);
        bool next_ok = true;
        for (int i = 0; i < kNextCount; i++) {
            auto p = std::make_unique<Placeholder>();
            const int32_t pid = (70002 + i) * 2;
            if (!set_instance_id(p.get(), pid) || find_object(pid) != p.get()) next_ok = false;
            next_scene.push_back(std::move(p));
        }
        const ObjectTableMemory after_next = object_table_memory();
        expect(next_ok, "2000 post-unload persistent IDs set and resolve");
        expect(after_next.moved.blocks <= after_unload.moved.blocks + 16,
               "post-unload persistent IDs stay in paged tables instead of spilling 2000 entries into g_moved");
        next_scene.clear();
        anchor.reset();
    }

    // 12. Compact Object layout, Component::effective_name() delegation, and GameObject tag interning.
    {
        expect(sizeof(Object) <= 88, "Object stays compact (<= 88 bytes)");
        auto go = std::make_unique<GameObject>();
        go->name = "Hero";
        auto tr = std::make_unique<Transform>();
        go->add_component(tr.get());
        expect(tr->name.empty() && tr->effective_name() == "Hero",
               "Component::effective_name() delegates to GameObject::name without copying");
        tr->set_effective_name("HeroRenamed");
        expect(go->name == "HeroRenamed" && tr->effective_name() == "HeroRenamed" && tr->name.empty(),
               "Component::set_effective_name() updates GameObject::name");
        expect(go->tag_id() == 0 && go->tag() == "Untagged", "default GameObject tag is interned Untagged (id 0)");
        go->set_tag("Player");
        const uint16_t player_id = go->tag_id();
        auto go2 = std::make_unique<GameObject>();
        go2->name = "Hero2";
        go2->set_tag("Player");
        expect(player_id != 0 && go2->tag_id() == player_id && go->tag() == "Player",
               "identical GameObject tags share a single interned tag_id");
        // Tag reference stability across growth (deque storage) and non-inserting lookup semantics.
        const std::string& stable_ref = go->tag();
        const std::string* stable_ptr = &stable_ref;
        expect(find_tag_id("") == -1 && find_tag_id("UndefinedTagNeverSet") == -1 && find_tag_id("Untagged") == 0,
               "find_tag_id() returns -1 for empty/unknown tags and 0 for Untagged without inserting");
        expect(find_tag_id("UndefinedTagNeverSet") == -1,
               "repeated find_tag_id() on unknown tag still returns -1 (not inserted)");
        expect(find_tag_id("Player") == int32_t(player_id), "find_tag_id() finds an interned tag");
        expect(tag_matches(player_id, "Player") && !tag_matches(player_id, "player") &&
                   tag_matches(0, "Untagged") && !tag_matches(0, "") && !tag_matches(65535, "Untagged"),
               "tag comparison is exact and unknown ids never alias Untagged");
        const auto next = uint16_t(intern_tag("BeforeGrowth") + 1);
        expect(!tag_matches(next, "AfterGrowth"), "missing tag id has no match");
        expect(intern_tag("AfterGrowth") == next && tag_matches(next, "AfterGrowth"),
               "a later intern becomes visible after an unsuccessful comparison");
        for (int i = 0; i < 200; i++) intern_tag("DynamicTag_" + std::to_string(i));
        expect(tag_matches(player_id, "Player") && tag_matches(find_tag_id("DynamicTag_199"), "DynamicTag_199"),
               "cached and high tag ids still match after table growth");
        expect(&go->tag() == stable_ptr && stable_ref == "Player",
               "GameObject::tag() reference stays valid after interning 200+ additional tags");
    }

    // 13. ClassCache<T>: generation-keyed immutable shared_ptr snapshots and comparator sorting.
    {
        ClassCache<Transform> cache(ClassID::Transform);
        auto t1 = std::make_unique<Transform>();
        auto t2 = std::make_unique<Transform>();
        bool rebuilt = false;
        auto snap1 = cache.get([](const Transform* a, const Transform* b) { return a->creation > b->creation; }, &rebuilt);
        expect(rebuilt && snap1->size() >= 2, "ClassCache builds sorted snapshot on first call");
        expect((*snap1)[0]->creation > (*snap1)[1]->creation, "ClassCache honors comparator order");

        auto snap2 = cache.get([](const Transform* a, const Transform* b) { return a->creation > b->creation; }, &rebuilt);
        expect(!rebuilt && snap2.get() == snap1.get(), "ClassCache reuses snapshot when generation is unchanged");

        auto t3 = std::make_unique<Transform>();
        auto snap3 = cache.get(&rebuilt);
        expect(rebuilt && snap3.get() != snap1.get() && snap3->size() == snap1->size() + 1,
               "ClassCache rebuilds on new object while keeping prior snapshot intact");
        expect(snap1->size() + 1 == snap3->size(), "prior shared_ptr snapshot stays immutable across rebuild");
    }

    // 18. object_cast<T> / fast_object_cast<T> match RTTI across leaf and base classes.
    {
        auto* go = new GameObject();
        auto* tr = new Transform();
        auto* rt = new RectTransform();
        auto* cam = new Camera();
        auto* mb = new MonoBehaviour();
        auto* anim = new Animator();
        auto* ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        auto* aoc = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        auto* al = new Behaviour(ClassID::AudioListener);
        auto* ph = new Placeholder();

        auto p = [](Object* o) { return reinterpret_cast<intptr_t>(o); };
        expect(object_cast<Object>(p(go)) == go && object_cast<GameObject>(p(go)) == go &&
                   object_cast<Component>(p(go)) == nullptr,
               "object_cast distinguishes GameObject from Component");
        expect(object_cast<Transform>(p(tr)) == tr && object_cast<RectTransform>(p(tr)) == nullptr &&
                   object_cast<Component>(p(tr)) == tr && object_cast<Behaviour>(p(tr)) == nullptr,
               "object_cast handles Transform without matching RectTransform or Behaviour");
        expect(object_cast<Transform>(p(rt)) == rt && object_cast<RectTransform>(p(rt)) == rt &&
                   object_cast<Component>(p(rt)) == rt,
               "object_cast matches RectTransform to both RectTransform and Transform");
        expect(object_cast<Camera>(p(cam)) == cam && object_cast<Behaviour>(p(cam)) == cam &&
                   object_cast<MonoBehaviour>(p(cam)) == nullptr,
               "object_cast handles Behaviour subclasses");
        expect(object_cast<MonoBehaviour>(p(mb)) == mb && object_cast<Animator>(p(anim)) == anim &&
                   object_cast<Animator>(p(mb)) == nullptr,
               "object_cast distinguishes MonoBehaviour and Animator");
        expect(object_cast<RuntimeAnimatorController>(p(ctrl)) == ctrl &&
                   object_cast<RuntimeAnimatorController>(p(aoc)) == aoc &&
                   object_cast<RuntimeAnimatorController>(p(go)) == nullptr,
               "object_cast matches both AnimatorController and AnimatorOverrideController");
        expect(object_cast<Behaviour>(p(al)) == al && object_cast<Component>(p(al)) == al &&
                   object_cast<Camera>(p(al)) == nullptr,
               "object_cast handles direct Behaviour(AudioListener)");
        expect(object_cast<Component>(p(ph)) == ph && object_cast<Placeholder>(p(ph)) == ph &&
                   object_cast<Behaviour>(p(ph)) == nullptr,
               "object_cast handles Placeholder via Component predicate and RTTI fallback");

        delete ph;
        delete al;
        delete aoc;
        delete ctrl;
        delete anim;
        delete mb;
        delete cam;
        delete rt;
        delete tr;
        delete go;
    }

    // 19. object_from_ptr and find_object caches stay coherent across >512 objects, destroys, and set_instance_id.
    {
        std::vector<GameObject*> objs;
        objs.reserve(600);
        for (int i = 0; i < 600; i++) objs.push_back(new GameObject());
        bool all_ok = true;
        for (GameObject* o : objs) {
            if (object_from_ptr(reinterpret_cast<intptr_t>(o)) != o || find_object(o->instance_id) != o) {
                all_ok = false;
                break;
            }
        }
        expect(all_ok, "object_from_ptr and find_object resolve all 600 cached objects");

        GameObject* victim = objs[123];
        const int32_t old_id = victim->instance_id;
        const int32_t moved_id = 918273;
        expect(set_instance_id(victim, moved_id), "set_instance_id moves a cached object");
        expect(find_object(old_id) == nullptr && find_object(moved_id) == victim,
               "find_object cache invalidates the old id after set_instance_id");

        const intptr_t victim_ptr = reinterpret_cast<intptr_t>(victim);
        delete victim;
        objs[123] = nullptr;
        expect(object_from_ptr(victim_ptr) == nullptr && find_object(moved_id) == nullptr,
               "object_from_ptr and find_object caches invalidate immediately on destroy");

        for (GameObject* o : objs) delete o;
    }

    // 20. Main-thread object cache: targeted O(1) eviction on main-thread destroy/re-id and atomic invalidation
    //     when a worker thread destroys an object.
    {
        profile::set_main_thread();
        auto* a = new GameObject();
        auto* b = new GameObject();
        auto* c = new GameObject();
        const int32_t a_id = a->instance_id;
        const int32_t b_id = b->instance_id;
        const intptr_t a_ptr = reinterpret_cast<intptr_t>(a);
        const intptr_t b_ptr = reinterpret_cast<intptr_t>(b);
        const intptr_t c_ptr = reinterpret_cast<intptr_t>(c);
        expect(object_from_ptr(a_ptr) == a && object_from_ptr(b_ptr) == b && object_from_ptr(c_ptr) == c &&
                   find_object(a_id) == a && find_object(b_id) == b && find_object(c->instance_id) == c,
               "main cache: populates live and id entries");

        expect(set_instance_id(a, 918274), "main cache: set_instance_id succeeds");
        expect(find_object(a_id) == nullptr && find_object(918274) == a && find_object(b_id) == b,
               "main cache: targeted eviction clears old id without disturbing other entries");

        delete a;
        expect(object_from_ptr(a_ptr) == nullptr && find_object(918274) == nullptr &&
                   object_from_ptr(b_ptr) == b && find_object(b_id) == b,
               "main cache: main-thread destroy evicts destroyed object while keeping live siblings valid");

        // Worker-thread destroy invalidates the main-thread cache atomically via g_main_*_epoch.
        const int32_t c_id = c->instance_id;
        std::thread worker([c]() { delete c; });
        worker.join();
        expect(object_from_ptr(c_ptr) == nullptr && find_object(c_id) == nullptr &&
                   object_from_ptr(b_ptr) == b && find_object(b_id) == b,
               "main cache: off-main destroy invalidates stale entry cleanly");
        delete b;
    }

    // 21. CompactName semantics and PointerSet 1.5x growth + backward-shift deletion.
    {
        CompactName empty_n;
        expect(empty_n.empty() && empty_n.size() == 0 && empty_n.heap_bytes() == 0 && std::strcmp(empty_n.c_str(), "") == 0,
               "default CompactName is empty with zero heap allocation");
        CompactName a("Alpha");
        CompactName b = a;
        CompactName c = std::move(b);
        CompactName d("Alpha");
        expect(a == "Alpha" && c == "Alpha" && d == a && b.empty() && a.c_str() == c.c_str() &&
                   a.c_str() == d.c_str() && a.heap_bytes() == offsetof(CompactName::Entry, data) + 6,
               "CompactName copy/move/interning shares one allocation across equal names");
        a = "Beta1";  // reassign detaches from interned "Alpha" without affecting c/d
        expect(a == "Beta1" && c == "Alpha" && a.c_str() != c.c_str(),
               "CompactName overwrite keeps other references independent");
        a = a.view();  // self-assign from own view stays valid
        expect(a == "Beta1", "CompactName self-assignment from own view stays valid");
        a = "";
        expect(a.empty() && a.heap_bytes() == 0, "CompactName empty assignment releases storage");

        // Churn 2500 objects across multiple 1.5x PointerSet growth steps and erase half to stress backward-shift.
        std::vector<Placeholder*> pool;
        pool.reserve(2500);
        for (int i = 0; i < 2500; i++) pool.push_back(new Placeholder());
        bool all_live = true;
        for (Placeholder* p : pool)
            if (object_from_ptr(reinterpret_cast<intptr_t>(p)) != p) all_live = false;
        expect(all_live, "PointerSet finds all 2500 objects across 1.5x growth steps");
        for (size_t i = 0; i < pool.size(); i += 2) {
            delete pool[i];
            pool[i] = nullptr;
        }
        bool halves_ok = true;
        for (size_t i = 0; i < pool.size(); i++) {
            if (pool[i] && object_from_ptr(reinterpret_cast<intptr_t>(pool[i])) != pool[i]) halves_ok = false;
        }
        expect(halves_ok, "PointerSet backward-shift deletion preserves all remaining lookups");
        for (Placeholder* p : pool) delete p;
    }

    // 22. Concurrent CompactName intern_acquire / intern_release stress test: 3 threads hammering the same
    // hot keys so 1->0 releases continuously race with intern_acquire (must never revive a 0-ref entry or
    // use/double-free it).
    {
        constexpr int kThreads = 3;
        constexpr int kIters = 100000;
        static const char* const kKeys[2] = {"hot_intern_key_alpha", "hot_intern_key_beta"};
        std::atomic<bool> start{false};
        std::atomic<bool> ok{true};
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int t = 0; t < kThreads; t++) {
            workers.emplace_back([t, &start, &ok] {
                while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
                for (int i = 0; i < kIters; i++) {
                    const char* k = kKeys[(i + t) & 1];
                    CompactName n(k);
                    if (n.view() != k) {
                        ok.store(false, std::memory_order_relaxed);
                        break;
                    }
                    CompactName copy = n;
                    if (copy != n || copy.view() != k) {
                        ok.store(false, std::memory_order_relaxed);
                        break;
                    }
                }
            });
        }
        start.store(true, std::memory_order_release);
        for (std::thread& th : workers) th.join();
        CompactName check_a(kKeys[0]), check_b(kKeys[1]);
        expect(ok.load() && check_a == kKeys[0] && check_b == kKeys[1],
               "3-thread CompactName intern_acquire/intern_release stress keeps entries valid without double-free");
    }

    // 23. Fast evaluate_animation_curve (main-thread cache, off-main destroy deferral, concurrent rw),
    // SpinRwMutex bounded-spin + blocking contention, drain_class_delta add/remove/re-add/overflow,
    // ClassCache::view(), and Transform::position() unrotated fast path.
    {
        auto approx = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        profile::set_main_thread();
        NativeKeyframe ks[2];
        ks[0].time = 0.0f;
        ks[0].value = 1.0f;
        ks[0].out_tangent = 2.0f;
        ks[1].time = 1.0f;
        ks[1].value = 3.0f;
        ks[1].in_tangent = 2.0f;
        const intptr_t p1 = create_animation_curve(ks, 2);
        // Prime cache and verify repeated main-thread cache hits.
        expect(approx(evaluate_animation_curve(p1, 0.5f), 2.0f) && approx(evaluate_animation_curve(p1, 0.25f), 1.5f),
               "evaluate_animation_curve() evaluates via main-thread cache");
        // Concurrent readers + off-main destroy.
        std::atomic<bool> stop{false};
        std::atomic<bool> bad{false};
        std::thread reader([&]() {
            while (!stop.load(std::memory_order_acquire)) {
                float v = evaluate_animation_curve(p1, 0.5f);
                if (v < 0.0f || v > 10.0f) bad.store(true, std::memory_order_relaxed);
            }
        });
        for (int i = 0; i < 200; i++) {
            float v = evaluate_animation_curve(p1, 0.5f);
            if (!approx(v, 2.0f)) bad.store(true, std::memory_order_relaxed);
        }
        stop.store(true, std::memory_order_release);
        reader.join();
        expect(!bad.load(), "evaluate_animation_curve() is thread-safe under concurrent readers");
        // Off-main destroy must invalidate immediately and defer freeing to flush_graveyard().
        std::thread destroyer([p1]() { destroy_animation_curve(p1); });
        destroyer.join();
        expect(approx(evaluate_animation_curve(p1, 0.5f), 0.0f) && acquire_animation_curve(p1) == nullptr,
               "evaluate_animation_curve() invalidates immediately after off-main destroy");
        flush_graveyard();

        // SpinRwMutex: verify blocking wakeups when writer holds lock past the spin limit, and
        // reader/writer mutual exclusion under multi-thread contention.
        {
            SpinRwMutex rw;
            std::atomic<int> shared_val{0};
            std::atomic<bool> rw_bad{false};
            std::atomic<bool> writer_holding{false};
            std::thread blocker([&]() {
                rw.lock();
                writer_holding.store(true, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                shared_val.store(42, std::memory_order_relaxed);
                rw.unlock();
            });
            while (!writer_holding.load(std::memory_order_acquire)) std::this_thread::yield();
            // Readers and a second writer both exceed the bounded spin and block until `blocker` unlocks.
            std::thread w2([&]() {
                rw.lock();
                if (shared_val.load(std::memory_order_relaxed) != 42) rw_bad.store(true, std::memory_order_relaxed);
                shared_val.store(43, std::memory_order_relaxed);
                rw.unlock();
            });
            rw.lock_shared();
            const int v = shared_val.load(std::memory_order_relaxed);
            rw.unlock_shared();
            if (v != 42 && v != 43) rw_bad.store(true, std::memory_order_relaxed);
            blocker.join();
            w2.join();

            // Multi-thread reader/writer stress on SpinRwMutex.
            std::atomic<int> active_readers{0};
            std::atomic<int> active_writers{0};
            std::atomic<bool> stress_stop{false};
            std::vector<std::thread> readers;
            for (int r = 0; r < 3; r++) {
                readers.emplace_back([&]() {
                    while (!stress_stop.load(std::memory_order_acquire)) {
                        rw.lock_shared();
                        active_readers.fetch_add(1, std::memory_order_relaxed);
                        if (active_writers.load(std::memory_order_relaxed) != 0)
                            rw_bad.store(true, std::memory_order_relaxed);
                        active_readers.fetch_sub(1, std::memory_order_relaxed);
                        rw.unlock_shared();
                    }
                });
            }
            for (int i = 0; i < 400; i++) {
                rw.lock();
                active_writers.fetch_add(1, std::memory_order_relaxed);
                if (active_readers.load(std::memory_order_relaxed) != 0 ||
                    active_writers.load(std::memory_order_relaxed) != 1)
                    rw_bad.store(true, std::memory_order_relaxed);
                active_writers.fetch_sub(1, std::memory_order_relaxed);
                rw.unlock();
            }
            stress_stop.store(true, std::memory_order_release);
            for (auto& th : readers) th.join();
            expect(!rw_bad.load() && rw.try_lock(),
                   "SpinRwMutex blocks cleanly past spin limit and preserves reader/writer mutual exclusion");
            rw.unlock();
        }

        // drain_class_delta: first call full_reset, incremental add/remove/re-add, and overflow -> full_reset.
        {
            static int delta_reader = 0;
            static int frequent_reader = 0;
            {
                const ClassDeltaBatch b0 = drain_class_delta(ClassID::MonoBehaviour, &delta_reader);
                expect(b0.full_reset, "drain_class_delta(MonoBehaviour) first call sets full_reset");
                expect(drain_class_delta(ClassID::MonoBehaviour, &frequent_reader).full_reset,
                       "a second lifecycle consumer gets its own initial snapshot");
            }
            auto* mb1 = new MonoBehaviour();
            auto* mb2 = new MonoBehaviour();
            delete mb1;
            {
                const ClassDeltaBatch b1 = drain_class_delta(ClassID::MonoBehaviour, &delta_reader);
                expect(!b1.full_reset && b1.events.size() == 3 &&
                           b1.events[0].first == mb1 && b1.events[0].second &&
                           b1.events[1].first == mb2 && b1.events[1].second &&
                           b1.events[2].first == mb1 && !b1.events[2].second &&
                           b1.generation == class_generation(ClassID::MonoBehaviour),
                       "drain_class_delta() records chronological add/remove events and generation");
                const auto frequent = drain_class_delta(ClassID::MonoBehaviour, &frequent_reader);
                expect(!frequent.full_reset && frequent.events == b1.events,
                       "draining one lifecycle queue leaves the other intact");
            }
            // Trigger overflow (>4096 events) and verify automatic full_reset containing only live mb2.
            for (int i = 0; i < 2100; i++) {
                auto* tmp = new MonoBehaviour();
                delete tmp;
                if ((i + 1) % 700 == 0) {
                    const auto frequent = drain_class_delta(ClassID::MonoBehaviour, &frequent_reader);
                    expect(!frequent.full_reset && frequent.events.size() == 1400,
                           "overflow in a slow reader cannot suppress another reader's events");
                }
            }
            {
                const ClassDeltaBatch b2 = drain_class_delta(ClassID::MonoBehaviour, &delta_reader);
                bool found_mb2 = false;
                for (const auto& [o, added] : b2.events)
                    if (o == mb2 && added) found_mb2 = true;
                expect(b2.full_reset && b2.events.size() == 1 && found_mb2,
                       "drain_class_delta() falls back to full_reset with live objects on overflow");
            }
            delete mb2;
        }

        // ClassCache::view() returns live objects without rebuilding on stable generation and updates on churn.
        ClassCache<Camera> cam_cache(ClassID::Camera);
        bool rebuilt = false;
        const size_t base_cams = cam_cache.view(&rebuilt).size();
        auto* cam = new Camera();
        const size_t after_add = cam_cache.view(&rebuilt).size();
        expect(rebuilt && after_add == base_cams + 1, "ClassCache::view() rebuilds when a Camera is added");
        const size_t stable = cam_cache.view(&rebuilt).size();
        expect(!rebuilt && stable == after_add, "ClassCache::view() hits cache on stable generation");
        delete cam;
        const size_t after_del = cam_cache.view(&rebuilt).size();
        expect(rebuilt && after_del == base_cams, "ClassCache::view() rebuilds when a Camera is destroyed");

        // Transform::position() unrotated + rotated chains.
        auto* t_root = new Transform();
        t_root->local_position = {10.0f, 20.0f, 30.0f};
        t_root->local_scale = {2.0f, 3.0f, 4.0f};
        auto* t_child = new Transform();
        t_child->local_position = {1.0f, 2.0f, 3.0f};
        t_child->set_parent(t_root, false);
        const Vector3 p_unrot = t_child->position();
        expect(approx(p_unrot.x, 12.0f) && approx(p_unrot.y, 26.0f) && approx(p_unrot.z, 42.0f),
               "Transform::position() fast unrotated path applies parent scale and translation");
        // 90 deg around Z: (x, y) -> (-y, x)
        t_root->set_local_rotation({0.0f, 0.0f, std::sqrt(0.5f), std::sqrt(0.5f)});
        const Vector3 p_rot = t_child->position();
        expect(approx(p_rot.x, 4.0f) && approx(p_rot.y, 22.0f) && approx(p_rot.z, 42.0f),
               "Transform::position() rotated parent path applies rotation accurately");
        delete t_child;
        delete t_root;
    }

    // 24. Main-thread set-associative object_from_ptr()/find_object() cache:
    //     - >2000 distinct live objects stay valid with selective main-thread eviction;
    //     - same-address reuse (non-Object memory and new placement-constructed Object) never validates stale objects;
    //     - cross-thread destroy invalidates all ways atomically without resurrecting dead siblings on re-insert;
    //     - set_instance_id() evicts old ids on both main and worker threads.
    {
        profile::set_main_thread();
        constexpr size_t kMany = 2048;
        std::vector<Placeholder*> objs;
        std::vector<intptr_t> ptrs;
        std::vector<int32_t> ids;
        objs.reserve(kMany);
        ptrs.reserve(kMany);
        ids.reserve(kMany);
        for (size_t i = 0; i < kMany; i++) {
            auto* o = new Placeholder();
            objs.push_back(o);
            ptrs.push_back(reinterpret_cast<intptr_t>(o));
            ids.push_back(o->instance_id);
        }
        bool warm_ok = true;
        for (size_t i = 0; i < kMany; i++) {
            if (object_from_ptr(ptrs[i]) != objs[i] || find_object(ids[i]) != objs[i]) {
                warm_ok = false;
                break;
            }
        }
        expect(warm_ok, "set-associative cache resolves 2048 distinct live objects by pointer and id");

        // Retire even indices (exercises graveyard + main-thread selective eviction) and verify odd survive.
        for (size_t i = 0; i < kMany; i += 2) retire_object(objs[i]);
        bool retired_ok = true;
        for (size_t i = 0; i < kMany; i++) {
            Object* by_ptr = object_from_ptr(ptrs[i]);
            Object* by_id = find_object(ids[i]);
            if (i % 2 == 0) {
                if (by_ptr != nullptr || by_id != nullptr) {
                    retired_ok = false;
                    break;
                }
            } else {
                if (by_ptr != objs[i] || by_id != objs[i]) {
                    retired_ok = false;
                    break;
                }
            }
        }
        expect(retired_ok, "main-thread retire_object() evicts dead entries while preserving live siblings");
        flush_graveyard();
        bool post_flush_ok = true;
        for (size_t i = 0; i < kMany; i += 2) {
            if (object_from_ptr(ptrs[i]) != nullptr || find_object(ids[i]) != nullptr) {
                post_flush_ok = false;
                break;
            }
        }
        expect(post_flush_ok, "retired pointers/ids remain invalid after flush_graveyard()");

        // Cross-thread destroy of half the remaining objects; touch survivors FIRST to advance set epochs,
        // then confirm none of the worker-destroyed siblings are ever resurrected in any way.
        std::vector<Placeholder*> to_kill;
        std::vector<intptr_t> killed_ptrs;
        std::vector<int32_t> killed_ids;
        std::vector<Placeholder*> survivors;
        for (size_t i = 1; i < kMany; i += 2) {
            if (((i - 1) / 2) % 2 == 0) {
                to_kill.push_back(objs[i]);
                killed_ptrs.push_back(ptrs[i]);
                killed_ids.push_back(ids[i]);
            } else {
                survivors.push_back(objs[i]);
            }
        }
        // Re-warm every surviving and to-be-killed object in g_main_cache right before worker destroy.
        for (Placeholder* o : to_kill) {
            (void)object_from_ptr(reinterpret_cast<intptr_t>(o));
            (void)find_object(o->instance_id);
        }
        for (Placeholder* o : survivors) {
            (void)object_from_ptr(reinterpret_cast<intptr_t>(o));
            (void)find_object(o->instance_id);
        }
        std::thread killer([&] {
            for (Placeholder* o : to_kill) delete o;
        });
        killer.join();
        bool cross_ok = true;
        for (Placeholder* o : survivors) {
            if (object_from_ptr(reinterpret_cast<intptr_t>(o)) != o || find_object(o->instance_id) != o) {
                cross_ok = false;
                break;
            }
        }
        for (size_t i = 0; i < killed_ptrs.size() && cross_ok; i++) {
            if (object_from_ptr(killed_ptrs[i]) != nullptr || find_object(killed_ids[i]) != nullptr) {
                cross_ok = false;
                break;
            }
        }
        expect(cross_ok, "cross-thread destroy invalidates all ways without resurrecting dead siblings on re-insert");

        // set_instance_id() eviction on main and worker threads.
        bool reid_ok = true;
        const int32_t base_test_id = 9000002;  // positive even persistent-range id
        for (size_t i = 0; i < survivors.size() && i < 64; i++) {
            Placeholder* o = survivors[i];
            const int32_t old_id = o->instance_id;
            const int32_t new_id = base_test_id + int32_t(i * 2);
            if (!set_instance_id(o, new_id) || find_object(old_id) != nullptr || find_object(new_id) != o) {
                reid_ok = false;
                break;
            }
        }
        if (reid_ok && !survivors.empty()) {
            Placeholder* o = survivors[0];
            const int32_t old_id = o->instance_id;
            const int32_t worker_id = base_test_id + 10000;
            (void)find_object(old_id);
            bool set_ok = false;
            std::thread reid_worker([&] { set_ok = set_instance_id(o, worker_id); });
            reid_worker.join();
            if (!set_ok || find_object(old_id) != nullptr || find_object(worker_id) != o) reid_ok = false;
        }
        expect(reid_ok, "set_instance_id() evicts old id from 2-way main cache on main and worker threads");
        for (Placeholder* o : survivors) delete o;

        // Deterministic same-address reuse via placement new in a reusable storage buffer.
        alignas(Placeholder) unsigned char raw_storage[sizeof(Placeholder)];
        auto* first = new (raw_storage) Placeholder();
        const intptr_t same_addr = reinterpret_cast<intptr_t>(first);
        const int32_t first_id = first->instance_id;
        expect(object_from_ptr(same_addr) == first && find_object(first_id) == first,
               "same-address test: initial object resolves");
        first->~Placeholder();
        std::memset(raw_storage, 0xA5, sizeof(raw_storage));
        expect(object_from_ptr(same_addr) == nullptr && find_object(first_id) == nullptr,
               "same-address reuse as non-Object bytes never validates as live");
        auto* second = new (raw_storage) Placeholder();
        const int32_t second_id = second->instance_id;
        expect(reinterpret_cast<intptr_t>(second) == same_addr && second_id != first_id &&
                   object_from_ptr(same_addr) == second && find_object(first_id) == nullptr &&
                   find_object(second_id) == second,
               "same-address new Object resolves under its new id while old id stays invalid");
        second->~Placeholder();
        expect(object_from_ptr(same_addr) == nullptr && find_object(second_id) == nullptr,
               "same-address new Object invalidates cleanly on destroy");
    }

    // 25. Review-round hardening (#367):
    //     - flush_graveyard() off-main defers freeing to the main thread;
    //     - worker find_object()/object_from_ptr() bypasses epoch caching and never returns stale objects
    //       after a concurrent main-thread destroy or ID handoff (A -> new_id, B -> old_id);
    //     - set_instance_id() rejects retired/unregistered objects and id 0;
    //     - set_instance_id() bad_alloc during insert leaves old_id, o->instance_id, and cache intact.
    {
        profile::set_main_thread();
        flush_graveyard();

        // Off-main flush_graveyard() must not free retired objects.
        {
            auto* doomed = new Placeholder();
            const intptr_t doomed_ptr = reinterpret_cast<intptr_t>(doomed);
            const int32_t doomed_id = doomed->instance_id;
            retire_object(doomed);
            expect(graveyard_size() == 1, "retire_object() queues object in graveyard");
            std::thread off_main_flusher([] { flush_graveyard(); });
            off_main_flusher.join();
            expect(graveyard_size() == 1 && object_from_ptr(doomed_ptr) == nullptr &&
                       find_object(doomed_id) == nullptr,
                   "off-main flush_graveyard() defers freeing to the main thread");
            flush_graveyard();
            expect(graveyard_size() == 0, "main-thread flush_graveyard() drains deferred graveyard");
        }

        // Worker lookup paused while main thread destroys A (and flushes) and hands C's old ID to B.
        {
            auto* a = new Placeholder();
            auto* b = new Placeholder();
            auto* c = new Placeholder();
            const intptr_t ptr_a = reinterpret_cast<intptr_t>(a);
            const int32_t id_a = a->instance_id;
            const int32_t shared_id = 9200002;
            const int32_t new_id_c = 9200004;
            expect(set_instance_id(c, shared_id), "initial set_instance_id(c, shared_id) succeeds");

            std::atomic<int> phase{0};
            std::atomic<bool> worker_ok{false};
            std::thread worker([&] {
                // Warm/verify on worker before pause.
                const bool pre = (object_from_ptr(ptr_a) == a && find_object(id_a) == a &&
                                  find_object(shared_id) == c);
                phase.store(1, std::memory_order_release);
                while (phase.load(std::memory_order_acquire) < 2) std::this_thread::yield();
                // Resume after main destroys A and transfers shared_id from C to B.
                const bool post = (object_from_ptr(ptr_a) == nullptr && find_object(id_a) == nullptr &&
                                   find_object(shared_id) == b && find_object(new_id_c) == c);
                worker_ok.store(pre && post, std::memory_order_release);
            });
            while (phase.load(std::memory_order_acquire) < 1) std::this_thread::yield();
            retire_object(a);
            flush_graveyard();
            expect(set_instance_id(c, new_id_c) && set_instance_id(b, shared_id),
                   "main thread transfers shared_id from C to B");
            phase.store(2, std::memory_order_release);
            worker.join();
            expect(worker_ok.load(std::memory_order_acquire),
                   "worker lookup after pause never returns destroyed A or stale owner C for transferred ID");
            delete b;
            delete c;
        }

        // set_instance_id() rejects retired/unregistered objects and id 0.
        {
            auto* live = new Placeholder();
            expect(!set_instance_id(live, 0), "set_instance_id() rejects id 0");
            const int32_t prev_id = live->instance_id;
            retire_object(live);
            expect(!set_instance_id(live, 9200010), "set_instance_id() rejects retired object");
            expect(live->instance_id == prev_id && find_object(9200010) == nullptr &&
                       object_from_ptr(reinterpret_cast<intptr_t>(live)) == nullptr,
                   "rejected set_instance_id() on retired object leaves id and cache untouched");
            flush_graveyard();
        }

        // set_instance_id() strong exception safety: bad_alloc in insert_moved_locked leaves old mapping intact.
        {
            auto* o = new Placeholder();
            const int32_t slot_orig_id = o->instance_id;
            (void)find_object(slot_orig_id);
            // Odd positive ID always goes to g_moved (guaranteed allocation on fresh key).
            const int32_t sparse_id_1 = 0x55555551;
            const int32_t sparse_id_2 = 0x55555553;
            bool threw_1 = false;
            arm_alloc_failure(1);
            try {
                (void)set_instance_id(o, sparse_id_1);
            } catch (const std::bad_alloc&) {
                threw_1 = true;
            }
            disarm_alloc_failure();
            expect(threw_1 && o->instance_id == slot_orig_id && find_object(slot_orig_id) == o &&
                       find_object(sparse_id_1) == nullptr,
                   "set_instance_id() bad_alloc from slot id preserves old id and cache");

            // Now move o to sparse_id_1, warm cache, and fail moving from sparse_id_1 -> sparse_id_2.
            expect(set_instance_id(o, sparse_id_1) && find_object(sparse_id_1) == o,
                   "set_instance_id() succeeds once allocation is restored");
            bool threw_2 = false;
            arm_alloc_failure(1);
            try {
                (void)set_instance_id(o, sparse_id_2);
            } catch (const std::bad_alloc&) {
                threw_2 = true;
            }
            disarm_alloc_failure();
            expect(threw_2 && o->instance_id == sparse_id_1 && find_object(sparse_id_1) == o &&
                       find_object(sparse_id_2) == nullptr,
                   "set_instance_id() bad_alloc from moved id preserves old moved mapping and cache");
            delete o;
        }

        // Physics2D dirty-transform list: tracks only Transforms with physics_subtree_count > 0, deduplicates
        // repeated writes, unlinks in O(1) on retire_object() and raw delete without leaving dangling pointers.
        {
            clear_physics_dirty_transforms();
            auto* plain = new Transform();
            plain->set_local_position({1, 2, 3});
            expect(!plain->physics_dirty() && !has_physics_dirty_transforms(),
                   "Transform without physics_subtree_count stays out of physics dirty list");

            auto* parent = new Transform();
            auto* child_a = new Transform();
            auto* child_b = new Transform();
            child_a->set_parent(parent, false);
            child_b->set_parent(parent, false);
            child_a->adjust_physics_subtree_count(1);
            child_b->adjust_physics_subtree_count(1);
            clear_physics_dirty_transforms();

            parent->set_local_position({1, 0, 0});
            child_a->set_local_position({2, 0, 0});
            child_a->set_local_position({3, 0, 0});  // repeated write must not duplicate
            child_b->set_local_position({4, 0, 0});
            expect(parent->physics_dirty() && child_a->physics_dirty() && child_b->physics_dirty() &&
                       has_physics_dirty_transforms(),
                   "Transforms with physics_subtree_count > 0 enter physics dirty list");

            // Retire child_a (middle slot) and raw-delete child_b (last/swapped slot) before draining.
            retire_object(child_a);
            flush_graveyard();
            delete child_b;
            expect(!parent->destroyed && parent->physics_dirty(),
                   "retiring/deleting sibling dirty Transforms keeps remaining dirty Transform valid");

            std::vector<Transform*> drained;
            const bool overflow = take_physics_dirty_transforms(drained);
            expect(!overflow && drained.size() == 1 && drained[0] == parent,
                   "draining physics dirty list returns only surviving dirty Transforms");
            clear_physics_dirty_flags(drained);
            expect(!parent->physics_dirty() && !has_physics_dirty_transforms(),
                   "clear_physics_dirty_flags resets dirty bit and empties list");

            // Off-main retire_object() must preserve physics_dirty_slot so main-thread flush_graveyard()
            // unlinks the Transform before freeing memory (preventing dangling pointers in the dirty list).
            auto* worker_tr = new Transform();
            worker_tr->adjust_physics_subtree_count(1);
            parent->adjust_physics_subtree_count(1);
            worker_tr->set_local_position({5, 0, 0});
            parent->set_local_position({6, 0, 0});
            expect(worker_tr->physics_dirty() && parent->physics_dirty(),
                   "dirty Transforms queued before off-main retire_object()");
            std::thread off_main_retire([worker_tr] { retire_object(worker_tr); });
            off_main_retire.join();
            expect(worker_tr->physics_dirty(),
                   "off-main retire_object() preserves physics_dirty_slot until main-thread cleanup");
            flush_graveyard();
            std::vector<Transform*> after_worker_flush;
            const bool overflow_after_worker = take_physics_dirty_transforms(after_worker_flush);
            expect(overflow_after_worker && after_worker_flush.size() == 1 && after_worker_flush[0] == parent,
                   "main-thread flush_graveyard() unlinks off-main retired Transform without dangling entries");
            clear_physics_dirty_flags(after_worker_flush);

            delete parent;
            delete plain;
            clear_physics_dirty_transforms();
        }

        // object_from_ptr() and find_object() cache eviction across >1000 live objects (exceeding the compact
        // 128-set x 6-way live cache and 128-set x 2-way id cache) + same-thread and cross-thread destroy invalidation.
        {
            constexpr size_t kMany = 1024;
            std::vector<Placeholder*> objs;
            objs.reserve(kMany);
            for (size_t i = 0; i < kMany; i++) objs.push_back(new Placeholder());

            bool all_found = true;
            for (size_t pass = 0; pass < 2; pass++) {
                for (Placeholder* p : objs) {
                    if (object_from_ptr(reinterpret_cast<intptr_t>(p)) != p || find_object(p->instance_id) != p) {
                        all_found = false;
                        break;
                    }
                }
            }
            expect(all_found, "object_from_ptr/find_object resolve all 1024 live objects across cache eviction");

            // Same-thread destroy of every even object must invalidate both caches immediately while preserving odd objects.
            std::vector<intptr_t> dead_ptrs;
            std::vector<int32_t> dead_ids;
            for (size_t i = 0; i < kMany; i += 2) {
                dead_ptrs.push_back(reinterpret_cast<intptr_t>(objs[i]));
                dead_ids.push_back(objs[i]->instance_id);
                delete objs[i];
                objs[i] = nullptr;
            }
            bool half_ok = true;
            for (size_t i = 0; i < dead_ptrs.size(); i++) {
                if (object_from_ptr(dead_ptrs[i]) != nullptr || find_object(dead_ids[i]) != nullptr) {
                    half_ok = false;
                    break;
                }
            }
            for (size_t i = 1; i < kMany; i += 2) {
                if (object_from_ptr(reinterpret_cast<intptr_t>(objs[i])) != objs[i] ||
                    find_object(objs[i]->instance_id) != objs[i]) {
                    half_ok = false;
                    break;
                }
            }
            expect(half_ok, "same-thread destroys invalidate evicted/cached entries while keeping survivors live");

            // Warm remaining entries, then destroy half of the survivors off-main to exercise 32-bit epoch invalidation.
            std::vector<Placeholder*> worker_victims;
            std::vector<intptr_t> worker_ptrs;
            std::vector<int32_t> worker_ids;
            for (size_t i = 1; i < kMany; i += 4) {
                worker_victims.push_back(objs[i]);
                worker_ptrs.push_back(reinterpret_cast<intptr_t>(objs[i]));
                worker_ids.push_back(objs[i]->instance_id);
                objs[i] = nullptr;
            }
            std::thread killer([&] {
                for (Placeholder* v : worker_victims) delete v;
            });
            killer.join();
            bool epoch_ok = true;
            for (size_t i = 0; i < worker_ptrs.size(); i++) {
                if (object_from_ptr(worker_ptrs[i]) != nullptr || find_object(worker_ids[i]) != nullptr) {
                    epoch_ok = false;
                    break;
                }
            }
            for (Placeholder* p : objs) {
                if (!p) continue;
                if (object_from_ptr(reinterpret_cast<intptr_t>(p)) != p || find_object(p->instance_id) != p) {
                    epoch_ok = false;
                    break;
                }
            }
            expect(epoch_ok, "cross-thread destroys invalidate 32-bit epoch cache while keeping survivors live");
            for (Placeholder* p : objs) delete p;
        }
    }

    // 23. NativeHandleTable & NativeRectOffset: generational handles, synchronized overlapping lookup/destroy/drain,
    //     worker lookup refusal vs scoped with_handle(), and deterministic destroy_gen_ wrap handling.
    {
        profile::set_main_thread();
        flush_graveyard();
        const size_t base_live = rect_offset_live_count_for_test();
        const intptr_t ro_h1 = create_rect_offset(11, 22, 33, 44);
        NativeRectOffset* ro = rect_offset_from_ptr(ro_h1);
        expect(ro != nullptr && rect_offset_live_count_for_test() == base_live + 1,
               "NativeRectOffset caches and resolves on main thread");

        // Synchronized overlapping lookup & finalizer-thread destroy: main thread keeps calling lookup()
        // and reading the held pointer while the finalizer destroys the handle, before flush_graveyard().
        std::atomic<bool> go_destroy{false};
        std::atomic<bool> destroy_done{false};
        std::thread finalizer([&]() {
            while (!go_destroy.load(std::memory_order_acquire)) std::this_thread::yield();
            destroy_rect_offset(ro_h1);
            destroy_done.store(true, std::memory_order_release);
        });
        bool overlap_ok = true;
        go_destroy.store(true, std::memory_order_release);
        while (!destroy_done.load(std::memory_order_acquire)) {
            NativeRectOffset* cur = rect_offset_from_ptr(ro_h1);
            if (cur && (cur != ro || cur->left != 11 || cur->bottom != 44)) overlap_ok = false;
            if (ro->left != 11 || ro->right != 22 || ro->top != 33 || ro->bottom != 44) overlap_ok = false;
        }
        finalizer.join();
        expect(overlap_ok, "overlapping main-thread lookup/read and finalizer-thread destroy stay valid");
        expect(rect_offset_from_ptr(ro_h1) == nullptr,
               "NativeRectOffset lookup returns null immediately after finalizer-thread destroy");
        expect(rect_offset_live_count_for_test() == base_live,
               "NativeRectOffset live count drops immediately on finalizer-thread destroy");
        expect(rect_offset_graveyard_size_for_test() >= 1,
               "NativeRectOffset defers deletion to graveyard before flush_graveyard()");
        expect(ro->left == 11 && ro->right == 22 && ro->top == 33 && ro->bottom == 44,
               "held NativeRectOffset* remains readable until flush_graveyard()");
        flush_graveyard();
        expect(rect_offset_graveyard_size_for_test() == 0,
               "NativeRectOffset graveyard drains to 0 on flush_graveyard()");

        // Slot reuse after flush_graveyard() must mint a new generation so stale handle ro_h1 never aliases ro_h2.
        const intptr_t ro_h2 = create_rect_offset(55, 66, 77, 88);
        expect(ro_h2 != 0 && ro_h2 != ro_h1 && rect_offset_from_ptr(ro_h1) == nullptr,
               "reused NativeRectOffset slot produces distinct generational handle and rejects stale handle");
        destroy_rect_offset(ro_h1);  // stale destroy must not affect ro_h2
        expect(rect_offset_from_ptr(ro_h2) != nullptr && rect_offset_from_ptr(ro_h2)->left == 55,
               "stale NativeRectOffset destroy does not clobber reused slot");
        destroy_rect_offset(ro_h2);
        flush_graveyard();

        // NativeAnimationCurve generational reuse: stale handle never aliases new curve after flush_graveyard().
        {
            NativeKeyframe k1[2] = {};
            k1[0].time = 0.0f;
            k1[0].value = 10.0f;
            k1[1].time = 1.0f;
            k1[1].value = 10.0f;
            const intptr_t h1 = create_animation_curve(k1, 2);
            expect(std::fabs(evaluate_animation_curve(h1, 0.5f) - 10.0f) < 1e-4f,
                   "NativeAnimationCurve evaluates before destroy");
            destroy_animation_curve(h1);
            flush_graveyard();

            NativeKeyframe k2[2] = {};
            k2[0].time = 0.0f;
            k2[0].value = 99.0f;
            k2[1].time = 1.0f;
            k2[1].value = 99.0f;
            const intptr_t h2 = create_animation_curve(k2, 2);
            expect(h2 != 0 && h2 != h1 && acquire_animation_curve(h1) == nullptr &&
                       std::fabs(evaluate_animation_curve(h1, 0.5f)) < 1e-4f,
                   "stale NativeAnimationCurve handle never aliases reused slot after reclamation");
            destroy_animation_curve(h1);  // stale destroy must not touch h2
            expect(std::fabs(evaluate_animation_curve(h2, 0.5f) - 99.0f) < 1e-4f,
                   "stale NativeAnimationCurve destroy leaves reused slot intact");
            // Off-main animation_curve_from_ptr() refuses raw pointer; acquire_animation_curve() succeeds.
            std::atomic<bool> worker_raw_null{false};
            std::atomic<bool> worker_acquire_ok{false};
            std::thread worker([&]() {
                worker_raw_null.store(animation_curve_from_ptr(h2) == nullptr, std::memory_order_release);
                worker_acquire_ok.store(acquire_animation_curve(h2) != nullptr, std::memory_order_release);
            });
            worker.join();
            expect(worker_raw_null.load() && worker_acquire_ok.load(),
                   "off-main animation_curve_from_ptr() refuses raw pointer while acquire_animation_curve() succeeds");
            destroy_animation_curve(h2);
            flush_graveyard();
        }

        // Destructor-tracking NativeHandleTable<Tracked>: synchronized overlapping lookup/destroy/drain,
        // worker lookup() refusal vs with_handle(), and deterministic 32-bit destroy_gen_ wrap handling.
        struct Tracked {
            int value = 0;
            std::atomic<int>* dtor_count = nullptr;
            ~Tracked() {
                if (dtor_count) dtor_count->fetch_add(1, std::memory_order_relaxed);
            }
        };
        std::atomic<int> dtors{0};
        NativeHandleTable<Tracked> table;
        const intptr_t tp = table.create(77, &dtors);
        Tracked* t = table.lookup(tp);
        expect(t != nullptr && table.live_count() == 1, "NativeHandleTable creates and caches handle");

        // Off-main lookup() refuses raw pointer; off-main with_handle() safely reads under mutex.
        std::atomic<bool> off_main_lookup_null{false};
        std::atomic<int> off_main_scoped_val{0};
        std::thread reader([&]() {
            off_main_lookup_null.store(table.lookup(tp) == nullptr, std::memory_order_release);
            table.with_handle(tp, [&](Tracked& obj) { off_main_scoped_val.store(obj.value, std::memory_order_release); });
        });
        reader.join();
        expect(off_main_lookup_null.load() && off_main_scoped_val.load() == 77,
               "NativeHandleTable::lookup() refuses off-main raw pointer while with_handle() succeeds");

        // Synchronized overlapping lookup + off-main destroy before drain_graveyard().
        std::atomic<bool> start_fin{false};
        std::atomic<bool> fin_done{false};
        std::thread fin2([&]() {
            while (!start_fin.load(std::memory_order_acquire)) std::this_thread::yield();
            table.destroy(tp);
            fin_done.store(true, std::memory_order_release);
        });
        bool tracked_overlap_ok = true;
        start_fin.store(true, std::memory_order_release);
        while (!fin_done.load(std::memory_order_acquire)) {
            Tracked* cur = table.lookup(tp);
            if (cur && (cur != t || cur->value != 77)) tracked_overlap_ok = false;
            if (dtors.load(std::memory_order_acquire) != 0 || t->value != 77) tracked_overlap_ok = false;
        }
        fin2.join();
        expect(tracked_overlap_ok && table.lookup(tp) == nullptr && table.live_count() == 0 &&
                   table.graveyard_size() == 1,
               "NativeHandleTable overlapping lookup/destroy invalidates cache and queues graveyard");
        expect(dtors.load(std::memory_order_acquire) == 0 && t->value == 77,
               "NativeHandleTable does not run destructor on finalizer thread before drain_graveyard()");
        table.drain_graveyard();
        expect(dtors.load(std::memory_order_acquire) == 1 && table.graveyard_size() == 0,
               "NativeHandleTable runs destructor once on drain_graveyard()");

        // Deterministic near-wrap test: cache entry at gen=1 must NOT revive when destroy_gen_ wraps UINT32_MAX -> 1,
        // even without calling drain_graveyard() in between.
        {
            NativeHandleTable<Tracked> wrap_table;
            std::atomic<int> wrap_dtors{0};
            const intptr_t h_victim = wrap_table.create(101, &wrap_dtors);
            const intptr_t h_trigger = wrap_table.create(202, &wrap_dtors);
            expect(wrap_table.lookup(h_victim) != nullptr, "wrap test primes main_cache_ at gen=1");
            wrap_table.destroy(h_victim);  // gen: 1 -> 2 (h_victim cache slot still holds gen=1)
            wrap_table.set_destroy_gen_for_test(UINT32_MAX);
            wrap_table.destroy(h_trigger);  // wraps gen: UINT32_MAX -> 1, bumps wrap_epoch_
            expect(wrap_table.lookup(h_victim) == nullptr && wrap_table.lookup(h_trigger) == nullptr,
                   "destroy_gen_ wrap UINT32_MAX -> 1 never revives stale main_cache_ entries");
            wrap_table.drain_graveyard();
            expect(wrap_dtors.load(std::memory_order_acquire) == 2 && wrap_table.graveyard_size() == 0,
                   "wrap test drains both retired entries cleanly");
        }

        // Deterministic generation-exhaustion retirement for NativeHandleTable<Tracked>:
        // destroying a slot at kHandleGenMask must permanently retire that slot (never wrap back to gen=1).
        {
            NativeHandleTable<Tracked> exh_table;
            std::atomic<int> exh_dtors{0};
            const intptr_t h_orig = exh_table.create(111, &exh_dtors);
            const uintptr_t orig_slot = static_cast<uintptr_t>(h_orig) & detail::kHandleSlotMask;
            const intptr_t h_max = exh_table.exhaust_slot_gen_for_test(h_orig);
            expect(h_max != 0 && h_max != h_orig &&
                       (static_cast<uintptr_t>(h_max) & detail::kHandleSlotMask) == orig_slot &&
                       exh_table.lookup(h_orig) == nullptr && exh_table.lookup(h_max) != nullptr,
                   "NativeHandleTable exhaust_slot_gen_for_test advances live slot to kHandleGenMask");
            expect(exh_table.destroy(h_max) && exh_table.live_count() == 0,
                   "NativeHandleTable destroys kHandleGenMask handle");
            exh_table.drain_graveyard();

            const intptr_t h_next = exh_table.create(222, &exh_dtors);
            const uintptr_t next_slot = static_cast<uintptr_t>(h_next) & detail::kHandleSlotMask;
            expect(h_next != 0 && h_next != h_orig && h_next != h_max && next_slot != orig_slot,
                   "exhausted NativeHandleTable slot is permanently retired and next allocation takes a fresh slot");
            expect(exh_table.lookup(h_orig) == nullptr && exh_table.lookup(h_max) == nullptr &&
                       !exh_table.destroy(h_orig) && !exh_table.destroy(h_max),
                   "stale lookup/destroy on original and kHandleGenMask handles safely fail/no-op");
            expect(exh_table.lookup(h_next) != nullptr && exh_table.lookup(h_next)->value == 222,
                   "fresh NativeHandleTable handle remains intact after stale operations");
            exh_table.destroy(h_next);
            exh_table.drain_graveyard();
            expect(exh_dtors.load(std::memory_order_acquire) == 2 && exh_table.live_count() == 0 &&
                       exh_table.graveyard_size() == 0,
                   "NativeHandleTable generation-exhaustion test frees all objects cleanly");
        }

        // Deterministic generation-exhaustion retirement for AnimCurveRegistry:
        // destroying a curve slot at kHandleGenMask permanently retires that slot (never aliases h_orig).
        {
            flush_graveyard();
            const size_t base_curves = animation_curve_live_count_for_test();
            NativeKeyframe k1[2] = {};
            k1[0].time = 0.0f;
            k1[0].value = 12.0f;
            k1[1].time = 1.0f;
            k1[1].value = 12.0f;
            const intptr_t h_orig = create_animation_curve(k1, 2);
            const uintptr_t orig_slot = static_cast<uintptr_t>(h_orig) & detail::kHandleSlotMask;
            const intptr_t h_max = exhaust_animation_curve_slot_gen_for_test(h_orig);
            expect(h_max != 0 && h_max != h_orig &&
                       (static_cast<uintptr_t>(h_max) & detail::kHandleSlotMask) == orig_slot &&
                       acquire_animation_curve(h_orig) == nullptr &&
                       std::fabs(evaluate_animation_curve(h_max, 0.5f) - 12.0f) < 1e-4f,
                   "AnimCurveRegistry exhaust_animation_curve_slot_gen_for_test advances slot to kHandleGenMask");
            destroy_animation_curve(h_max);
            flush_graveyard();

            // Allocate until free_slots (from any earlier tests) would have recycled orig_slot if it hadn't been retired.
            std::vector<intptr_t> allocated;
            bool reused_exhausted_slot = false;
            NativeKeyframe k2[2] = {};
            k2[0].time = 0.0f;
            k2[0].value = 34.0f;
            k2[1].time = 1.0f;
            k2[1].value = 34.0f;
            for (int i = 0; i < 32; ++i) {
                const intptr_t h = create_animation_curve(k2, 2);
                allocated.push_back(h);
                if ((static_cast<uintptr_t>(h) & detail::kHandleSlotMask) == orig_slot) reused_exhausted_slot = true;
            }
            expect(!reused_exhausted_slot && acquire_animation_curve(h_orig) == nullptr &&
                       acquire_animation_curve(h_max) == nullptr &&
                       std::fabs(evaluate_animation_curve(h_orig, 0.5f)) < 1e-4f &&
                       std::fabs(evaluate_animation_curve(h_max, 0.5f)) < 1e-4f,
                   "exhausted AnimCurveRegistry slot is permanently retired and never reused");
            destroy_animation_curve(h_orig);
            destroy_animation_curve(h_max);
            expect(animation_curve_live_count_for_test() == base_curves + allocated.size() &&
                       std::fabs(evaluate_animation_curve(allocated.back(), 0.5f) - 34.0f) < 1e-4f,
                   "stale destroy on exhausted AnimCurveRegistry handles safely no-ops without affecting live curves");
            for (intptr_t h : allocated) destroy_animation_curve(h);
            flush_graveyard();
            expect(animation_curve_live_count_for_test() == base_curves &&
                       animation_curve_graveyard_size_for_test() == 0,
                   "AnimCurveRegistry generation-exhaustion test frees all curves cleanly");
        }

        // Transform::rotation() / set_rotation() / world_pose_and_basis() / world_point_rot_lossy_scale()
        // conjugate child rotations by negative ancestor scale signs S = diag(sx, sy, sz), matching Unity.
        {
            auto q_near = [](const Quaternion& a, const Quaternion& b, float eps = 1e-4f) {
                const float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
                const float s = dot < 0.0f ? -1.0f : 1.0f;
                return std::fabs(a.x - s * b.x) < eps && std::fabs(a.y - s * b.y) < eps &&
                       std::fabs(a.z - s * b.z) < eps && std::fabs(a.w - s * b.w) < eps;
            };
            auto v_near = [](const Vector3& a, const Vector3& b, float eps = 1e-3f) {
                return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps;
            };
            // FromToRotation(down, (-0.9620, -0.2730, 0))
            const Quaternion q_down{0.0f, 0.0f, -0.60291f, 0.79781f};
            // FromToRotation(right, (-0.9620, -0.2730, 0))
            const Quaternion q_right{0.0f, 0.0f, -0.99046f, 0.13782f};
            // 3D quaternion (normalized)
            const Quaternion q_3d_raw{0.23f, -0.41f, 0.37f, 0.80f};
            const float inv_n = 1.0f / std::sqrt(q_3d_raw.x * q_3d_raw.x + q_3d_raw.y * q_3d_raw.y +
                                                 q_3d_raw.z * q_3d_raw.z + q_3d_raw.w * q_3d_raw.w);
            const Quaternion q_3d{q_3d_raw.x * inv_n, q_3d_raw.y * inv_n, q_3d_raw.z * inv_n, q_3d_raw.w * inv_n};

            auto make_go_t = [](const char* name) {
                auto* go = new GameObject();
                go->name = name;
                auto* t = new Transform();
                go->add_component(t);
                return go;
            };
            auto* p_go = make_go_t("NegScaleParent");
            auto* c_go = make_go_t("NegScaleChild");
            Transform* pt = p_go->transform();
            Transform* ct = c_go->transform();
            ct->set_parent(pt, false);

            // Parent scale (-1, 1, 1): Z-rotation conjugates to -Z.
            pt->local_scale = {-1.0f, 1.0f, 1.0f};
            ct->set_rotation(q_down);
            expect(q_near(ct->local_rotation, {0.0f, 0.0f, 0.60291f, 0.79781f}) && q_near(ct->rotation(), q_down),
                   "negative X parent scale conjugates set_rotation/rotation for q_down");
            expect(v_near(ct->transform_vector({0.0f, -1.0f, 0.0f}), {-0.9620f, -0.2730f, 0.0f}),
                   "child world down aligns with target direction under (-1,1,1) parent");

            // Child with localScale=(-1,1,1) under parent (-1,1,1) with set_rotation(q_right): world X aligns!
            ct->local_scale = {-1.0f, 1.0f, 1.0f};
            ct->set_rotation(q_right);
            expect(q_near(ct->local_rotation, {0.0f, 0.0f, 0.99046f, 0.13782f}) && q_near(ct->rotation(), q_right),
                   "double-negative scale child+parent conjugates rotation by parent scale only");
            expect(v_near(ct->transform_vector({1.0f, 0.0f, 0.0f}), {-0.9620f, -0.2730f, 0.0f}),
                   "double-negative scale child world right aligns straight along target dir");

            // Parent rotated 25 deg + scale (-1, 1, 1) + 3D target rotation: world_pose_and_basis & lossy match.
            const float rad = 25.0f * 3.14159265f / 180.0f;
            pt->set_local_rotation({0.0f, 0.0f, std::sin(rad * 0.5f), std::cos(rad * 0.5f)});
            pt->local_scale = {-2.0f, 1.0f, 1.0f};
            ct->local_scale = {1.0f, 1.0f, 1.0f};
            ct->set_rotation(q_3d);
            expect(q_near(ct->rotation(), q_3d), "3D rotation round-trips under rotated (-2,1,1) parent");
            Vector3 wp{}, wx{}, wy{}, wz{}, wpt{}, ls{};
            Quaternion wr{}, wr2{};
            ct->world_pose_and_basis(wp, wr, wx, wy, wz);
            ct->world_point_rot_lossy_scale({0.0f, 0.0f, 0.0f}, wpt, wr2, ls);
            expect(q_near(wr, q_3d) && q_near(wr2, q_3d) && v_near(ls, ct->lossy_scale()),
                   "world_pose_and_basis and world_point_rot_lossy_scale agree with rotation() and lossy_scale()");

            // 2-level hierarchy: GP(-1,1,1) -> P(-1,1,1) -> C cancels out to identity conjugation.
            auto* gp_go = make_go_t("NegScaleGP");
            Transform* gpt = gp_go->transform();
            gpt->local_scale = {-1.0f, 1.0f, 1.0f};
            pt->set_parent(gpt, false);
            pt->set_local_rotation({0.0f, 0.0f, 0.0f, 1.0f});
            pt->local_scale = {-1.0f, 1.0f, 1.0f};
            ct->set_rotation(q_3d);
            expect(q_near(ct->local_rotation, q_3d) && q_near(ct->rotation(), q_3d),
                   "two (-1,1,1) ancestors cancel out to identity rotation conjugation");

            // (-1,-1,-1) parent scale leaves rotation unchanged (sy*sz = sx*sz = sx*sy = +1).
            pt->set_parent(nullptr, false);
            pt->local_scale = {-1.0f, -1.0f, -1.0f};
            ct->set_rotation(q_3d);
            expect(q_near(ct->local_rotation, q_3d) && q_near(ct->rotation(), q_3d),
                   "uniform negative (-1,-1,-1) parent scale preserves child rotation");

            // SetParent(..., true) into (-1,1,1) parent preserves world direction and world rotation.
            pt->local_scale = {-1.0f, 1.0f, 1.0f};
            ct->set_parent(nullptr, false);
            ct->local_scale = {1.0f, 1.0f, 1.0f};
            ct->set_rotation(q_down);
            const Vector3 before_down = ct->transform_vector({0.0f, -1.0f, 0.0f});
            ct->set_parent(pt, true);
            expect(q_near(ct->rotation(), q_down) && v_near(ct->transform_vector({0.0f, -1.0f, 0.0f}), before_down),
                   "SetParent(worldPositionStays=true) into (-1,1,1) parent preserves world rotation and axes");

            retire_object(ct);
            retire_object(c_go);
            retire_object(pt);
            retire_object(p_go);
            retire_object(gpt);
            retire_object(gp_go);
            flush_graveyard();
        }
    }

    // 29. Activity hook observer-mask filtering, 32-bit ClassIdBitset coverage, AnimationCurve binary search (>8 keys),
    //     and Transform::ensure_world_pose_slow() unit-scale / identity-rotation fast paths.
    {
        auto approx = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
        // Masked activity hook: only fires when go->activity_observer_mask() overlaps the hook's mask.
        static int s_anim_hook_calls = 0;
        static GameObject* s_anim_hook_last = nullptr;
        auto anim_only_hook = [](GameObject* go) {
            s_anim_hook_calls++;
            s_anim_hook_last = go;
        };
        add_game_object_activity_hook(anim_only_hook, GameObject::kObserverAnimator);

        auto* plain_go = new GameObject();
        auto* plain_tr = new Transform();
        plain_go->add_component(plain_tr);
        auto* cam = new Camera();
        plain_go->add_component(cam);  // kObserverCamera only, NOT kObserverAnimator
        s_anim_hook_calls = 0;
        plain_go->set_active_self(false);
        plain_go->set_active_self(true);
        expect(s_anim_hook_calls == 0,
               "activity hook with kObserverAnimator mask does not fire for Camera-only GameObject");

        auto* anim_go = new GameObject();
        auto* anim_tr = new Transform();
        anim_go->add_component(anim_tr);
        auto* anim = new Animator();
        anim_go->add_component(anim);  // kObserverAnimator
        s_anim_hook_calls = 0;
        s_anim_hook_last = nullptr;
        anim_go->set_active_self(false);
        expect(s_anim_hook_calls == 1 && s_anim_hook_last == anim_go,
               "activity hook with kObserverAnimator mask fires when Animator GameObject deactivates");
        const uint32_t seq_before = anim_go->activation_seq;
        anim_go->set_active_self(true);
        expect(s_anim_hook_calls == 2 && anim_go->activation_seq > seq_before,
               "leaf GameObject reactivation fires masked hook and advances activation_seq");

        // Re-registering the same hook with another mask ORs masks together.
        add_game_object_activity_hook(anim_only_hook, GameObject::kObserverCamera);
        s_anim_hook_calls = 0;
        plain_go->set_active_self(false);
        expect(s_anim_hook_calls == 1 && s_anim_hook_last == plain_go,
               "re-registering activity hook merges observer masks");

        retire_object(cam);
        retire_object(plain_tr);
        retire_object(plain_go);
        retire_object(anim);
        retire_object(anim_tr);
        retire_object(anim_go);
        flush_graveyard();

        // 32-bit ClassIdBitset coverage for low, boundary, and high ClassIDs.
        expect(!class_is_component_base(ClassID::Object) && !class_is_component_base(ClassID::GameObject) &&
                   !class_is_component_base(ClassID::AvatarMask) && !class_is_component_base(ClassID::AudioMixerSnapshot) &&
                   class_is_component_base(ClassID::Transform) && class_is_component_base(ClassID::MonoBehaviour) &&
                   class_is_component_base(ClassID::PlayableDirector) && class_is_component_base(ClassID::Grid) &&
                   class_is_component_base(ClassID::Tilemap) && class_is_component_base(ClassID::Placeholder),
               "32-bit ClassIdBitset classifies component and non-component ClassIDs across full range");
        expect(class_is_behaviour_base(ClassID::Behaviour) && class_is_behaviour_base(ClassID::MonoBehaviour) &&
                   class_is_behaviour_base(ClassID::AudioSource) && class_is_behaviour_base(ClassID::PlayableDirector) &&
                   class_is_behaviour_base(ClassID::Grid) && class_is_behaviour_base(ClassID::Tilemap) &&
                   !class_is_behaviour_base(ClassID::Transform) && !class_is_behaviour_base(ClassID::MeshRenderer) &&
                   !class_is_behaviour_base(ClassID::GameObject) && !class_is_behaviour_base(ClassID::Placeholder),
               "32-bit ClassIdBitset classifies Behaviour and non-Behaviour ClassIDs across full range");

        // AnimationCurve binary search (>8 keys) including duplicate times and stepped tangents.
        std::vector<NativeKeyframe> keys;
        for (int i = 0; i < 16; i++) {
            NativeKeyframe k{};
            k.time = float(i) * 0.5f;
            k.value = float(i * 2);
            k.in_tangent = 4.0f;
            k.out_tangent = 4.0f;
            keys.push_back(k);
        }
        // Insert duplicate key time at t = 3.0f (step from 12.0 to 100.0).
        NativeKeyframe dup{};
        dup.time = 3.0f;
        dup.value = 100.0f;
        dup.in_tangent = 0.0f;
        dup.out_tangent = 0.0f;
        keys.push_back(dup);
        const intptr_t big_curve = create_animation_curve(keys.data(), keys.size());
        expect(approx(evaluate_animation_curve(big_curve, -1.0f), 0.0f) &&
                   approx(evaluate_animation_curve(big_curve, 0.25f), 1.0f) &&
                   approx(evaluate_animation_curve(big_curve, 2.75f), 11.0f) &&
                   approx(evaluate_animation_curve(big_curve, 3.0f), 100.0f) &&
                   approx(evaluate_animation_curve(big_curve, 7.5f), 30.0f) &&
                   approx(evaluate_animation_curve(big_curve, 99.0f), 30.0f),
               "AnimationCurve binary search (>8 keys) handles interpolation, duplicate key times, and clamping");
        destroy_animation_curve(big_curve);
        flush_graveyard();

        // Deep chain with mixed unit/non-unit scales and identity/non-identity rotations.
        auto* r0 = new Transform();
        auto* r1 = new Transform();
        auto* r2 = new Transform();
        auto* r3 = new Transform();
        r0->local_position = {1.0f, 2.0f, 3.0f};
        r1->local_position = {4.0f, 5.0f, 6.0f};
        r1->set_parent(r0, false);  // unit scale + identity rot parent
        r2->local_position = {1.0f, 0.0f, 0.0f};
        r2->local_scale = {2.0f, 2.0f, 2.0f};
        r2->set_local_rotation({0.0f, 0.0f, std::sqrt(0.5f), std::sqrt(0.5f)});  // +90 deg Z
        r2->set_parent(r1, false);
        r3->local_position = {1.0f, 0.0f, 0.0f};
        r3->set_parent(r2, false);
        const Vector3 p3 = r3->position();
        const Quaternion q3 = r3->rotation();
        // r3 in r2: (1,0,0) * scale 2 -> (2,0,0) rotated +90Z -> (0,2,0) + r2(1,0,0) + r1(4,5,6) + r0(1,2,3) = (6,9,9)
        expect(approx(p3.x, 6.0f) && approx(p3.y, 9.0f) && approx(p3.z, 9.0f) &&
                   approx(q3.z, std::sqrt(0.5f)) && approx(q3.w, std::sqrt(0.5f)),
               "Transform::ensure_world_pose_slow() unit-scale and identity-rotation fast paths match full composition");
        retire_object(r3);
        retire_object(r2);
        retire_object(r1);
        retire_object(r0);
        flush_graveyard();
    }

    std::printf("object: %d passed, %d failed\n", g_passed, g_failed);
    if (g_failed) std::_Exit(1);  // exit cleanly even if a detached deadlocked thread exists (e.g. on f8841cd)
    return 0;
}
