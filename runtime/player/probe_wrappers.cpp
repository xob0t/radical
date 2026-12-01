// The wrappers probe (scripting/managed.cpp, "Wrappers"), against the game's own libil2cpp and collector, from
// radical#38's review:
// - a wrapper held only by its slot in the keep-alive table survives incremental marking, with slots written in the
//   middle of a mark (new binds and rebinds);
// - threads returning or binding the same objects at once make one wrapper, one slot and at most one GC handle each;
// - a rebind replaces the slot's wrapper and frees the handle returned for the old one;
// - destroying a native object releases its slot and handle, clears its wrapper's m_CachedPtr, and leaves the wrapper
//   to the collector; the next bind takes the slot again;
// - with the table full, a native object holds its wrapper with a strong handle, returns that same handle, and gives
//   it back when destroyed.
// Collectability is checked through weak handles. Boehm scans stacks conservatively, so a stale stack word can keep a
// wrapper alive: those checks want most of a batch collected, not all of it.
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "core/object.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::player {

void probe_check(bool ok, const std::string& line);
void probe_info(const std::string& line);

namespace {

constexpr int kBatch = 200;
constexpr int kThreads = 4;

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

Il2CppClass* g_class = nullptr;  // the wrappers' class: UnityEngine.Mesh

// Native objects with no wrapper yet; their wrappers will be g_class.
std::vector<Object*> make_natives(int n) {
    std::vector<Object*> v;
    for (int i = 0; i < n; i++) {
        auto* p = new Placeholder();
        p->managed_class = g_class;
        v.push_back(p);
    }
    return v;
}

void destroy(std::vector<Object*>& v) {
    for (Object* o : v) delete o;
    v.clear();
}

void* weak(Il2CppObject* o) { return il2cpp::il2cpp_gchandle_new_weakref(o, false); }
Il2CppObject* target(void* h) { return il2cpp::il2cpp_gchandle_get_target(h); }

void free_all(std::vector<void*>& handles) {
    for (void* h : handles) il2cpp::il2cpp_gchandle_free(h);
    handles.clear();
}

// Each in a function of its own, so the wrappers' addresses don't stay in this frame's stack slots.
__attribute__((noinline)) std::vector<void*> bind_new(const std::vector<Object*>& natives) {
    std::vector<void*> w;
    for (Object* o : natives) w.push_back(weak(managed::wrapper_of(o)));
    return w;
}

__attribute__((noinline)) std::vector<void*> rebind_new(const std::vector<Object*>& natives) {
    std::vector<void*> w;
    for (Object* o : natives) {
        Il2CppObject* fresh = il2cpp::il2cpp_object_new(g_class);
        managed::bind_wrapper(o, fresh);
        w.push_back(weak(fresh));
    }
    return w;
}

__attribute__((noinline)) void return_all(const std::vector<Object*>& natives) {
    for (Object* o : natives) managed::return_object(o);
}

// Clears whatever a callee left in the stack below this frame, so the conservative scan doesn't find it.
__attribute__((noinline)) void scrub_stack() {
    volatile char pad[16384];
    for (size_t i = 0; i < sizeof pad; i++) pad[i] = 0;
}

void full_collect() {
    scrub_stack();
    il2cpp::il2cpp_gc_collect(1);
    il2cpp::il2cpp_gc_collect(1);
}

// Live objects enough that marking them outlasts the collector's clock tick: on Windows Boehm reads the time with
// GetTickCount (about 16 ms a tick), so a smaller heap finishes its mark in the first stop whatever the time slice.
// Returns a strong handle to an object[] of boxed ints.
__attribute__((noinline)) void* make_ballast(int n) {
    static Il2CppClass* object_class = managed::find_class("System", "Object");
    static Il2CppClass* int_class = managed::find_class("System", "Int32");
    Il2CppArray* arr = il2cpp::il2cpp_array_new(object_class, uintptr_t(n));
    auto** items = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (int i = 0; i < n; i++) managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &items[i],
                                                   il2cpp::il2cpp_value_box(int_class, &i));
    return il2cpp::il2cpp_gchandle_new(reinterpret_cast<Il2CppObject*>(arr), false);
}

int collected(const std::vector<void*>& weaks) {
    int n = 0;
    for (void* h : weaks) n += target(h) == nullptr;
    return n;
}

// Wrappers bound to natives, each still the one a weak handle saw, and pointing back at its native.
int still_bound(const std::vector<Object*>& natives, const std::vector<void*>& weaks) {
    int n = 0;
    for (size_t i = 0; i < natives.size(); i++) {
        Il2CppObject* w = target(weaks[i]);
        n += w && managed::bound_wrapper(natives[i]) == w &&
             managed::cached_ptr(w) == reinterpret_cast<intptr_t>(natives[i]) &&
             il2cpp::il2cpp_object_get_class(w) == g_class;
    }
    return n;
}

// 1. Wrappers held by their slots alone, through an incremental collection with slots written in its middle.
void incremental_survival() {
    const bool incremental = il2cpp::il2cpp_gc_is_incremental && il2cpp::il2cpp_gc_is_incremental();
    probe_info(fmt("wrappers: the GC is %s", incremental ? "incremental" : "not incremental (collections run whole)"));
    std::vector<Object*> kept = make_natives(kBatch);      // bound before the collection, left as they are
    std::vector<Object*> rebound = make_natives(kBatch);   // bound before, rebound to new wrappers during it
    std::vector<Object*> late = make_natives(kBatch);      // bound during it
    std::vector<void*> wk = bind_new(kept);
    std::vector<void*> wr_old = bind_new(rebound);
    full_collect();
    probe_check(still_bound(kept, wk) == kBatch, fmt("wrappers: %d of %d wrappers held only by their slots survive a "
                                                     "full collection", still_bound(kept, wk), kBatch));

    // A time slice of 1 us and ballast to mark, so the mark spans many steps and the writes below land in the middle
    // of it. The ballast grows until a started collection is still in progress after its first steps.
    int steps = 0, mid_steps = 0, ballast_n = 0;
    bool in_progress = false;
    std::vector<void*> ballast;
    const bool can_step = incremental && il2cpp::il2cpp_gc_start_incremental_collection &&
                          il2cpp::il2cpp_gc_set_max_time_slice_ns && il2cpp::il2cpp_gc_get_max_time_slice_ns;
    const int64_t slice_ns = can_step ? il2cpp::il2cpp_gc_get_max_time_slice_ns() : 0;
    if (can_step) {
        il2cpp::il2cpp_gc_set_max_time_slice_ns(1000);
        for (int round = 0; !in_progress && round < 8; round++) {
            // Each round finishes what the last started, then starts one with more to mark.
            while (il2cpp::il2cpp_gc_collect_a_little() != 0) {}
            ballast.push_back(make_ballast(500000));
            ballast_n += 500000;
            il2cpp::il2cpp_gc_start_incremental_collection();
            in_progress = il2cpp::il2cpp_gc_collect_a_little() != 0;
            for (steps = 1; in_progress && steps < 3; steps++) in_progress = il2cpp::il2cpp_gc_collect_a_little() != 0;
        }
    }
    if (incremental)
        probe_check(in_progress, fmt("wrappers: an incremental collection is in progress after %d steps (ballast %d "
                                     "objects)", steps, ballast_n));
    std::vector<void*> wr = rebind_new(rebound);
    std::vector<void*> wl = bind_new(late);
    if (in_progress) {
        scrub_stack();
        while (il2cpp::il2cpp_gc_collect_a_little() != 0 && mid_steps < 1000000) mid_steps++;
        probe_check(mid_steps < 1000000, fmt("wrappers: the collection finished in %d more steps", mid_steps));
    }
    // A second whole cycle: one marking that started before the writes could keep their objects by luck; the next
    // starts after them.
    if (in_progress) {
        il2cpp::il2cpp_gc_start_incremental_collection();
        scrub_stack();
        for (int i = 0; il2cpp::il2cpp_gc_collect_a_little() != 0 && i < 1000000; i++) {}
    }
    if (can_step) il2cpp::il2cpp_gc_set_max_time_slice_ns(slice_ns);
    free_all(ballast);
    full_collect();
    probe_check(still_bound(kept, wk) == kBatch,
                fmt("wrappers: through %s, %d of %d slot-held wrappers bound before it survive",
                    in_progress ? "an incremental collection" : "the collections", still_bound(kept, wk), kBatch));
    probe_check(still_bound(rebound, wr) == kBatch,
                fmt("wrappers: %d of %d wrappers rebound in the middle of the mark survive, bound", still_bound(rebound, wr),
                    kBatch));
    probe_check(still_bound(late, wl) == kBatch,
                fmt("wrappers: %d of %d wrappers first bound in the middle of the mark survive, bound",
                    still_bound(late, wl), kBatch));
    const int gone = collected(wr_old);
    probe_check(gone >= kBatch / 2, fmt("wrappers: %d of %d wrappers replaced by a rebind are collected", gone, kBatch));
    free_all(wk);
    free_all(wr_old);
    free_all(wr);
    free_all(wl);
    destroy(kept);
    destroy(rebound);
    destroy(late);
}

// 2. Threads returning, or binding, the same objects at once.
void concurrent() {
    if (!il2cpp::il2cpp_thread_attach || !il2cpp::il2cpp_thread_detach) {
        probe_check(false, "wrappers: il2cpp_thread_attach and _detach are exported");
        return;
    }
    // Returns: each thread returns every object, half of them first asking for its wrapper.
    {
        std::vector<Object*> natives = make_natives(kBatch);
        const managed::WrapperCounts before = managed::wrapper_counts();
        std::vector<std::vector<intptr_t>> got(kThreads, std::vector<intptr_t>(kBatch));
        std::atomic<int> ready{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; t++) {
            threads.emplace_back([&, t] {
                Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
                ready.fetch_add(1);
                while (ready.load() < kThreads) {}
                for (int i = 0; i < kBatch; i++) {
                    const int k = (t & 1) ? kBatch - 1 - i : i;
                    if ((t + k) & 1) managed::wrapper_of(natives[size_t(k)]);
                    got[size_t(t)][size_t(k)] = managed::return_object(natives[size_t(k)]);
                }
                il2cpp::il2cpp_thread_detach(th);
            });
        }
        for (std::thread& th : threads) th.join();
        const managed::WrapperCounts after = managed::wrapper_counts();
        int same = 0;
        for (int i = 0; i < kBatch; i++) {
            bool ok = got[0][size_t(i)] != 0;
            for (int t = 1; t < kThreads; t++) ok = ok && got[size_t(t)][size_t(i)] == got[0][size_t(i)];
            Il2CppObject* w = ok ? target(reinterpret_cast<void*>(got[0][size_t(i)])) : nullptr;
            ok = ok && w && w == managed::bound_wrapper(natives[size_t(i)]) &&
                 managed::cached_ptr(w) == reinterpret_cast<intptr_t>(natives[size_t(i)]);
            same += ok;
        }
        probe_check(same == kBatch, fmt("wrappers: %d threads returning the same %d objects at once: %d got one handle "
                                        "each, to the bound wrapper", kThreads, kBatch, same));
        probe_check(after.wrappers_made - before.wrappers_made == kBatch && after.kept - before.kept == kBatch &&
                        after.handles_made - before.handles_made == kBatch && after.handles - before.handles == kBatch,
                    fmt("wrappers: ... and made %llu wrappers, %u slots, %llu handles (%u alive) for %d objects",
                        (unsigned long long)(after.wrappers_made - before.wrappers_made), after.kept - before.kept,
                        (unsigned long long)(after.handles_made - before.handles_made), after.handles - before.handles,
                        kBatch));
        destroy(natives);
        const managed::WrapperCounts gone = managed::wrapper_counts();
        probe_check(gone.kept == before.kept && gone.handles == before.handles &&
                        gone.retained_handles == before.retained_handles,
                    fmt("wrappers: ... and destroying them gives back every slot and handle (%u, %u over)",
                        gone.kept - before.kept, gone.handles - before.handles));
    }
    // Binds: each thread binds a wrapper of its own to every object.
    {
        std::vector<Object*> natives = make_natives(kBatch);
        const managed::WrapperCounts before = managed::wrapper_counts();
        std::atomic<int> ready{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; t++) {
            threads.emplace_back([&, t] {
                Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
                ready.fetch_add(1);
                while (ready.load() < kThreads) {}
                for (int i = 0; i < kBatch; i++) {
                    const int k = (t & 1) ? kBatch - 1 - i : i;
                    managed::bind_wrapper(natives[size_t(k)], il2cpp::il2cpp_object_new(g_class));
                }
                il2cpp::il2cpp_thread_detach(th);
            });
        }
        for (std::thread& th : threads) th.join();
        const managed::WrapperCounts after = managed::wrapper_counts();
        int bound = 0;
        for (Object* o : natives) {
            Il2CppObject* w = managed::bound_wrapper(o);
            bound += w && managed::cached_ptr(w) == reinterpret_cast<intptr_t>(o) && o->wrapper_slot.load() != 0;
        }
        probe_check(bound == kBatch && after.kept - before.kept == kBatch && after.handles == before.handles,
                    fmt("wrappers: %d threads binding the same %d objects at once: %d bound, %u slots taken, %u "
                        "handles", kThreads, kBatch, bound, after.kept - before.kept, after.handles - before.handles));
        destroy(natives);
        const managed::WrapperCounts gone = managed::wrapper_counts();
        probe_check(gone.kept == before.kept, fmt("wrappers: ... and destroying them gives back every slot (%u over)",
                                                  gone.kept - before.kept));
    }
}

// 3. A rebind of returned objects: clears replaced wrappers' m_CachedPtr and retains old handles until ~Object.
void rebind() {
    std::vector<Object*> natives = make_natives(kBatch);
    return_all(natives);
    std::vector<uint32_t> slots;
    std::vector<intptr_t> old_handles;
    for (Object* o : natives) {
        slots.push_back(o->wrapper_slot.load());
        old_handles.push_back(reinterpret_cast<intptr_t>(o->wrapper_handle.load()));
    }
    std::vector<void*> w_old;
    for (Object* o : natives) w_old.push_back(weak(managed::bound_wrapper(o)));
    const managed::WrapperCounts before = managed::wrapper_counts();
    std::vector<void*> w_new = rebind_new(natives);
    const managed::WrapperCounts mid = managed::wrapper_counts();
    int same_slot = 0, unreturned = 0, old_cleared = 0, old_handles_still_valid = 0;
    for (size_t i = 0; i < natives.size(); i++) {
        same_slot += natives[i]->wrapper_slot.load() == slots[i] && slots[i] != 0;
        unreturned += natives[i]->wrapper_handle.load() == nullptr;
        Il2CppObject* ow = target(w_old[i]);
        old_cleared += ow && managed::cached_ptr(ow) == 0;
        old_handles_still_valid += ow && target(reinterpret_cast<void*>(old_handles[i])) == ow;
    }
    probe_check(same_slot == kBatch && unreturned == kBatch && mid.kept == before.kept &&
                    before.handles - mid.handles == kBatch && mid.retained_handles - before.retained_handles == kBatch,
                fmt("wrappers: rebinding %d returned objects keeps their slots (%d) and retains the handles returned "
                    "for the old wrappers (%d; %u retained)", kBatch, same_slot, unreturned,
                    mid.retained_handles - before.retained_handles));
    probe_check(old_cleared == kBatch,
                fmt("wrappers: ... clears the replaced wrappers' m_CachedPtr (%d of %d)", old_cleared, kBatch));
    probe_check(old_handles_still_valid == kBatch,
                fmt("wrappers: ... keeps old handles valid for the native objects' lifetime (%d of %d)",
                    old_handles_still_valid, kBatch));
    int fresh = 0;
    for (size_t i = 0; i < natives.size(); i++) {
        const intptr_t h = managed::return_object(natives[i]);
        fresh += h && target(reinterpret_cast<void*>(h)) == target(w_new[i]);
    }
    probe_check(fresh == kBatch, fmt("wrappers: ... and returning them again gives handles to the new wrappers (%d)",
                                     fresh));
    full_collect();
    probe_check(still_bound(natives, w_new) == kBatch,
                fmt("wrappers: ... which stay bound (%d)", still_bound(natives, w_new)));
    // Old handles stay valid even after new handles are allocated and GC runs.
    int still_valid_after_gc = 0;
    for (size_t i = 0; i < natives.size(); i++)
        still_valid_after_gc += target(reinterpret_cast<void*>(old_handles[i])) == target(w_old[i]);
    probe_check(still_valid_after_gc == kBatch,
                fmt("wrappers: ... old handles still resolve to original wrappers after GC and new returns (%d of %d)",
                    still_valid_after_gc, kBatch));
    destroy(natives);
    const managed::WrapperCounts after_destroy = managed::wrapper_counts();
    probe_check(after_destroy.retained_handles == before.retained_handles &&
                    after_destroy.handles == before.handles - kBatch,
                fmt("wrappers: ... destroying natives frees both current and retained handles (%u retained left)",
                    after_destroy.retained_handles));
    full_collect();
    const int gone = collected(w_old);
    probe_check(gone >= kBatch / 2, fmt("wrappers: ... and after destruction the old wrappers are collected (%d of %d)",
                                        gone, kBatch));
    free_all(w_old);
    free_all(w_new);
}

// 4. Destroying bound objects.
void destruction() {
    const managed::WrapperCounts before = managed::wrapper_counts();
    std::vector<Object*> natives = make_natives(kBatch);
    std::vector<void*> w = bind_new(natives);
    std::vector<Object*> half(natives.begin(), natives.begin() + kBatch / 2);
    return_all(half);
    const managed::WrapperCounts bound = managed::wrapper_counts();
    probe_check(bound.kept - before.kept == kBatch && bound.handles - before.handles == kBatch / 2,
                fmt("wrappers: %d objects bound (%u slots), %d of them returned (%u handles)", kBatch,
                    bound.kept - before.kept, kBatch / 2, bound.handles - before.handles));
    destroy(natives);
    const managed::WrapperCounts after = managed::wrapper_counts();
    probe_check(after.kept == before.kept && after.handles == before.handles &&
                    after.retained_handles == before.retained_handles,
                fmt("wrappers: destroying them gives back every slot and frees every handle (%u, %u over)",
                    after.kept - before.kept, after.handles - before.handles));
    int cleared = 0;
    for (void* h : w) {
        Il2CppObject* o = target(h);
        cleared += o && managed::cached_ptr(o) == 0;
    }
    probe_check(cleared == kBatch, fmt("wrappers: ... and clears their wrappers' m_CachedPtr (%d of %d), as Unity does",
                                       cleared, kBatch));
    full_collect();
    const int gone = collected(w);
    probe_check(gone >= kBatch / 2, fmt("wrappers: ... and their wrappers are collected (%d of %d)", gone, kBatch));
    free_all(w);
    // The released slots are taken again before the table grows.
    std::vector<Object*> again = make_natives(kBatch);
    std::vector<void*> w2 = bind_new(again);
    const managed::WrapperCounts reused = managed::wrapper_counts();
    probe_check(reused.slots == after.slots && reused.kept - after.kept == kBatch,
                fmt("wrappers: %d new objects take released slots (the table grew by %u)", kBatch,
                    reused.slots - after.slots));
    free_all(w2);
    destroy(again);
}

// 5. The table full: handles hold the wrappers.
void table_full() {
    const managed::WrapperCounts before = managed::wrapper_counts();
    managed::set_wrapper_table_limit(before.kept);
    std::vector<Object*> natives = make_natives(kBatch);
    std::vector<void*> w = bind_new(natives);
    const managed::WrapperCounts full = managed::wrapper_counts();
    int no_slot = 0;
    for (Object* o : natives) no_slot += o->wrapper_slot.load() == 0 && o->wrapper_handle.load() != nullptr;
    probe_check(no_slot == kBatch && full.kept == before.kept && full.table_full - before.table_full == kBatch &&
                    full.handles - before.handles == kBatch,
                fmt("wrappers: with the table full, %d objects hold their wrappers with handles (%d; %u counted full)",
                    kBatch, no_slot, full.table_full - before.table_full));
    int same = 0;
    for (Object* o : natives) {
        void* h = o->wrapper_handle.load();
        same += reinterpret_cast<void*>(managed::return_object(o)) == h;
    }
    const managed::WrapperCounts returned = managed::wrapper_counts();
    probe_check(same == kBatch && returned.handles_made == full.handles_made,
                fmt("wrappers: ... and return those handles, making none (%d; %llu made)", same,
                    (unsigned long long)(returned.handles_made - full.handles_made)));
    full_collect();
    probe_check(still_bound(natives, w) == kBatch,
                fmt("wrappers: ... which keep the wrappers through a collection (%d)", still_bound(natives, w)));
    // A rebind while full: the old wrapper's handle is retained until ~Object, its m_CachedPtr cleared, the new one's handle comes.
    std::vector<Object*> one(natives.begin(), natives.begin() + 1);
    std::vector<void*> w1 = rebind_new(one);
    const managed::WrapperCounts rebound = managed::wrapper_counts();
    Il2CppObject* old_one = target(w[0]);
    probe_check(rebound.handles == returned.handles && rebound.table_full == returned.table_full &&
                    rebound.retained_handles == returned.retained_handles + 1 &&
                    target(one[0]->wrapper_handle.load()) == target(w1[0]) && old_one && managed::cached_ptr(old_one) == 0,
                "wrappers: ... a rebind while full swaps the handle, retains the old one until ~Object, and clears old m_CachedPtr");
    free_all(w1);
    destroy(natives);
    const managed::WrapperCounts after = managed::wrapper_counts();
    probe_check(after.handles == before.handles && after.table_full == before.table_full &&
                    after.retained_handles == before.retained_handles,
                fmt("wrappers: ... and destroying them frees every handle (%u over; %u counted full)",
                    after.handles - before.handles, after.table_full - before.table_full));
    full_collect();
    const int gone = collected(w);
    probe_check(gone >= kBatch / 2, fmt("wrappers: ... and the wrappers are collected (%d of %d)", gone, kBatch));
    free_all(w);
    managed::set_wrapper_table_limit(UINT32_MAX);
}

// 6. Lock-safety and null checks:
// - wrapper_of() null-checks il2cpp_object_new;
// - g_bind_mutex is not held across il2cpp_gc_alloc_fixed, il2cpp_gchandle_new or il2cpp_gchandle_free;
// - concurrent lock-free return_object()/bound_wrapper() while another thread rebinds never sees a freed handle.
namespace lock_hook {
il2cpp::il2cpp_gc_alloc_fixed_fn real_alloc_fixed = nullptr;
il2cpp::il2cpp_gchandle_new_fn real_gchandle_new = nullptr;
il2cpp::il2cpp_gchandle_free_fn real_gchandle_free = nullptr;
il2cpp::il2cpp_gchandle_get_target_fn real_gchandle_get_target = nullptr;
il2cpp::il2cpp_object_new_fn real_object_new = nullptr;
std::atomic<int> alloc_calls{0}, alloc_unlocked{0};
std::atomic<int> new_calls{0}, new_unlocked{0};
std::atomic<int> free_calls{0}, free_unlocked{0};
std::atomic<int> get_target_calls{0};

bool bind_mutex_is_unlocked() {
    std::atomic<bool> done{false};
    std::thread probe([&] {
        (void)managed::wrapper_counts();
        done.store(true);
    });
    for (int i = 0; i < 200 && !done.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (done.load()) {
        probe.join();
        return true;
    }
    probe.detach();  // old code deadlocked on g_bind_mutex
    return false;
}

void* hooked_alloc_fixed(size_t size) {
    alloc_calls.fetch_add(1);
    if (bind_mutex_is_unlocked()) alloc_unlocked.fetch_add(1);
    return real_alloc_fixed(size);
}
Il2CppGCHandle hooked_gchandle_new(Il2CppObject* obj, bool pinned) {
    new_calls.fetch_add(1);
    if (bind_mutex_is_unlocked()) new_unlocked.fetch_add(1);
    return real_gchandle_new(obj, pinned);
}
void hooked_gchandle_free(Il2CppGCHandle h) {
    free_calls.fetch_add(1);
    if (bind_mutex_is_unlocked()) free_unlocked.fetch_add(1);
    real_gchandle_free(h);
}
Il2CppObject* hooked_gchandle_get_target(Il2CppGCHandle h) {
    get_target_calls.fetch_add(1);
    return real_gchandle_get_target(h);
}
Il2CppObject* null_object_new(const Il2CppClass*) { return nullptr; }
}  // namespace lock_hook

void lock_and_null_safety() {
    // 6a. wrapper_of() handles null from il2cpp_object_new cleanly.
    {
        auto* p = new Placeholder();
        p->managed_class = g_class;
        lock_hook::real_object_new = il2cpp::il2cpp_object_new;
        il2cpp::il2cpp_object_new = lock_hook::null_object_new;
        Il2CppObject* r = managed::wrapper_of(p);
        il2cpp::il2cpp_object_new = lock_hook::real_object_new;
        probe_check(r == nullptr && p->wrapper_slot.load() == 0 && p->wrapper_handle.load() == nullptr,
                    "wrappers: wrapper_of() returns null cleanly when il2cpp_object_new returns null");
        delete p;
    }
    // 6b. g_bind_mutex is not held across il2cpp_gc_alloc_fixed, il2cpp_gchandle_new or il2cpp_gchandle_free.
    {
        lock_hook::alloc_calls = lock_hook::alloc_unlocked = 0;
        lock_hook::new_calls = lock_hook::new_unlocked = 0;
        lock_hook::free_calls = lock_hook::free_unlocked = 0;
        lock_hook::real_alloc_fixed = il2cpp::il2cpp_gc_alloc_fixed;
        lock_hook::real_gchandle_new = il2cpp::il2cpp_gchandle_new;
        lock_hook::real_gchandle_free = il2cpp::il2cpp_gchandle_free;
        il2cpp::il2cpp_gc_alloc_fixed = lock_hook::hooked_alloc_fixed;
        il2cpp::il2cpp_gchandle_new = lock_hook::hooked_gchandle_new;
        il2cpp::il2cpp_gchandle_free = lock_hook::hooked_gchandle_free;
        // Consume any existing free slots plus > 503 more so at least one brand-new chunk must be allocated.
        const managed::WrapperCounts cur = managed::wrapper_counts();
        const int need = int(cur.slots - cur.kept) + 600;
        std::vector<Object*> chunk_objs = make_natives(need);
        for (Object* o : chunk_objs) managed::wrapper_of(o);
        managed::return_object(chunk_objs[0]);
        destroy(chunk_objs);
        il2cpp::il2cpp_gc_alloc_fixed = lock_hook::real_alloc_fixed;
        il2cpp::il2cpp_gchandle_new = lock_hook::real_gchandle_new;
        il2cpp::il2cpp_gchandle_free = lock_hook::real_gchandle_free;
        probe_check(lock_hook::alloc_calls.load() > 0 && lock_hook::alloc_unlocked.load() == lock_hook::alloc_calls.load(),
                    fmt("wrappers: il2cpp_gc_alloc_fixed ran outside g_bind_mutex (%d/%d unlocked)",
                        lock_hook::alloc_unlocked.load(), lock_hook::alloc_calls.load()));
        probe_check(lock_hook::new_calls.load() > 0 && lock_hook::new_unlocked.load() == lock_hook::new_calls.load(),
                    fmt("wrappers: il2cpp_gchandle_new ran outside g_bind_mutex (%d/%d unlocked)",
                        lock_hook::new_unlocked.load(), lock_hook::new_calls.load()));
        probe_check(lock_hook::free_calls.load() > 0 && lock_hook::free_unlocked.load() == lock_hook::free_calls.load(),
                    fmt("wrappers: il2cpp_gchandle_free ran outside g_bind_mutex (%d/%d unlocked)",
                        lock_hook::free_unlocked.load(), lock_hook::free_calls.load()));
    }
    // 6c. Concurrent return_object()/bound_wrapper() vs bind_wrapper() rebinds (handles retired, not freed live).
    if (il2cpp::il2cpp_thread_attach && il2cpp::il2cpp_thread_detach) {
        std::vector<Object*> natives = make_natives(16);
        return_all(natives);
        std::atomic<bool> stop{false};
        std::atomic<int> bad_handles{0}, bad_wrappers{0}, reads{0};
        std::vector<std::thread> readers, writers;
        for (int r = 0; r < 2; r++) {
            readers.emplace_back([&] {
                Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
                while (!stop.load(std::memory_order_relaxed)) {
                    for (Object* o : natives) {
                        intptr_t h = managed::return_object(o);
                        if (!h) {
                            bad_handles.fetch_add(1);
                        } else {
                            Il2CppObject* w = target(reinterpret_cast<void*>(h));
                            if (!w || il2cpp::il2cpp_object_get_class(w) != g_class) bad_handles.fetch_add(1);
                        }
                        Il2CppObject* bw = managed::bound_wrapper(o);
                        if (!bw || il2cpp::il2cpp_object_get_class(bw) != g_class) bad_wrappers.fetch_add(1);
                        reads.fetch_add(1);
                    }
                }
                il2cpp::il2cpp_thread_detach(th);
            });
        }
        for (int w = 0; w < 2; w++) {
            writers.emplace_back([&] {
                Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
                for (int round = 0; round < 50; round++) {
                    for (Object* o : natives) managed::bind_wrapper(o, il2cpp::il2cpp_object_new(g_class));
                }
                il2cpp::il2cpp_thread_detach(th);
            });
        }
        for (std::thread& th : writers) th.join();
        stop.store(true);
        for (std::thread& th : readers) th.join();
        probe_check(bad_handles.load() == 0 && bad_wrappers.load() == 0 && reads.load() > 0,
                    fmt("wrappers: concurrent return_object/bound_wrapper vs rebinds: %d reads, %d bad handles, %d bad wrappers",
                        reads.load(), bad_handles.load(), bad_wrappers.load()));
        destroy(natives);

        // Table-full concurrent bound_wrapper() vs bind_wrapper() rebinds: bound_wrapper() must never see nullptr.
        const managed::WrapperCounts before_full = managed::wrapper_counts();
        managed::set_wrapper_table_limit(before_full.kept);
        std::vector<Object*> full_natives = make_natives(8);
        for (Object* o : full_natives) managed::wrapper_of(o);
        std::atomic<bool> stop_full{false};
        std::atomic<int> bad_full_wrappers{0}, full_reads{0};
        std::vector<std::thread> full_readers, full_writers;
        for (int r = 0; r < 2; r++) {
            full_readers.emplace_back([&] {
                Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
                while (!stop_full.load(std::memory_order_relaxed)) {
                    for (Object* o : full_natives) {
                        Il2CppObject* bw = managed::bound_wrapper(o);
                        if (!bw || il2cpp::il2cpp_object_get_class(bw) != g_class) bad_full_wrappers.fetch_add(1);
                        full_reads.fetch_add(1);
                    }
                }
                il2cpp::il2cpp_thread_detach(th);
            });
        }
        for (int w = 0; w < 2; w++) {
            full_writers.emplace_back([&] {
                Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
                for (int round = 0; round < 300; round++) {
                    for (Object* o : full_natives) managed::bind_wrapper(o, il2cpp::il2cpp_object_new(g_class));
                }
                il2cpp::il2cpp_thread_detach(th);
            });
        }
        for (std::thread& th : full_writers) th.join();
        stop_full.store(true);
        for (std::thread& th : full_readers) th.join();
        probe_check(bad_full_wrappers.load() == 0 && full_reads.load() > 0,
                    fmt("wrappers: table-full concurrent bound_wrapper vs rebinds: %d reads, %d bad wrappers",
                        full_reads.load(), bad_full_wrappers.load()));
        destroy(full_natives);
        managed::set_wrapper_table_limit(UINT32_MAX);
    }
    // 6d. Paused handle reader vs main-thread rebind + unrelated handle allocation:
    // a handle value returned by return_object() must never resolve to null or to a different object.
    if (il2cpp::il2cpp_thread_attach && il2cpp::il2cpp_thread_detach) {
        Il2CppClass* other_class = managed::find_class("UnityEngine", "Camera");
        auto* obj = new Placeholder();
        obj->managed_class = g_class;
        Il2CppObject* w_old = managed::wrapper_of(obj);
        auto* other = new Placeholder();
        other->managed_class = other_class ? other_class : g_class;
        Il2CppObject* w_other = managed::wrapper_of(other);

        std::atomic<bool> reader_paused{false}, main_done{false};
        std::atomic<Il2CppObject*> unmarshalled{nullptr};
        std::thread reader([&] {
            Il2CppThread* th = il2cpp::il2cpp_thread_attach(il2cpp::il2cpp_domain_get());
            const intptr_t h = managed::return_object(obj);
            reader_paused.store(true, std::memory_order_release);
            while (!main_done.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            unmarshalled.store(h ? target(reinterpret_cast<void*>(h)) : nullptr, std::memory_order_release);
            il2cpp::il2cpp_thread_detach(th);
        });
        while (!reader_paused.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));

        // Main thread rebinds obj to a new wrapper and returns an unrelated object so any freed
        // GCHandle slot would be immediately reused for w_other.
        Il2CppObject* w_new = il2cpp::il2cpp_object_new(g_class);
        managed::bind_wrapper(obj, w_new);
        const intptr_t h_other = managed::return_object(other);
        (void)h_other;
        main_done.store(true, std::memory_order_release);
        reader.join();

        Il2CppObject* got = unmarshalled.load(std::memory_order_acquire);
        probe_check(got == w_old && got != nullptr && got != w_other,
                    fmt("wrappers: paused reader unmarshals original wrapper after rebind + unrelated return (got=%p old=%p other=%p)",
                        (void*)got, (void*)w_old, (void*)w_other));
        delete obj;
        delete other;
    }
    // 6e. bound_wrapper() in table-full mode reads g_full_wrappers under g_bind_mutex instead of calling
    // il2cpp_gchandle_get_target() lock-free.
    {
        const managed::WrapperCounts before = managed::wrapper_counts();
        managed::set_wrapper_table_limit(before.kept);
        auto* p = new Placeholder();
        p->managed_class = g_class;
        Il2CppObject* w = managed::wrapper_of(p);
        lock_hook::get_target_calls.store(0);
        lock_hook::real_gchandle_get_target = il2cpp::il2cpp_gchandle_get_target;
        il2cpp::il2cpp_gchandle_get_target = lock_hook::hooked_gchandle_get_target;
        Il2CppObject* got = managed::bound_wrapper(p);
        il2cpp::il2cpp_gchandle_get_target = lock_hook::real_gchandle_get_target;
        probe_check(got == w && lock_hook::get_target_calls.load() == 0,
                    fmt("wrappers: bound_wrapper() in table-full mode does not call il2cpp_gchandle_get_target (%d calls)",
                        lock_hook::get_target_calls.load()));
        delete p;
        managed::set_wrapper_table_limit(UINT32_MAX);
    }
}

}  // namespace

void probe_wrappers() {
    g_class = managed::find_class("UnityEngine", "Mesh");
    if (!g_class || !il2cpp::il2cpp_gc_collect) {
        probe_check(false, "wrappers: UnityEngine.Mesh and il2cpp_gc_collect are there");
        return;
    }
    incremental_survival();
    concurrent();
    rebind();
    destruction();
    table_full();
    lock_and_null_safety();
}

}  // namespace radical::player
