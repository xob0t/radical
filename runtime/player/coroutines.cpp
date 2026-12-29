// Coroutines (StartCoroutine, the yield instructions, the per-phase ticks) and Invoke, moved verbatim out of
// player.cpp. The player loop calls tick_coroutines / tick_invokes at the points of the frame Unity runs them.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "player/active.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "core/mutex.h"

namespace radical::player {

int64_t g_coro_frame = -1;  // -1 during initial scene Awake/OnEnable, then 0, 1, 2, ... per frame

namespace {

// --- Coroutines & Invoke -----------------------------------------------------------------

// An enumerator class's MoveNext and Current, found by name once per class (a coroutine steps its enumerator every
// frame, and every FixedUpdate step while it waits for one: the name walks and labels were most of a step's cost).
// Each is found the first time it's needed, so a class's lookups happen at the same moments as without the cache.
// Pointer-stable in g_enumerator_methods so CoroutineFrame and CoroutineState can cache EnumeratorMethods* directly.
struct EnumeratorMethods {
    Il2CppClass* klass = nullptr;
    bool move_next_found = false, current_found = false;
    const MethodInfo* move_next = nullptr;
    const MethodInfo* current = nullptr;
    void* move_next_direct = nullptr;
    void* current_direct = nullptr;
    std::string move_next_what, current_what;  // the labels an exception is reported under
};
std::unordered_map<Il2CppClass*, EnumeratorMethods> g_enumerator_methods;

EnumeratorMethods* enumerator_methods_for(Il2CppClass* k) {
    if (!k) return nullptr;
    auto [it, inserted] = g_enumerator_methods.emplace(k, EnumeratorMethods{});
    if (inserted) it->second.klass = k;
    return &it->second;
}

struct CoroutineFrame {
    Il2CppObject* enumerator = nullptr;
    void* gc_handle = nullptr;
    EnumeratorMethods* methods = nullptr;
};

struct CoroutineState {
    intptr_t id = 0;
    int32_t owner_id = 0;
    std::string method_name;
    std::vector<CoroutineFrame> stack;
    Il2CppObject* yielded = nullptr;
    void* yielded_handle = nullptr;
    EnumeratorMethods* yielded_methods = nullptr;
    WaitKind wait_kind = WaitKind::NextFrame;
    double resume_at = 0.0;
    double due_time = 0.0;
    int64_t resume_frame = 0;
    intptr_t wait_coroutine_id = 0;
    uint64_t yield_seq = 0;
    bool done = false;
};

struct CoroTickEntry {
    CoroutineState* coroutine = nullptr;
    double due_time = 0.0;
    uint64_t yield_seq = 0;
};

intptr_t g_next_coro_id = 1;
uint64_t g_next_yield_seq = 1;
std::unordered_map<intptr_t, std::unique_ptr<CoroutineState>> g_coroutines_by_id;
// The map owns each state separately. Rehashing and appending leave pointers stable, and the
// outermost TickGuard defers erasure until all nested tick snapshots have finished using them.
std::vector<CoroutineState*> g_coroutine_order;
int g_coro_tick_depth = 0;
std::deque<std::vector<CoroTickEntry>> g_coro_snapshots;  // one scratch list per tick depth, reused (a deque: a nested
                                                          // tick adding one keeps the outer ticks' lists in place)

// Finalizers on IL2CPP's GC thread only enqueue released coroutine ids here; drained on the player thread.
platform::Mutex g_coro_release_mutex;
std::vector<intptr_t> g_released_coro_ids;
std::atomic<bool> g_has_released_coros{false};

CoroutineState* find_coroutine(intptr_t id) {
    auto it = g_coroutines_by_id.find(id);
    return it == g_coroutines_by_id.end() ? nullptr : it->second.get();
}

void drain_released_coroutines() {
    if (!g_has_released_coros.load(std::memory_order_relaxed)) return;
    std::lock_guard<platform::Mutex> lock(g_coro_release_mutex);
    // Completed coroutines are already freed on the player thread without relying on finalizers.
    g_released_coro_ids.clear();
    g_has_released_coros.store(false, std::memory_order_relaxed);
}

// Coroutines finished since the last prune: none, and there is nothing to prune (only finish_coroutine marks one done,
// and only a prune takes one out), so a tick or a stop that finished none skips the pass over every coroutine.
size_t g_coro_finished_unpruned = 0;

void prune_finished_coroutines() {
    if (g_coro_tick_depth > 0 || g_coro_finished_unpruned == 0) return;
    g_coro_finished_unpruned = 0;
    g_coroutine_order.erase(std::remove_if(g_coroutine_order.begin(), g_coroutine_order.end(),
                                           [](CoroutineState* c) {
                                               if (!c->done) return false;
                                               g_coroutines_by_id.erase(c->id);
                                               return true;
                                           }),
                            g_coroutine_order.end());
}

void free_coroutine_handles(CoroutineState* c) {
    for (auto& f : c->stack) {
        if (f.gc_handle) il2cpp::il2cpp_gchandle_free(f.gc_handle);
    }
    c->stack.clear();
    if (c->yielded_handle) {
        il2cpp::il2cpp_gchandle_free(c->yielded_handle);
        c->yielded_handle = nullptr;
    }
    c->yielded = nullptr;
    c->yielded_methods = nullptr;
}

void set_coroutine_yielded(CoroutineState* c, Il2CppObject* obj, EnumeratorMethods* em = nullptr) {
    if (c->yielded_handle) {
        il2cpp::il2cpp_gchandle_free(c->yielded_handle);
        c->yielded_handle = nullptr;
    }
    c->yielded = obj;
    c->yielded_methods = obj ? em : nullptr;
    if (obj) c->yielded_handle = il2cpp::il2cpp_gchandle_new(obj, false);
}

const MethodInfo* find_method_hier(Il2CppClass* klass, const char* name, uint32_t argc) {
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, name, int(argc))) return m;
    }
    return nullptr;
}

// Caller must hold managed::DispatchScope on the player thread.
bool call_enumerator_move_next(Il2CppObject* en, EnumeratorMethods* em = nullptr) {
    if (!en) return false;
    if (!em) em = enumerator_methods_for(il2cpp::il2cpp_object_get_class(en));
    if (!em) return false;
    if (!em->move_next_found) {
        em->move_next_found = true;
        em->move_next = find_method_hier(em->klass, "MoveNext", 0);
        if (!em->move_next) em->move_next = find_method_hier(em->klass, "System.Collections.IEnumerator.MoveNext", 0);
        if (em->move_next) {
            em->move_next_what = managed::class_full_name(em->klass) + ".MoveNext";
            if (il2cpp::radical_method_direct_bool0)
                em->move_next_direct = il2cpp::radical_method_direct_bool0(em->move_next);
        }
    }
    const MethodInfo* m = em->move_next;
    if (!m) return false;
    if (em->move_next_direct && il2cpp::radical_invoke_direct_bool0) [[likely]] {
        bool moved = false;
        Il2CppException* exc = il2cpp::radical_invoke_direct_bool0(em->move_next_direct, en, &moved);
        if (!exc) [[likely]] return moved;
        managed::log_invoke_exception(m, exc, em->move_next_what.c_str());
        return false;
    }
    Il2CppObject* res = nullptr;
    if (!managed::invoke(m, en, nullptr, em->move_next_what.c_str(), &res)) return false;
    if (il2cpp::radical_method_direct_bool0 && !em->move_next_direct)
        em->move_next_direct = il2cpp::radical_method_direct_bool0(m);
    if (!res) return false;
    return *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(res) + managed::object_header_size()) != 0;
}

// Caller must hold managed::DispatchScope on the player thread.
Il2CppObject* call_enumerator_current(Il2CppObject* en, EnumeratorMethods* em = nullptr) {
    if (!en) return nullptr;
    if (!em) em = enumerator_methods_for(il2cpp::il2cpp_object_get_class(en));
    if (!em) return nullptr;
    if (!em->current_found) {
        em->current_found = true;
        em->current = find_method_hier(em->klass, "System.Collections.IEnumerator.get_Current", 0);
        if (!em->current) em->current = find_method_hier(em->klass, "get_Current", 0);
        if (!em->current)
            em->current = find_method_hier(em->klass, "System.Collections.Generic.IEnumerator<System.Object>.get_Current", 0);
        if (em->current) {
            em->current_what = managed::class_full_name(em->klass) + ".get_Current";
            if (il2cpp::radical_method_direct_obj0)
                em->current_direct = il2cpp::radical_method_direct_obj0(em->current);
        }
    }
    const MethodInfo* m = em->current;
    if (!m) return nullptr;
    if (em->current_direct && il2cpp::radical_invoke_direct_obj0) [[likely]] {
        Il2CppObject* res = nullptr;
        Il2CppException* exc = il2cpp::radical_invoke_direct_obj0(em->current_direct, en, &res);
        if (!exc) [[likely]] return res;
        managed::log_invoke_exception(m, exc, em->current_what.c_str());
        return nullptr;
    }
    Il2CppObject* res = nullptr;
    if (managed::invoke(m, en, nullptr, em->current_what.c_str(), &res)) {
        if (il2cpp::radical_method_direct_obj0 && !em->current_direct)
            em->current_direct = il2cpp::radical_method_direct_obj0(m);
    }
    return res;
}

struct AsyncOpClassInfo {
    bool ptr_valid = false;
    size_t ptr_offset = 0;
    bool get_is_done_found = false;
    const MethodInfo* get_is_done = nullptr;
    void* get_is_done_direct = nullptr;
};
std::unordered_map<Il2CppClass*, AsyncOpClassInfo> g_async_op_classes;

AsyncOpClassInfo& async_op_class_info(Il2CppClass* k) {
    auto [it, inserted] = g_async_op_classes.emplace(k, AsyncOpClassInfo{});
    if (inserted) {
        if (FieldInfo* f = find_field_hier(k, "m_Ptr")) {
            const size_t off = il2cpp::il2cpp_field_get_offset(f);
            if (off != static_cast<size_t>(-1)) {
                it->second.ptr_valid = true;
                it->second.ptr_offset = off;
            }
        }
    }
    return it->second;
}

}  // namespace

bool async_op_wrapper_is_done(Il2CppObject* op_obj) {
    if (!op_obj) return true;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(op_obj);
    if (!k) return true;
    AsyncOpClassInfo& info = async_op_class_info(k);
    // AsyncOperation.isDone is an icall over the native operation m_Ptr names (no AOT build can invoke an icall by
    // reflection): ask that operation directly. Managed get_isDone only for a wrapper without one.
    if (info.ptr_valid) {
        intptr_t ptr = 0;
        std::memcpy(&ptr, reinterpret_cast<const uint8_t*>(op_obj) + info.ptr_offset, sizeof ptr);
        if (ptr) return async_op_is_done(ptr);
    }
    if (!info.get_is_done_found) {
        info.get_is_done_found = true;
        info.get_is_done = find_method_hier(k, "get_isDone", 0);
        if (info.get_is_done && il2cpp::radical_method_direct_bool0)
            info.get_is_done_direct = il2cpp::radical_method_direct_bool0(info.get_is_done);
    }
    const MethodInfo* m = info.get_is_done;
    if (!m) return true;
    if (info.get_is_done_direct && il2cpp::radical_invoke_direct_bool0) [[likely]] {
        managed::DispatchScope dispatch_scope;
        bool done = true;
        Il2CppException* exc = il2cpp::radical_invoke_direct_bool0(info.get_is_done_direct, op_obj, &done);
        if (!exc) [[likely]] return done;
        managed::log_invoke_exception(m, exc, "AsyncOperation.get_isDone");
        return true;
    }
    Il2CppObject* res = nullptr;
    if (!managed::invoke(m, op_obj, nullptr, "AsyncOperation.get_isDone", &res)) return true;
    if (il2cpp::radical_method_direct_bool0 && !info.get_is_done_direct)
        info.get_is_done_direct = il2cpp::radical_method_direct_bool0(m);
    if (!res) return true;
    return *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(res) + managed::object_header_size()) != 0;
}

namespace {

struct CoroutineClasses {
    bool ready = false;
    Il2CppClass* coroutine = nullptr;
    bool coroutine_ptr_valid = false;
    size_t coroutine_ptr_offset = 0;
    Il2CppClass* wait_for_seconds = nullptr;
    Il2CppClass* wait_for_fixed = nullptr;
    Il2CppClass* wait_for_eof = nullptr;
    Il2CppClass* async_operation = nullptr;
    Il2CppClass* custom_yield = nullptr;
    Il2CppClass* ienumerator = nullptr;
};
CoroutineClasses g_coro_cls;

void init_coro_classes() {
    if (g_coro_cls.ready) return;
    g_coro_cls.ready = true;
    g_coro_cls.coroutine = managed::find_class("UnityEngine", "Coroutine");
    if (g_coro_cls.coroutine) {
        if (FieldInfo* f = find_field_hier(g_coro_cls.coroutine, "m_Ptr")) {
            const size_t off = il2cpp::il2cpp_field_get_offset(f);
            if (off != static_cast<size_t>(-1)) {
                g_coro_cls.coroutine_ptr_valid = true;
                g_coro_cls.coroutine_ptr_offset = off;
            }
        }
    }
    g_coro_cls.wait_for_seconds = managed::find_class("UnityEngine", "WaitForSeconds");
    g_coro_cls.wait_for_fixed = managed::find_class("UnityEngine", "WaitForFixedUpdate");
    g_coro_cls.wait_for_eof = managed::find_class("UnityEngine", "WaitForEndOfFrame");
    g_coro_cls.async_operation = managed::find_class("UnityEngine", "AsyncOperation");
    g_coro_cls.custom_yield = managed::find_class("UnityEngine", "CustomYieldInstruction");
    g_coro_cls.ienumerator = managed::find_class("System.Collections", "IEnumerator");
}

// Whether objects of `k` are IEnumerators. dn2cpp's class for IEnumerator in a game's signatures isn't always the
// one find_class returns, so a class that implements none we know of still counts when it has MoveNext (an iterator
// method's compiler-made class implements it explicitly).
bool is_enumerator_class(Il2CppClass* k) {
    if (!k) return false;
    return (g_coro_cls.ienumerator && managed::is_subclass(k, g_coro_cls.ienumerator)) ||
           find_method_hier(k, "MoveNext", 0) != nullptr ||
           find_method_hier(k, "System.Collections.IEnumerator.MoveNext", 0) != nullptr;
}

void finish_coroutine(CoroutineState* c) {
    if (!c || c->done) return;
    c->done = true;
    g_coro_finished_unpruned++;
    free_coroutine_handles(c);
}

// What a yielded object's class asks a coroutine to wait for, plus its cached field offset (WaitForSeconds.m_Seconds or
// Coroutine.m_Ptr) or cached EnumeratorMethods* (CustomYieldInstruction / nested IEnumerator). A class's answer never
// changes, so it is resolved once per class instead of repeating subclass checks and field/method name walks on every yield.
enum class YieldKind : uint8_t { Seconds, Fixed, EndOfFrame, AsyncOp, Coroutine, Custom, Enumerator, Other };
struct YieldClassInfo {
    YieldKind kind = YieldKind::Other;
    bool field_valid = false;
    size_t field_offset = 0;
    EnumeratorMethods* enum_methods = nullptr;
};
std::unordered_map<Il2CppClass*, YieldClassInfo> g_yield_classes;

const YieldClassInfo& yield_class_info(Il2CppClass* ck) {
    auto it = g_yield_classes.find(ck);
    if (it != g_yield_classes.end()) return it->second;
    YieldClassInfo info;
    if (g_coro_cls.wait_for_seconds && managed::is_subclass(ck, g_coro_cls.wait_for_seconds)) {
        info.kind = YieldKind::Seconds;
        if (FieldInfo* f = find_field_hier(ck, "m_Seconds")) {
            const size_t off = il2cpp::il2cpp_field_get_offset(f);
            if (off != static_cast<size_t>(-1)) {
                info.field_valid = true;
                info.field_offset = off;
            }
        }
    } else if (g_coro_cls.wait_for_fixed && managed::is_subclass(ck, g_coro_cls.wait_for_fixed)) {
        info.kind = YieldKind::Fixed;
    } else if (g_coro_cls.wait_for_eof && managed::is_subclass(ck, g_coro_cls.wait_for_eof)) {
        info.kind = YieldKind::EndOfFrame;
    } else if (g_coro_cls.async_operation && managed::is_subclass(ck, g_coro_cls.async_operation)) {
        info.kind = YieldKind::AsyncOp;
    } else if (g_coro_cls.coroutine && managed::is_subclass(ck, g_coro_cls.coroutine)) {
        info.kind = YieldKind::Coroutine;
        if (FieldInfo* f = find_field_hier(ck, "m_Ptr")) {
            const size_t off = il2cpp::il2cpp_field_get_offset(f);
            if (off != static_cast<size_t>(-1)) {
                info.field_valid = true;
                info.field_offset = off;
            }
        }
    } else if (g_coro_cls.custom_yield && managed::is_subclass(ck, g_coro_cls.custom_yield)) {
        info.kind = YieldKind::Custom;
        info.enum_methods = enumerator_methods_for(ck);
    } else if (is_enumerator_class(ck)) {
        info.kind = YieldKind::Enumerator;
        info.enum_methods = enumerator_methods_for(ck);
    }
    return g_yield_classes.emplace(ck, info).first->second;
}

// Caller must hold managed::DispatchScope on the player thread.
void step_coroutine(intptr_t coro_id);

// Resumes coroutines waiting via `yield return child` immediately on normal child completion.
// Children terminated early via StopCoroutine or owner destruction fall back to the next-frame
// tick_coroutines WaitKind::Coroutine check to wake any waiters.
// Caller must hold managed::DispatchScope on the player thread.
void resume_coroutine_waiters(intptr_t finished_id) {
    std::vector<std::pair<intptr_t, uint64_t>> waiters;
    for (const CoroutineState* w : g_coroutine_order) {
        if (!w->done && w->wait_kind == WaitKind::Coroutine && w->wait_coroutine_id == finished_id) {
            waiters.emplace_back(w->id, w->yield_seq);
        }
    }
    if (waiters.size() > 1) {
        std::stable_sort(waiters.begin(), waiters.end(),
                         [](const std::pair<intptr_t, uint64_t>& a, const std::pair<intptr_t, uint64_t>& b) {
                             return a.second < b.second;
                         });
    }
    for (const auto& entry : waiters) {
        CoroutineState* w = find_coroutine(entry.first);
        if (!w || w->done || w->wait_kind != WaitKind::Coroutine || w->wait_coroutine_id != finished_id) continue;
        w->wait_coroutine_id = 0;
        step_coroutine(entry.first);
    }
}

// Caller must hold managed::DispatchScope on the player thread.
void step_coroutine(intptr_t coro_id) {
    init_coro_classes();
    for (int depth = 0; depth < 64; depth++) {
        CoroutineState* c = find_coroutine(coro_id);
        if (!c || c->done) return;
        MonoBehaviour* owner = live_mono_behaviour(c->owner_id);
        if (!owner || owner->destroying || !owner->game_object || owner->game_object->destroying ||
            !active_in_hierarchy(owner->game_object)) {
            finish_coroutine(c);
            return;
        }
        if (c->stack.empty()) {
            finish_coroutine(c);
            resume_coroutine_waiters(coro_id);
            return;
        }
        const CoroutineFrame& top_frame = c->stack.back();
        Il2CppObject* top = top_frame.enumerator;
        EnumeratorMethods* em = top_frame.methods;
        bool moved = call_enumerator_move_next(top, em);
        c = find_coroutine(coro_id);
        if (!c || c->done) return;
        if (!moved) {
            if (c->stack.back().gc_handle) il2cpp::il2cpp_gchandle_free(c->stack.back().gc_handle);
            c->stack.pop_back();
            if (c->stack.empty()) {
                finish_coroutine(c);
                resume_coroutine_waiters(coro_id);
                return;
            }
            continue;
        }
        Il2CppObject* cur = call_enumerator_current(top, em);
        c = find_coroutine(coro_id);
        if (!c || c->done) return;
        set_coroutine_yielded(c, nullptr);
        c->wait_coroutine_id = 0;
        if (!cur) {
            c->wait_kind = WaitKind::NextFrame;
            c->due_time = 0.0;
            c->resume_frame = g_coro_frame + 1;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        Il2CppClass* ck = il2cpp::il2cpp_object_get_class(cur);
        const YieldClassInfo& yi = yield_class_info(ck);
        const YieldKind yk = yi.kind;
        if (yk == YieldKind::Seconds) {
            float secs = 0.0f;
            if (yi.field_valid)
                std::memcpy(&secs, reinterpret_cast<const uint8_t*>(cur) + yi.field_offset, sizeof secs);
            c->wait_kind = WaitKind::Time;
            c->resume_at = state.time + double(secs);
            c->due_time = c->resume_at;
            c->resume_frame = g_coro_frame + 1;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        if (yk == YieldKind::Fixed) {
            c->wait_kind = WaitKind::FixedUpdate;
            c->due_time = 0.0;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        if (yk == YieldKind::EndOfFrame) {
            c->wait_kind = WaitKind::EndOfFrame;
            c->due_time = 0.0;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        if (yk == YieldKind::AsyncOp) {
            set_coroutine_yielded(c, cur);
            c->wait_kind = WaitKind::AsyncOp;
            c->due_time = 0.0;
            c->resume_frame = g_coro_frame + 1;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        if (yk == YieldKind::Coroutine) {
            intptr_t child_id = 0;
            if (yi.field_valid)
                std::memcpy(&child_id, reinterpret_cast<const uint8_t*>(cur) + yi.field_offset, sizeof child_id);
            CoroutineState* child = find_coroutine(child_id);
            if (!child || child->done) {
                c->wait_kind = WaitKind::NextFrame;
                c->due_time = 0.0;
                c->resume_frame = g_coro_frame + 1;
                c->yield_seq = g_next_yield_seq++;
                return;
            }
            c->wait_kind = WaitKind::Coroutine;
            c->due_time = 0.0;
            c->wait_coroutine_id = child_id;
            c->resume_frame = g_coro_frame + 1;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        if (yk == YieldKind::Custom) {
            set_coroutine_yielded(c, cur, yi.enum_methods);
            c->wait_kind = WaitKind::CustomYield;
            c->due_time = 0.0;
            c->resume_frame = g_coro_frame + 1;
            c->yield_seq = g_next_yield_seq++;
            return;
        }
        if (yk == YieldKind::Enumerator) {
            c->stack.push_back({cur, il2cpp::il2cpp_gchandle_new(cur, false), yi.enum_methods});
            continue;
        }
        c->wait_kind = WaitKind::NextFrame;
        c->due_time = 0.0;
        c->resume_frame = g_coro_frame + 1;
        c->yield_seq = g_next_yield_seq++;
        return;
    }
}

}  // namespace

void tick_coroutines(WaitKind phase, const std::string& where) {
    drain_released_coroutines();
    if (g_coroutine_order.empty()) return;
    struct TickGuard {
        TickGuard() { g_coro_tick_depth++; }
        ~TickGuard() {
            g_coro_tick_depth--;
            prune_finished_coroutines();
        }
    } guard;
    while (g_coro_snapshots.size() < size_t(g_coro_tick_depth)) g_coro_snapshots.emplace_back();
    auto& snap = g_coro_snapshots[size_t(g_coro_tick_depth - 1)];
    snap.clear();
    auto entry_less = [](const CoroTickEntry& a, const CoroTickEntry& b) {
        if (a.due_time != b.due_time) return a.due_time < b.due_time;
        return a.yield_seq < b.yield_seq;
    };
    bool sorted = true;
    CoroTickEntry prev{};
    bool has_prev = false;
    // Only snapshot candidates for this pass. Deactivation and destruction stop even sleeping
    // coroutines synchronously (stop_all_coroutines). Leave any check that can run managed code
    // or depend on a previous callback (custom yields, child completion) in dispatch order below.
    for (CoroutineState* c : g_coroutine_order) {
        if (c->done) continue;
        if (phase == WaitKind::FixedUpdate || phase == WaitKind::EndOfFrame) {
            if (c->wait_kind != phase) continue;
        } else {
            if (c->wait_kind == WaitKind::FixedUpdate || c->wait_kind == WaitKind::EndOfFrame ||
                g_coro_frame < c->resume_frame) continue;
            if (c->wait_kind == WaitKind::Time && !(state.time >= c->resume_at - 1e-9)) continue;
        }
        CoroTickEntry e{c, c->due_time, c->yield_seq};
        if (has_prev && entry_less(e, prev)) sorted = false;
        prev = e;
        has_prev = true;
        snap.push_back(e);
    }
    if (snap.empty()) return;
    // yield_seq breaks ties uniquely. No temporary stable_sort buffer on mixed waits.
    if (!sorted) std::sort(snap.begin(), snap.end(), entry_less);

    // One DispatchScope for the whole tick pass (matches player.cpp's send_all_impl) and a hoisted
    // phase string restored only if a callback actually mutated the phase generation.
    managed::DispatchScope dispatch_scope;
    char phase_buf[96];
    size_t phase_len = 0;
    bool phase_set = false;
    uint64_t phase_gen = 0;

    for (const auto& entry : snap) {
        CoroutineState* c = entry.coroutine;
        if (c->done || c->yield_seq != entry.yield_seq) continue;
        MonoBehaviour* owner = live_mono_behaviour(c->owner_id);
        if (!owner || owner->destroying || !owner->game_object || owner->game_object->destroying ||
            !active_in_hierarchy(owner->game_object)) {
            finish_coroutine(c);
            continue;
        }
        bool ready = true;
        if (c->wait_kind == WaitKind::AsyncOp) {
            ready = async_op_wrapper_is_done(c->yielded);
        } else if (c->wait_kind == WaitKind::Coroutine) {
            CoroutineState* child = find_coroutine(c->wait_coroutine_id);
            ready = !child || child->done;
        } else if (c->wait_kind == WaitKind::CustomYield) {
            ready = !c->yielded || !call_enumerator_move_next(c->yielded, c->yielded_methods);
        }
        if (ready && !c->done && c->yield_seq == entry.yield_seq) {
            if (!phase_set || icalls::phase_generation() != phase_gen) [[unlikely]] {
                if (!phase_set) {
                    const int n = std::snprintf(phase_buf, sizeof phase_buf, "%s Coroutine", where.c_str());
                    phase_len = n > 0 ? std::min<size_t>(size_t(n), sizeof(phase_buf) - 1) : 0;
                    phase_set = true;
                }
                phase_gen = icalls::set_phase(phase_buf, phase_len);
            }
            step_coroutine(c->id);
        }
    }
}

// The coroutines waiting on an operation that has just finished resume at once, in the order they were started, before
// its `completed` (Unity resumes them in the frame-start pass that finished it, not in the next coroutine pass).
void resume_coroutines_waiting_on(Il2CppObject* op_obj, const std::string& where) {
    if (!op_obj || g_coroutine_order.empty()) return;
    std::vector<intptr_t> waiting;
    for (const CoroutineState* c : g_coroutine_order) {
        if (!c->done && c->wait_kind == WaitKind::AsyncOp && c->yielded == op_obj) waiting.push_back(c->id);
    }
    if (waiting.empty()) return;
    icalls::PhaseScope guard;
    managed::DispatchScope dispatch_scope;
    char phase_buf[96];
    size_t phase_len = 0;
    bool phase_set = false;
    uint64_t phase_gen = 0;
    for (intptr_t id : waiting) {
        CoroutineState* c = find_coroutine(id);
        if (!c || c->done || c->wait_kind != WaitKind::AsyncOp || c->yielded != op_obj) continue;
        MonoBehaviour* owner = live_mono_behaviour(c->owner_id);
        if (!owner || owner->destroying || !owner->game_object || owner->game_object->destroying ||
            !active_in_hierarchy(owner->game_object)) {
            finish_coroutine(c);
            continue;
        }
        if (!phase_set || icalls::phase_generation() != phase_gen) [[unlikely]] {
            if (!phase_set) {
                const int n = std::snprintf(phase_buf, sizeof phase_buf, "%s Coroutine", where.c_str());
                phase_len = n > 0 ? std::min<size_t>(size_t(n), sizeof(phase_buf) - 1) : 0;
                phase_set = true;
            }
            phase_gen = icalls::set_phase(phase_buf, phase_len);
        }
        step_coroutine(id);
    }
    prune_finished_coroutines();
}

namespace {

struct PendingInvoke {
    int32_t owner_id = 0;
    std::string method_name;
    double next_time = 0.0;
    double repeat_rate = 0.0;
    Il2CppClass* cached_class = nullptr;
    const MethodInfo* cached_method = nullptr;
    bool cancelled = false;
};
std::vector<PendingInvoke> g_invokes;
std::vector<std::vector<PendingInvoke>*> g_active_invoke_batches;
int g_invoke_tick_depth = 0;
std::deque<std::vector<PendingInvoke>> g_invoke_ready_pool;  // one scratch list per tick depth, pointer-stable for
                                                             // g_active_invoke_batches across re-entrant ticks

}  // namespace

void tick_invokes(const std::string& where) {
    if (g_invokes.empty()) return;
    struct InvokeTickGuard {
        std::vector<PendingInvoke>* ready = nullptr;
        bool batch_pushed = false;
        InvokeTickGuard() { g_invoke_tick_depth++; }
        ~InvokeTickGuard() {
            if (batch_pushed) g_active_invoke_batches.pop_back();
            if (ready) ready->clear();
            g_invoke_tick_depth--;
        }
    } guard;
    while (g_invoke_ready_pool.size() < size_t(g_invoke_tick_depth)) g_invoke_ready_pool.emplace_back();
    std::vector<PendingInvoke>& ready = g_invoke_ready_pool[size_t(g_invoke_tick_depth - 1)];
    ready.clear();
    guard.ready = &ready;

    // In-place compaction avoids allocating a `keep` vector and copying PendingInvoke strings when nothing fires.
    size_t write = 0;
    for (size_t i = 0; i < g_invokes.size(); ++i) {
        PendingInvoke& pi = g_invokes[i];
        MonoBehaviour* owner = live_mono_behaviour(pi.owner_id);
        if (!owner || owner->destroying) continue;
        if (pi.next_time <= state.time + 1e-9) {
            if (pi.repeat_rate > 0.0) {
                ready.push_back(pi);
                pi.next_time += pi.repeat_rate;
                if (write != i) g_invokes[write] = std::move(pi);
                ++write;
            } else {
                ready.push_back(std::move(pi));
            }
        } else {
            if (write != i) g_invokes[write] = std::move(pi);
            ++write;
        }
    }
    g_invokes.resize(write);
    if (ready.empty()) return;

    g_active_invoke_batches.push_back(&ready);
    guard.batch_pushed = true;

    managed::DispatchScope dispatch_scope;
    char phase_buf[96];
    size_t phase_len = 0;
    bool phase_set = false;
    uint64_t phase_gen = 0;

    for (PendingInvoke& pi : ready) {
        if (pi.cancelled) continue;
        MonoBehaviour* owner = live_mono_behaviour(pi.owner_id);
        if (!owner || owner->destroying) continue;
        pi.cancelled = true;
        Il2CppClass* k = owner->managed_class.load(std::memory_order_acquire);
        const MethodInfo* m = nullptr;
        if (k) {
            m = (k == pi.cached_class) ? pi.cached_method : find_method_hier(k, pi.method_name.c_str(), 0);
        }
        if (m) {
            if (!phase_set || icalls::phase_generation() != phase_gen) [[unlikely]] {
                if (!phase_set) {
                    const int n = std::snprintf(phase_buf, sizeof phase_buf, "%s Invoke", where.c_str());
                    phase_len = n > 0 ? std::min<size_t>(size_t(n), sizeof(phase_buf) - 1) : 0;
                    phase_set = true;
                }
                phase_gen = icalls::set_phase(phase_buf, phase_len);
            }
            send(owner, m, pi.method_name.c_str());
        }
    }
}

// --- Coroutines & Invoke API -------------------------------------------------------------

Il2CppObject* start_coroutine(MonoBehaviour* owner, Il2CppObject* enumerator, const std::string& method_name) {
    drain_released_coroutines();
    init_coro_classes();
    if (!owner || owner->destroying || !enumerator || !owner->game_object || owner->game_object->destroying ||
        !active_in_hierarchy(owner->game_object))
        return nullptr;
    auto c = std::make_unique<CoroutineState>();
    const intptr_t coro_id = g_next_coro_id++;
    c->id = coro_id;
    c->owner_id = owner->instance_id;
    c->method_name = method_name;
    EnumeratorMethods* em = enumerator_methods_for(il2cpp::il2cpp_object_get_class(enumerator));
    c->stack.push_back({enumerator, il2cpp::il2cpp_gchandle_new(enumerator, false), em});
    auto it = g_coroutines_by_id.emplace(coro_id, std::move(c)).first;
    g_coroutine_order.push_back(it->second.get());
    owner->has_coroutines = true;

    // Unity runs the first MoveNext synchronously inside StartCoroutine.
    {
        managed::DispatchScope dispatch_scope;
        step_coroutine(coro_id);
    }
    // A coroutine that finished in that first step (no yield, or stopped or thrown) gets no Coroutine: Unity's
    // StartCoroutine returns null then. Games test for it (`if (c == null) c = StartCoroutine(...)` restarts work only
    // once the last run is over), so a handle here would stop such a restart for good.
    const CoroutineState* started = find_coroutine(coro_id);
    const bool finished = !started || started->done;
    prune_finished_coroutines();
    if (finished) return nullptr;

    Il2CppObject* coro_obj = nullptr;
    if (g_coro_cls.coroutine) {
        coro_obj = il2cpp::il2cpp_object_new(g_coro_cls.coroutine);
        if (coro_obj && g_coro_cls.coroutine_ptr_valid) {
            std::memcpy(reinterpret_cast<uint8_t*>(coro_obj) + g_coro_cls.coroutine_ptr_offset, &coro_id,
                        sizeof coro_id);
        }
    }
    return coro_obj;
}

bool invoke_message(MonoBehaviour* mb, Il2CppObject* self, const MethodInfo* method, void** args, const char* what) {
    const bool as_coroutine = returns_enumerator(method);
    const int32_t mb_id = mb ? mb->instance_id : 0;
    Il2CppObject* ret = nullptr;
    const bool ok = managed::invoke(method, self, args, what, as_coroutine ? &ret : nullptr);
    if (ok && as_coroutine) {
        const char* name = il2cpp::il2cpp_method_get_name(method);
        RLOG_ONCE_KEY("player", name, "%s '%s' returned IEnumerator: started as a coroutine", what, name);
        start_message_coroutine(mb_id, ret, name);
    }
    return ok;
}

Il2CppObject* start_coroutine_by_name(MonoBehaviour* owner, const std::string& method_name, Il2CppObject* arg) {
    if (!owner || owner->destroying || method_name.empty()) return nullptr;
    Il2CppObject* self = managed::wrapper_of(owner);
    if (!self) return nullptr;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(self);
    // By value only: StartCoroutine(string, object) passes the value, never a slot to write through.
    auto find = [&](uint32_t argc) -> const MethodInfo* {
        for (Il2CppClass* c = k; c; c = il2cpp::il2cpp_class_get_parent(c)) {
            void* iter = nullptr;
            while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(c, &iter))
                if (il2cpp::il2cpp_method_get_param_count(m) == argc && il2cpp::il2cpp_method_is_instance(m) &&
                    method_name == il2cpp::il2cpp_method_get_name(m) && !managed::takes_byref(m))
                    return m;
        }
        return nullptr;
    };
    const MethodInfo* m = find(arg ? 1u : 0u);
    if (!m && !arg) m = find(1u);
    if (!m) return nullptr;
    // A value-type parameter takes the value itself (or a numerically coerced copy), not the box
    // StartCoroutine(string, object) carries.
    CoercedArgStorage coerced;
    void* args[1] = {arg};
    if (il2cpp::il2cpp_method_get_param_count(m) == 1) {
        const Il2CppType* param_type = il2cpp::il2cpp_method_get_param(m, 0);
        Il2CppClass* param_class = param_type ? il2cpp::il2cpp_class_from_type(param_type) : nullptr;
        if (!arg) {
            if (param_class && il2cpp::il2cpp_class_is_valuetype(param_class)) {
                RWARN_ONCE("player", "StartCoroutine(\"%s\") without a value: its parameter is a value type; not started",
                           method_name.c_str());
                return nullptr;
            }
        } else {
            Il2CppClass* value_class = il2cpp::il2cpp_object_get_class(arg);
            const MessageArgPlan plan = plan_message_arg(param_type, param_class, value_class);
            if (!plan.valid || !prepare_message_arg(plan, arg, coerced, &args[0])) {
                RWARN_ONCE("player", "StartCoroutine(\"%s\") argument type mismatch; not started", method_name.c_str());
                return nullptr;
            }
        }
    }
    Il2CppObject* ret = nullptr;
    const int32_t owner_id = owner->instance_id;
    if (!managed::invoke(m, self, il2cpp::il2cpp_method_get_param_count(m) ? args : nullptr,
                         (managed::class_full_name(k) + "." + method_name).c_str(), &ret))
        return nullptr;
    // Creating the enumerator ran managed code, which may have destroyed the owner.
    owner = live_mono_behaviour(owner_id);
    if (!ret || !owner) return nullptr;
    init_coro_classes();
    if (returns_enumerator(m) || is_enumerator_class(il2cpp::il2cpp_object_get_class(ret)))
        return start_coroutine(owner, ret, method_name);
    return nullptr;
}

void stop_coroutine_ptr(MonoBehaviour* owner, intptr_t coroutine_id) {
    CoroutineState* c = find_coroutine(coroutine_id);
    if (!c) return;
    if (owner && c->owner_id != owner->instance_id) return;
    finish_coroutine(c);
    prune_finished_coroutines();
}

void stop_coroutine_enumerator(MonoBehaviour* owner, Il2CppObject* enumerator) {
    if (!enumerator) return;
    const int32_t oid = owner ? owner->instance_id : 0;
    for (CoroutineState* c : g_coroutine_order) {
        if (c->done) continue;
        if (owner && c->owner_id != oid) continue;
        if (!c->stack.empty() && c->stack.front().enumerator == enumerator) finish_coroutine(c);
    }
    prune_finished_coroutines();
}

void stop_coroutine_name(MonoBehaviour* owner, const std::string& method_name) {
    if (method_name.empty()) return;
    const int32_t oid = owner ? owner->instance_id : 0;
    for (CoroutineState* c : g_coroutine_order) {
        if (c->done) continue;
        if (owner && c->owner_id != oid) continue;
        if (c->method_name == method_name) finish_coroutine(c);
    }
    prune_finished_coroutines();
}

void stop_all_coroutines(MonoBehaviour* owner) {
    if (!owner || !owner->has_coroutines) return;
    const int32_t oid = owner->instance_id;
    bool stopped_any = false;
    for (CoroutineState* c : g_coroutine_order) {
        if (c->done) continue;
        if (c->owner_id == oid) {
            finish_coroutine(c);
            stopped_any = true;
        }
    }
    owner->has_coroutines = false;
    if (stopped_any) prune_finished_coroutines();
}

void release_coroutine_ptr(intptr_t coroutine_id) {
    // May be called on IL2CPP's GC finalizer thread: never touch player-thread coroutine containers here.
    if (!coroutine_id) return;
    std::lock_guard<platform::Mutex> lock(g_coro_release_mutex);
    g_released_coro_ids.push_back(coroutine_id);
    g_has_released_coros.store(true, std::memory_order_release);
}

void invoke_delayed(MonoBehaviour* owner, const std::string& method_name, float delay, float repeat_rate) {
    if (!owner || owner->destroying || method_name.empty()) return;
    Il2CppClass* k = owner->managed_class.load(std::memory_order_acquire);
    const MethodInfo* m = k ? find_method_hier(k, method_name.c_str(), 0) : nullptr;
    g_invokes.push_back({owner->instance_id, method_name, state.time + (delay > 0.0f ? double(delay) : 0.0),
                         repeat_rate > 0.0f ? double(repeat_rate) : 0.0, k, m, false});
}

void cancel_invoke(MonoBehaviour* owner, const std::string& method_name) {
    if (!owner) return;
    const int32_t oid = owner->instance_id;
    g_invokes.erase(std::remove_if(g_invokes.begin(), g_invokes.end(),
                                   [&](const PendingInvoke& pi) {
                                       if (pi.owner_id != oid) return false;
                                       return method_name.empty() || pi.method_name == method_name;
                                   }),
                    g_invokes.end());
    for (std::vector<PendingInvoke>* batch : g_active_invoke_batches) {
        for (PendingInvoke& pi : *batch) {
            if (pi.owner_id != oid) continue;
            if (method_name.empty() || pi.method_name == method_name) pi.cancelled = true;
        }
    }
}

bool is_invoking(MonoBehaviour* owner, const std::string& method_name) {
    if (!owner) return false;
    const int32_t oid = owner->instance_id;
    for (const PendingInvoke& pi : g_invokes) {
        if (pi.owner_id != oid) continue;
        if (method_name.empty() || pi.method_name == method_name) return true;
    }
    for (const std::vector<PendingInvoke>* batch : g_active_invoke_batches) {
        for (const PendingInvoke& pi : *batch) {
            if (pi.cancelled || pi.owner_id != oid) continue;
            if (method_name.empty() || pi.method_name == method_name) return true;
        }
    }
    return false;
}

}  // namespace radical::player
