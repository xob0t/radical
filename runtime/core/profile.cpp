#include "core/profile.h"
#include "core/mutex.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/platform.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace radical::profile {

namespace detail {
std::atomic<bool> g_main_set{false};
std::atomic<bool> g_enabled{false};
std::atomic<uint8_t> g_profile_state{0};
#if defined(__vita__)
std::atomic<uintptr_t> g_main_stack_lo{0};
std::atomic<uintptr_t> g_main_stack_size{0};
#endif
}  // namespace detail

namespace {

std::atomic<Counter*> g_counters{nullptr};
platform::Mutex g_names;  // counter() by name
// The thread whose scopes are timed (set_main_thread): one thread, so the scope stack needs no
// thread-local storage. Scopes on other threads time nothing.
// Avoid thread_local on hot paths (MinGW and vitasdk emit slow __emutls_get_address calls).
#ifdef _WIN32
std::atomic<DWORD> g_main_tid{0};
#elif defined(__vita__)
std::atomic<SceUID> g_main_tid{-1};
#else
std::thread::id g_main;
#endif
std::atomic<double> g_slow_ms{50.0};
std::atomic<bool> g_scripts_timed{true};
Scope* g_top = nullptr;      // the innermost timed scope on that thread
uint64_t g_covered_ns = 0;   // the outermost scopes' time on it
double g_started_ms = -1;    // the process's age when the main thread was set
uint64_t g_started_ns = 0;   // now_ns() when the main thread was set
uint64_t g_excluded_at_start_ns = 0;  // excluded time already accumulated before set_main_thread()
// The current frame (frame_end): its serial, the counters it touched and its outermost scopes' time.
uint64_t g_frame_serial = 1;
std::vector<Counter*> g_frame_counters;
uint64_t g_frame_covered_ns = 0;
int g_slow_frames_logged = 0;
// Excluded scopes (main thread only): how many are open, their time in all (for the scopes' shares), and since the frame began.
std::atomic<int> g_excluding{0};
uint64_t g_excluded_ns = 0;
uint64_t g_excluded_open_ns = 0;  // when the outermost open Excluded scope began
uint64_t g_frame_excluded_ns = 0;

uint64_t now_ns() {
#if defined(__vita__)
    return sceKernelGetProcessTimeWide() * 1000ULL;
#else
    return uint64_t(platform::now() * 1e9);
#endif
}

// RADICAL_PROFILE_TOP: how many counters a slow frame's profile lists (default: the caller's, 12).
int read_env_top() {
    const char* v = std::getenv("RADICAL_PROFILE_TOP");
    const int n = v ? std::atoi(v) : 0;
    return n > 0 ? n : 0;
}

double read_env_slow_ms() {
    const char* v = std::getenv("RADICAL_PROFILE_SLOW_MS");
    const double ms = v ? std::atof(v) : 0.0;
    return ms > 0 ? ms : 50.0;
}

}  // namespace

bool icalls_timed() {
    static const bool timed = [] {
        const char* v = std::getenv("RADICAL_PROFILE_ICALLS");
        return !(v && std::strcmp(v, "0") == 0);
    }();
    return timed;
}

bool scripts_timed() {
    if (detail::g_profile_state.load(std::memory_order_relaxed) != 0)
        return g_scripts_timed.load(std::memory_order_relaxed);
    const char* v = std::getenv("RADICAL_PROFILE_SCRIPTS");
    return !(v && std::strcmp(v, "0") == 0);
}

namespace detail {

bool read_env_enabled() {
    const char* v = std::getenv("RADICAL_PROFILE");
    return v && std::strcmp(v, "1") == 0;
}

bool on_main_slow() {
#ifdef _WIN32
    return GetCurrentThreadId() == g_main_tid.load(std::memory_order_relaxed);
#elif defined(__vita__)
    return sceKernelGetThreadId() == g_main_tid.load(std::memory_order_relaxed);
#else
    if (!detail::g_main_set.load(std::memory_order_acquire)) return false;
    return std::this_thread::get_id() == g_main;
#endif
}

}  // namespace detail

Counter::Counter(const char* n) : name(n) {
    Counter* head = g_counters.load();
    do next = head;
    while (!g_counters.compare_exchange_weak(head, this));
}

void set_main_thread() {
    const bool on = detail::read_env_enabled();
    detail::g_main_set.store(false, std::memory_order_release);
#ifdef _WIN32
    g_main_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
#elif defined(__vita__)
    const SceUID tid = sceKernelGetThreadId();
    g_main_tid.store(tid, std::memory_order_relaxed);
    uintptr_t new_lo = 0;
    uintptr_t new_sz = 0;
    SceKernelThreadInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetThreadInfo(tid, &info) >= 0 && info.stack && info.stackSize > 0) {
        char anchor;
        const uintptr_t sp = reinterpret_cast<uintptr_t>(&anchor);
        const uintptr_t lo = reinterpret_cast<uintptr_t>(info.stack);
        const uintptr_t sz = static_cast<uintptr_t>(info.stackSize);
        if ((sp - lo) < sz) {
            new_lo = lo;
            new_sz = sz;
        }
    }
    if (new_sz == 0) {
        detail::g_main_stack_size.store(0, std::memory_order_release);
        detail::g_main_stack_lo.store(0, std::memory_order_relaxed);
    } else if (detail::g_main_stack_lo.load(std::memory_order_relaxed) != new_lo ||
               detail::g_main_stack_size.load(std::memory_order_relaxed) != new_sz) {
        detail::g_main_stack_size.store(0, std::memory_order_release);
        detail::g_main_stack_lo.store(new_lo, std::memory_order_relaxed);
        detail::g_main_stack_size.store(new_sz, std::memory_order_release);
    }
#else
    g_main = std::this_thread::get_id();
#endif
    g_started_ms = platform::process_age_ms();
    g_started_ns = now_ns();
    g_excluded_at_start_ns = g_excluded_ns;
    if (g_excluding.load(std::memory_order_relaxed) > 0 && g_started_ns > g_excluded_open_ns)
        g_excluded_at_start_ns += g_started_ns - g_excluded_open_ns;
    detail::g_enabled.store(on, std::memory_order_relaxed);
    const char* sv = std::getenv("RADICAL_PROFILE_SCRIPTS");
    g_scripts_timed.store(!(sv && std::strcmp(sv, "0") == 0), std::memory_order_relaxed);
    detail::g_profile_state.store(on ? 2 : 1, std::memory_order_relaxed);
    g_slow_ms.store(read_env_slow_ms(), std::memory_order_relaxed);
    detail::g_main_set.store(true, std::memory_order_release);
    if (on) {
        RLOG("profile", "on (RADICAL_PROFILE=1): this thread's icalls, asset loads and engine phases are timed from here, "
             "%.0f ms after the process started", g_started_ms);
    }
}

Counter* counter(const char* name) {
    std::lock_guard<platform::Mutex> lock(g_names);
    for (Counter* c = g_counters.load(); c; c = c->next)
        if (std::strcmp(c->name, name) == 0) return c;
    return new Counter(strdup(name));  // kept to the end, as every counter is
}

void Scope::enter_slow() {
    if (!on_main()) {
        c_ = nullptr;
        return;
    }
    parent_ = g_top;
    g_top = this;
    excluded_start_ns_ = g_excluded_ns;
    start_ns_ = now_ns();
}

void Scope::leave_slow() {
    const uint64_t end_ns = now_ns();
    const uint64_t dt = end_ns - start_ns_;
    // Less the excluded time inside the scope (its children's shares are less theirs):
    // excluded scopes closed inside it, and the part of one still open that it covers.
    uint64_t excluded = g_excluded_ns - excluded_start_ns_;
    if (g_excluding.load(std::memory_order_relaxed) > 0) excluded += end_ns - std::max(start_ns_, g_excluded_open_ns);
    const uint64_t fdt = dt > excluded ? dt - excluded : 0;
    const uint64_t self_fdt = fdt > child_frame_ns_ ? fdt - child_frame_ns_ : 0;
    // Scope::enter_slow() enforces on_main(): main thread is the sole writer, so relaxed load+store
    // avoids 64-bit ldrexd/strexd atomic RMW loops on ARMv7 while remaining data-race-free.
    c_->calls.store(c_->calls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    c_->total_ns.store(c_->total_ns.load(std::memory_order_relaxed) + fdt, std::memory_order_relaxed);
    c_->self_ns.store(c_->self_ns.load(std::memory_order_relaxed) + self_fdt, std::memory_order_relaxed);
    if (c_->frame_serial != g_frame_serial) {
        c_->frame_serial = g_frame_serial;
        c_->frame_calls = c_->frame_total_ns = c_->frame_self_ns = 0;
        g_frame_counters.push_back(c_);
    }
    c_->frame_calls++;
    c_->frame_total_ns += fdt;
    c_->frame_self_ns += self_fdt;
    g_top = parent_;
    if (parent_) {
        parent_->child_frame_ns_ += fdt;
    } else {
        g_covered_ns += fdt;
        g_frame_covered_ns += fdt;
    }
}

Excluded::Excluded() {
    if (!on_main() && detail::g_main_set.load(std::memory_order_acquire)) return;
    active_ = true;
    start_ns_ = now_ns();
    if (g_excluding.fetch_add(1, std::memory_order_relaxed) == 0) g_excluded_open_ns = start_ns_;
}

Excluded::~Excluded() {
    if (!active_) return;
    if (g_excluding.fetch_sub(1, std::memory_order_relaxed) != 1) return;  // nested: the outermost counts
    const uint64_t dt = now_ns() - start_ns_;
    g_excluded_ns += dt;
    g_frame_excluded_ns += dt;
}

bool excluding() {
    if (!on_main() && detail::g_main_set.load(std::memory_order_acquire)) return false;
    return g_excluding.load(std::memory_order_relaxed) > 0;
}

double frame_excluded_seconds() { return double(g_frame_excluded_ns) * 1e-9; }

void frame_begin() {
    g_frame_excluded_ns = 0;
    g_frame_serial++;
    g_frame_counters.clear();
    g_frame_covered_ns = 0;
}

double frame_end(int frame, double work_ms, int top) {
    if (!enabled() || !on_main()) return 0;
    static const int env_top = read_env_top();
    if (env_top > 0) top = env_top;
    const double slow_ms = g_slow_ms.load(std::memory_order_relaxed);
    // Frame 0 (start-up, and the scopes before it) is in the "frame 0 end" profile.
    if (frame > 0 && work_ms >= slow_ms && g_slow_frames_logged < 200) {
        g_slow_frames_logged++;
        std::sort(g_frame_counters.begin(), g_frame_counters.end(),
                  [](Counter* a, Counter* b) { return a->frame_self_ns > b->frame_self_ns; });
        const double covered = double(g_frame_covered_ns) * 1e-6;
        RLOG("profile", "frame %d: %.1f ms of work; %.1f ms in timed scopes, %.1f ms outside "
             "them (the game's own code, the collector, untimed engine work); %zu counters, by self time:",
             frame, work_ms, covered, work_ms - covered, g_frame_counters.size());
        double rest_self = 0;
        uint64_t rest_calls = 0;
        for (size_t i = 0; i < g_frame_counters.size(); i++) {
            const Counter* c = g_frame_counters[i];
            if (int(i) < top)
                RLOG("profile", "  %8.2f ms self %8.2f ms total %7llu calls  %s", double(c->frame_self_ns) * 1e-6,
                     double(c->frame_total_ns) * 1e-6, (unsigned long long)c->frame_calls, c->name);
            else {
                rest_self += double(c->frame_self_ns) * 1e-6;
                rest_calls += c->frame_calls;
            }
        }
        if (int(g_frame_counters.size()) > top)
            RLOG("profile", "  %8.2f ms self %26llu calls  (%zu more counters)", rest_self, (unsigned long long)rest_calls,
                 g_frame_counters.size() - size_t(top));
    }
    const double covered_ms = double(g_frame_covered_ns) * 1e-6;
    g_frame_serial++;
    g_frame_counters.clear();
    g_frame_covered_ns = 0;
    return covered_ms;
}

Counter* counter(const char* name);

namespace {
struct ScriptCounterKey {
    const void* class_key;
    std::string message;
    bool operator==(const ScriptCounterKey& o) const {
        return class_key == o.class_key && message == o.message;
    }
};
struct ScriptCounterKeyHash {
    size_t operator()(const ScriptCounterKey& k) const noexcept {
        size_t h1 = std::hash<const void*>{}(k.class_key);
        size_t h2 = std::hash<std::string>{}(k.message);
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};
// Main-thread-only lazy cache of per-class script counters (guarded by on_main() before touch).
std::unordered_map<ScriptCounterKey, Counter*, ScriptCounterKeyHash> g_script_counters;
}  // namespace

Counter* script_counter(const void* class_key, const char* assembly_name, const char* class_name, const char* message) {
    if (!enabled() || !scripts_timed() || !on_main() || !class_key || !class_name || !message) return nullptr;
    ScriptCounterKey key{class_key, message};
    auto it = g_script_counters.find(key);
    if (it != g_script_counters.end()) return it->second;
    std::string label = "script: ";
    if (assembly_name && assembly_name[0]) {
        std::string_view asm_sv(assembly_name);
        if (asm_sv.size() > 4 && asm_sv.substr(asm_sv.size() - 4) == ".dll")
            asm_sv.remove_suffix(4);
        if (!asm_sv.empty()) {
            label.push_back('[');
            label.append(asm_sv.data(), asm_sv.size());
            label.append("] ");
        }
    }
    label.append(class_name);
    label.push_back('.');
    label.append(message);
    Counter* c = counter(label.c_str());
    g_script_counters.emplace(std::move(key), c);
    return c;
}

void log(const char* when, int top) {
    if (!enabled() || !detail::g_main_set.load()) return;
    std::vector<Counter*> all;
    for (Counter* c = g_counters.load(); c; c = c->next)
        if (c->calls.load()) all.push_back(c);
    std::sort(all.begin(), all.end(), [](Counter* a, Counter* b) { return a->self_ns.load() > b->self_ns.load(); });
    const double raw_wall = platform::process_age_ms() - g_started_ms;
    uint64_t excl_total = g_excluded_ns;
    if (g_excluding.load(std::memory_order_relaxed) > 0) {
        const uint64_t tnow = now_ns();
        if (tnow > g_excluded_open_ns) excl_total += tnow - g_excluded_open_ns;
    }
    const uint64_t excl_since_start =
        excl_total > g_excluded_at_start_ns ? excl_total - g_excluded_at_start_ns : 0;
    const double excl_ms = double(excl_since_start) * 1e-6;
    const double wall = raw_wall > excl_ms ? raw_wall - excl_ms : 0.0;
    const double covered = double(g_covered_ns) * 1e-6;
    RLOG("profile", "%s: %.0f ms since the profile started; %.0f ms in timed scopes, %.0f ms outside them (the game's own "
         "code, the collector and untimed engine work); %zu counters, by self time:",
         when, wall, covered, wall - covered, all.size());
    double rest_self = 0, rest_total = 0;
    uint64_t rest_calls = 0;
    for (size_t i = 0; i < all.size(); i++) {
        const Counter* c = all[i];
        const double self = double(c->self_ns.load()) * 1e-6, total = double(c->total_ns.load()) * 1e-6;
        const uint64_t calls = c->calls.load();
        if (int(i) < top) {
            RLOG("profile", "  %9.1f ms self %9.1f ms total %9llu calls %8.1f us/call  %s", self, total, (unsigned long long)calls,
                 calls ? total * 1000 / double(calls) : 0.0, c->name);
        } else {
            rest_self += self;
            rest_total += total;
            rest_calls += calls;
        }
    }
    if (int(all.size()) > top)
        RLOG("profile", "  %9.1f ms self %9.1f ms total %9llu calls  (%zu more counters)", rest_self, rest_total,
             (unsigned long long)rest_calls, all.size() - size_t(top));
    std::vector<Counter*> scripts;
    for (Counter* c : all)
        if (std::strncmp(c->name, "script: ", 8) == 0) scripts.push_back(c);
    if (!scripts.empty()) {
        std::sort(scripts.begin(), scripts.end(),
                  [](Counter* a, Counter* b) { return a->total_ns.load() > b->total_ns.load(); });
        const int script_top = std::min<int>(int(scripts.size()), 30);
        RLOG("profile", "%s: %zu script counters, top %d by total time:", when, scripts.size(), script_top);
        double s_rest_total = 0, s_rest_self = 0;
        uint64_t s_rest_calls = 0;
        for (size_t i = 0; i < scripts.size(); i++) {
            const Counter* c = scripts[i];
            const double self = double(c->self_ns.load()) * 1e-6, total = double(c->total_ns.load()) * 1e-6;
            const uint64_t calls = c->calls.load();
            if (int(i) < script_top) {
                RLOG("profile", "  %9.1f ms total %9.1f ms self %9llu calls %8.1f us/call  %s", total, self,
                     (unsigned long long)calls, calls ? total * 1000 / double(calls) : 0.0, c->name + 8);
            } else {
                s_rest_total += total;
                s_rest_self += self;
                s_rest_calls += calls;
            }
        }
        if (int(scripts.size()) > script_top)
            RLOG("profile", "  %9.1f ms total %9.1f ms self %9llu calls  (%zu more scripts)", s_rest_total, s_rest_self,
                 (unsigned long long)s_rest_calls, scripts.size() - size_t(script_top));
    }
}

bool write_tsv(const char* path) {
    if (!enabled()) return false;
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fprintf(f, "name\tcalls\ttotal_ms\tself_ms\n");
    for (Counter* c = g_counters.load(); c; c = c->next)
        if (c->calls.load())
            std::fprintf(f, "%s\t%llu\t%.3f\t%.3f\n", c->name, (unsigned long long)c->calls.load(), double(c->total_ns.load()) * 1e-6,
                         double(c->self_ns.load()) * 1e-6);
    return std::fclose(f) == 0;
}

void window_begin() {
    for (Counter* c = g_counters.load(); c; c = c->next) {
        c->window_calls = c->calls.load(std::memory_order_relaxed);
        c->window_total_ns = c->total_ns.load(std::memory_order_relaxed);
        c->window_self_ns = c->self_ns.load(std::memory_order_relaxed);
        c->window_excl_calls = c->window_excl_total_ns = c->window_excl_self_ns = 0;
    }
}

void window_exclude_frame() {
    for (Counter* c : g_frame_counters) {
        if (c->frame_serial != g_frame_serial) continue;
        c->window_excl_calls += c->frame_calls;
        c->window_excl_total_ns += c->frame_total_ns;
        c->window_excl_self_ns += c->frame_self_ns;
    }
}

bool write_window_tsv(const char* path, int first, int last, int frames, double work_ms, int excluded, int top) {
    if (!enabled()) return false;
    struct Row {
        const char* name;
        uint64_t calls;
        double total_ms, self_ms;
    };
    std::vector<Row> rows;
    for (Counter* c = g_counters.load(); c; c = c->next) {
        const uint64_t calls = c->calls.load() - c->window_calls - c->window_excl_calls;
        if (!calls) continue;
        rows.push_back({c->name, calls, double(c->total_ns.load() - c->window_total_ns - c->window_excl_total_ns) * 1e-6,
                        double(c->self_ns.load() - c->window_self_ns - c->window_excl_self_ns) * 1e-6});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.self_ms > b.self_ms; });
    const double n = frames > 0 ? double(frames) : 1.0;
    RLOG("profile", "frames %d-%d: %d frames (%d left out as load stalls), %.2f ms of work a frame; by self time, ms a frame:",
         first, last, frames, excluded, work_ms / n);
    for (size_t i = 0; i < rows.size() && int(i) < top; i++)
        RLOG("profile", "  %7.3f self %7.3f total %8.1f calls  %s", rows[i].self_ms / n, rows[i].total_ms / n,
             double(rows[i].calls) / n, rows[i].name);
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::fprintf(f, "# frames %d-%d: %d frames, %.3f ms of work; %d frames left out as load stalls\n", first, last, frames,
                 work_ms, excluded);
    std::fprintf(f, "name\tcalls\ttotal_ms\tself_ms\n");
    for (const Row& r : rows)
        std::fprintf(f, "%s\t%llu\t%.3f\t%.3f\n", r.name, (unsigned long long)r.calls, r.total_ms, r.self_ms);
    return std::fclose(f) == 0;
}

}  // namespace radical::profile

namespace {
struct CProfileScopeToken {
    alignas(radical::profile::Scope) unsigned char storage[sizeof(radical::profile::Scope)];
    bool active;
};
static_assert(sizeof(CProfileScopeToken) <= 64, "CProfileScopeToken exceeds 64-byte ABI buffer");
}  // namespace

extern "C" {

int radical_profile_is_enabled() {
    return (radical::profile::enabled() && radical::profile::on_main()) ? 1 : 0;
}

void* radical_profile_get_counter(const char* name) {
    return name ? static_cast<void*>(radical::profile::counter(name)) : nullptr;
}

void radical_profile_scope_enter(void* counter, void* token, size_t token_size) {
    if (!token || token_size < sizeof(CProfileScopeToken)) return;
    auto* t = static_cast<CProfileScopeToken*>(token);
    t->active = false;
    if (!counter) return;
    new (t->storage) radical::profile::Scope(static_cast<radical::profile::Counter*>(counter));
    t->active = true;
}

void radical_profile_scope_leave(void* token) {
    if (!token) return;
    auto* t = static_cast<CProfileScopeToken*>(token);
    if (!t->active) return;
    reinterpret_cast<radical::profile::Scope*>(t->storage)->~Scope();
    t->active = false;
}

}  // extern "C"
