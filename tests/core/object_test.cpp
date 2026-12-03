// Unit tests for Object registry exception safety and ObjectSnapshot thread/move invariants:
// - all_objects() and objects_of_class_raw() do not leak g_active_snapshots on bad_alloc;
// - Object::register_object() does not corrupt g_live_count or tables on bad_alloc;
// - ObjectSnapshot is non-movable;
// - two threads each holding an ObjectSnapshot and each destroying an Object do not AB-BA deadlock.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <thread>
#include <type_traits>

#include "assets/asset_objects.h"
#include "core/object.h"
#include "core/profile.h"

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

    // 10. Animator state lookup, override clip resolution, and time advance.
    {
        auto* clip_orig = new AnimationClip();
        clip_orig->length = 0.5f;
        auto* clip_over = new AnimationClip();
        clip_over->length = 2.0f;

        auto* base_ctrl = new RuntimeAnimatorController(ClassID::AnimatorController);
        base_ctrl->clips.push_back(clip_orig);
        RuntimeAnimatorController::Layer layer;
        RuntimeAnimatorController::State st;
        st.name_hash = 0x12345678u;
        st.clip_index = 0;
        st.speed = 1.0f;
        layer.states.push_back(st);
        base_ctrl->layers.push_back(layer);

        auto* over_ctrl = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
        over_ctrl->base_controller = base_ctrl;
        over_ctrl->overrides.push_back({clip_orig, clip_over});

        auto* anim = new Animator();
        anim->controller = over_ctrl;
        anim->play(int32_t(0x12345678u), 0, 0.0f);
        anim->advance(0.5f, 0.5f);
        float nt = 0.0f;
        const auto* cur_st = anim->current_state(0, &nt);
        expect(anim->is_component() && cur_st != nullptr && anim->current_clip(0) == clip_over,
               "Animator resolves current state and AnimatorOverrideController clip");
        expect(nt > 0.24f && nt < 0.26f, "Animator::advance scales normalized_time by resolved clip length");

        delete anim;
        delete over_ctrl;
        delete base_ctrl;
        delete clip_over;
        delete clip_orig;
    }

    std::printf("object: %d passed, %d failed\n", g_passed, g_failed);
    if (g_failed) std::_Exit(1);  // exit cleanly even if a detached deadlocked thread exists (e.g. on f8841cd)
    return 0;
}
