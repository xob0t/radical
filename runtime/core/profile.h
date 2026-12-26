// Where the main thread's time goes, by named counter: an opt-in profile for start-up and other
// long stretches (RADICAL_PROFILE=1). Each counter has its calls, its total time and its self time
// (less the counters timed inside it). The icall binder times every implemented icall under its
// own name when the profile is on (scripting/icalls.h), and asset loads are timed by class. What no
// counter covers is the game's own code (IL2CPP's output), the collector and the engine's untimed
// work; profile::log reports it as the rest of the wall time.
//
// Off (the default), nothing is timed: icalls are bound to their implementations directly and a
// Scope is one load of a flag.
#pragma once

#include <atomic>
#include <cstdint>

namespace radical::profile {

struct Counter {
    explicit Counter(const char* name);
    const char* name;
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> total_ns{0}, self_ns{0};
    Counter* next = nullptr;
    // The current frame's share (frame_end), kept on the main thread alone.
    uint64_t frame_serial = 0, frame_calls = 0, frame_total_ns = 0, frame_self_ns = 0;
    // The figures when the frame window began (window_begin), kept on the main thread alone.
    uint64_t window_calls = 0, window_total_ns = 0, window_self_ns = 0;
    // The window's frames left out (window_exclude_frame), kept on the main thread alone.
    uint64_t window_excl_calls = 0, window_excl_total_ns = 0, window_excl_self_ns = 0;
};

namespace detail {
extern std::atomic<bool> g_main_set;
extern std::atomic<bool> g_enabled;
extern std::atomic<uint8_t> g_profile_state;  // 0: unset, 1: off, 2: on
#if defined(__vita__)
extern std::atomic<uintptr_t> g_main_stack_lo;
extern std::atomic<uintptr_t> g_main_stack_size;
#endif
bool read_env_enabled();
bool on_main_slow();
}  // namespace detail

// Whether the profile times each icall under its own name (RADICAL_PROFILE_ICALLS, default 1). The wrapper costs a
// few microseconds a call on the PS Vita, so a frame of a thousand icalls reads several ms slower than it runs; with
// RADICAL_PROFILE_ICALLS=0 icalls are bound directly and their time counts in their callers' (the scripts') self time.
bool icalls_timed();
// Whether the profile times each MonoBehaviour callback under its own script counter (RADICAL_PROFILE_SCRIPTS,
// default 1). With RADICAL_PROFILE_SCRIPTS=0 per-script Scopes are skipped while phase counters remain active.
bool scripts_timed();
// Whether RADICAL_PROFILE is 1. Before set_main_thread() runs this reads the environment directly
// (so early calls before a host's setenv loop don't latch false); set_main_thread() latches the
// value into g_profile_state so hot-path checks are a single relaxed load with no memory barrier.
inline bool enabled() {
    const uint8_t st = detail::g_profile_state.load(std::memory_order_relaxed);
    if (__builtin_expect(st != 0, 1)) return st == 2;
    return detail::read_env_enabled();
}
// Records the calling thread as the main thread (the hosts' game thread, before the engine starts)
// and latches RADICAL_PROFILE / RADICAL_PROFILE_SLOW_MS. Always records the main thread id (for
// on_main() / UnityEngine.Object::CurrentThreadIsMainThread and Excluded / excluding()); when
// RADICAL_PROFILE=1, scopes on this thread are timed from here. Scopes on other threads aren't timed.
void set_main_thread();
// True if set_main_thread() has been called and the calling thread is that main thread.
// Inlined on hot paths: set_main_thread() runs at startup before workers spawn, so relaxed loads
// avoid dmb ish barriers on every icall. On PS Vita, checks the calling thread's stack pointer
// against the main thread's disjoint kernel stack bounds (zero syscalls, falling back to
// sceKernelGetThreadId only if stack bounds were unavailable).
inline bool on_main() {
#if defined(__vita__)
    const uintptr_t sz = detail::g_main_stack_size.load(std::memory_order_relaxed);
    if (__builtin_expect(sz != 0, 1)) {
        char anchor;
        return (reinterpret_cast<uintptr_t>(&anchor) - detail::g_main_stack_lo.load(std::memory_order_relaxed)) < sz;
    }
#endif
    if (!detail::g_main_set.load(std::memory_order_relaxed)) return false;
    return detail::on_main_slow();
}
// True once set_main_thread() has been called.
inline bool main_thread_set() { return detail::g_main_set.load(std::memory_order_acquire); }
// A counter of this name, made on first use and kept to the end (a name made at run time, such as an
// asset class's, is copied).
Counter* counter(const char* name);

// Lazily creates and caches a per-MonoBehaviour-class script counter on the main thread, keyed by
// `(class_key, message)` so distinct classes with the same full name in different assemblies never
// share a slot. Counter name is `"script: [<assembly>] <class_name>.<message>"` (with trailing ".dll"
// stripped, or `"script: <class_name>.<message>"` when `assembly_name` is empty). Returns null when
// profiling is off, when called off the main thread, or when required arguments are null.
//
// Scope limitation: this breakdown only instruments callbacks the player dispatches: its tick loop
// (`FixedUpdate`, `Update`, `LateUpdate`) and the activation messages (`Awake`, `OnEnable`,
// `OnDisable`, `Start`, wherever they run: scene loads, SetActive, Instantiate). Direct C# calls (e.g. `B.Update()`), `SendMessage`,
// and a coroutine's initial `MoveNext()` stay attributed to their caller rather than creating separate
// script counters.
Counter* script_counter(const void* class_key, const char* assembly_name, const char* class_name, const char* message);

// Times the scope under `c` (nothing if `c` is null or the profile is off).
class Scope {
public:
    explicit Scope(Counter* c) : c_(c), parent_(nullptr) {
        if (__builtin_expect(!c_ || !enabled(), 1)) {
            c_ = nullptr;
            return;
        }
        enter_slow();
    }
    ~Scope() {
        if (__builtin_expect(c_ != nullptr, 0)) leave_slow();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    void enter_slow();
    void leave_slow();
    Counter* c_;
    Scope* parent_;
    uint64_t start_ns_ = 0, child_ns_ = 0;
    // For the frame's share: the excluded time when it began, and its children's time less theirs.
    uint64_t excluded_start_ns_ = 0, child_frame_ns_ = 0;
};

// Test tooling inside a frame (the screenshots' read-back and encoding), on the main thread: its time
// is left out of every per-frame figure, so they all share the frame's boundaries. The frame's work
// (player::stats, work_ms) is less it; the GXM columns (gpu_wait_ms, the blocks, the clears) leave out
// what happens inside it; and in the slow-frame profile (frame_end) a scope's share of the frame is less
// the excluded time inside it. Works with the profile off. Scopes nest.
class Excluded {
public:
    Excluded();
    ~Excluded();
    Excluded(const Excluded&) = delete;
    Excluded& operator=(const Excluded&) = delete;

private:
    uint64_t start_ns_ = 0;
    bool active_ = false;
};
// Whether an Excluded scope is open (on the main thread).
bool excluding();
// The excluded time since the frame began (frame_begin). Called at the frame's end.
double frame_excluded_seconds();

// Logs the counters by self time, the most first (at most `top` of them, and the rest summed), and
// the wall time since the profile started that no counter covered on the main thread. `when` names
// the moment ("frame 0 end").
void log(const char* when, int top = 40);
// Called by the player as each frame's work begins (where its work time starts): the frame's figures
// start from here, so time between frames counts in none of them.
void frame_begin();
// Called by the player at each frame's end with the frame's work time (less the excluded time). A
// frame whose work took at least RADICAL_PROFILE_SLOW_MS (default 50) gets its own breakdown in the
// log, the first 200 such frames after frame 0 (whose start-up "frame 0 end" covers): the frame's
// time in timed scopes and outside them, and its counters by self time (at most `top`). So a slow
// frame's icalls, asset loads and engine phases can be told from the game's code. Returns the frame's
// time in timed scopes, in ms (0 with the profile off).
double frame_end(int frame, double work_ms, int top = 12);
// Writes every counter as a TSV (name, calls, total ms, self ms); false if it can't.
bool write_tsv(const char* path);
// A frame window's profile (RADICAL_PROFILE_WINDOW, player/stats.cpp): window_begin() notes every
// counter's figures, window_exclude_frame() (before frame_end) leaves the current frame's share out
// (a load stall), and write_window_tsv() writes what each counter gained since then, in profile.tsv's
// columns, after a `#` line with the window's kept frames and their summed work time (so the time
// outside timed scopes is that sum less every counter's self time), and logs the `top` counters by
// self time in ms per frame. Main thread only.
void window_begin();
void window_exclude_frame();
bool write_window_tsv(const char* path, int first, int last, int frames, double work_ms, int excluded, int top = 40);

}  // namespace radical::profile
