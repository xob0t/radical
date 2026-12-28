#include "scripting/gc.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "core/log.h"
#include "core/platform.h"
#include "scripting/gc_rules.h"
#include "scripting/il2cpp_api.h"

namespace radical::gc {

namespace {

bool g_inited = false;
bool g_incremental = false;
bool g_transition_enabled = true;
bool g_adaptive_enabled = true;
bool g_has_override = false;
double g_override_slice = 0;  // seconds, when RADICAL_GC_FRAME_SLICE / RADICAL_GC_SLICE_MS overrides the runtime setting
int g_deferred_frames = 0;
uint64_t g_frame_counter = 0;
bool g_has_transition = false;
uint64_t g_last_transition_frame = 0;
int64_t g_last_transition_used = 0;
SliceFigures g_figures;
std::atomic<FreeHeapProbe> g_free_heap_probe{nullptr};
SceneLoadPauseState g_scene_load_pause_state;

// Opt-in only (RADICAL_GC_PAUSE_SCENE_LOAD=1): Boehm GC_dont_gc suppresses collections completely
// while held, so leaving GC enabled by default avoids OOM risk on unexpectedly large single
// allocations while USE_PTHREAD_LOCKS eliminates the Vita spin-lock livelock unconditionally.
bool scene_load_pause_enabled() {
    const char* e = std::getenv("RADICAL_GC_PAUSE_SCENE_LOAD");
    return e && std::strcmp(e, "1") == 0;
}

int64_t query_gc_heap_size() {
    if (!il2cpp::il2cpp_gc_get_heap_size) return -1;
    const int64_t sz = il2cpp::il2cpp_gc_get_heap_size();
    return sz >= 0 ? sz : -1;
}

size_t query_free_headroom() {
    if (FreeHeapProbe fn = g_free_heap_probe.load(std::memory_order_acquire)) return fn();
    return std::numeric_limits<size_t>::max();
}

const SceneLoadPauseConfig& scene_load_pause_config() {
#if defined(__vita__)
    constexpr bool kIsVita = true;
#else
    constexpr bool kIsVita = false;
#endif
    static const SceneLoadPauseConfig kCfg = default_scene_load_pause_config(kIsVita);
    return kCfg;
}

// RADICAL_GC_BARRIER_BENCH=<stores>: once, at the first frame, times that many reference stores into an uncollectable
// block through il2cpp_gc_wbarrier_set_field (the store and its write barrier), and as many plain stores through a
// call of the same shape, and logs the cost of each. Run with the GC incremental and not (DN2CPP_GC_INCREMENTAL=0 on
// dn2cpp builds), the difference is what marking a page dirty costs.
void barrier_bench() {
    const char* e = std::getenv("RADICAL_GC_BARRIER_BENCH");
    if (!e || !*e) return;
    const long n = std::strtol(e, nullptr, 10);
    if (n <= 0 || !il2cpp::il2cpp_gc_wbarrier_set_field || !il2cpp::il2cpp_gc_alloc_fixed) return;
    constexpr int kSlots = 64;
    void** slots = static_cast<void**>(il2cpp::il2cpp_gc_alloc_fixed(kSlots * sizeof(void*)));
    void* values[2] = {il2cpp::il2cpp_gc_alloc_fixed(16), il2cpp::il2cpp_gc_alloc_fixed(16)};
    if (!slots || !values[0] || !values[1]) return;
    static void (*volatile plain)(Il2CppObject*, void**, void*) = [](Il2CppObject*, void** slot, void* v) { *slot = v; };
    auto run = [&](void (*store)(Il2CppObject*, void**, void*)) {
        const double t0 = platform::now();
        for (long i = 0; i < n; ++i) store(nullptr, &slots[i & (kSlots - 1)], values[i & 1]);
        return (platform::now() - t0) * 1e9 / double(n);
    };
    const double plain_ns = run(plain);
    const double barrier_ns = run(il2cpp::il2cpp_gc_wbarrier_set_field);
    const bool incremental = il2cpp::il2cpp_gc_is_incremental && il2cpp::il2cpp_gc_is_incremental();
    RLOG("gc", "barrier bench: %ld stores: %.2f ns each with the write barrier, %.2f ns plain (the GC %s)", n,
         barrier_ns, plain_ns, incremental ? "incremental" : "not incremental");
}

void init() {
    g_inited = true;
    barrier_bench();
    const bool calls = il2cpp::il2cpp_gc_is_incremental && il2cpp::il2cpp_gc_collect_a_little &&
                       il2cpp::il2cpp_gc_get_max_time_slice_ns && il2cpp::il2cpp_gc_is_disabled;
    if (!calls) {
        RLOG("gc", "frame slice: off (the IL2CPP API has no incremental GC calls)");
        return;
    }
    if (!il2cpp::il2cpp_gc_is_incremental()) {
        RLOG("gc", "frame slice: off (the GC isn't incremental: each collection stops the world for its whole mark)");
        return;
    }
    g_incremental = true;
    const double build_ms = double(il2cpp::il2cpp_gc_get_max_time_slice_ns()) / 1e6;
    double ms = build_ms;
    const char* slice_env_name = "RADICAL_GC_FRAME_SLICE";
    const char* slice_env = std::getenv("RADICAL_GC_FRAME_SLICE");
    if (!slice_env || !*slice_env) {
        slice_env_name = "RADICAL_GC_SLICE_MS";
        slice_env = std::getenv("RADICAL_GC_SLICE_MS");
    }
    if (slice_env && *slice_env) {
        char* end = nullptr;
        const double v = std::strtod(slice_env, &end);
        if (end == slice_env || *end || !(v >= 0) || v > 100) {
            RWARN("gc", "%s=%s: not a number of ms from 0 to 100; using the build's %.1f ms", slice_env_name,
                  slice_env, build_ms);
        } else {
            g_has_override = true;
            g_override_slice = v / 1000.0;
            ms = v;
        }
    }
    if (const char* e = std::getenv("RADICAL_GC_ADAPTIVE"); e && std::strcmp(e, "0") == 0) {
        g_adaptive_enabled = false;
    }
    if (const char* e = std::getenv("RADICAL_GC_TRANSITION"); e && std::strcmp(e, "0") == 0) {
        g_transition_enabled = false;
    }
    const bool adaptive = g_adaptive_enabled && !g_has_override;
    RLOG("gc", "incremental GC, time slice %.1f ms; frame slice %s%.1f ms%s; transition sweep %s", build_ms,
         ms > 0 ? "" : "off, ", ms, adaptive ? " (adaptive)" : "", g_transition_enabled ? "on" : "off");
}

}  // namespace

void frame_slice(double frame_work_seconds, int fixed_steps) {
    if (!g_inited) init();
    g_frame_counter++;
    if (!g_incremental) return;
    // Re-read il2cpp_gc_get_max_time_slice_ns() unless RADICAL_GC_FRAME_SLICE / RADICAL_GC_SLICE_MS overrides it, so
    // runtime changes to GarbageCollector.incrementalTimeSliceNanoseconds take effect.
    double slice = g_has_override ? g_override_slice : double(il2cpp::il2cpp_gc_get_max_time_slice_ns()) / 1e9;
    if (!g_has_override && g_adaptive_enabled && frame_work_seconds >= 0.0) {
#if defined(__vita__)
        constexpr bool kIsVita = true;
#else
        constexpr bool kIsVita = false;
#endif
        static const AdaptiveSliceConfig kCfg = default_adaptive_slice_config(kIsVita);
        slice = choose_adaptive_slice(slice, frame_work_seconds, fixed_steps, g_deferred_frames, kCfg);
    }
    if (slice <= 0) return;
    // Each call marks a little (Boehm's GC_collect_a_little: GC_RATE steps), or starts a collection that is due, or
    // finishes one, and says whether one is still in progress. A call that finds none due returns at once. With the GC
    // disabled the slice stops at once (gc_rules.h, run_slice).
    const SliceRun r = run_slice(
        slice, [] { return platform::now(); }, [] { return il2cpp::il2cpp_gc_is_disabled(); },
        [] { return il2cpp::il2cpp_gc_collect_a_little() != 0; });
    if (!r.busy) g_deferred_frames = 0;
    g_figures.seconds += r.seconds;
    if (r.busy) g_figures.busy_slices++;
    if (r.disabled) g_figures.disabled_slices++;
}

void collect_at_transition(const char* where) {
    if (!g_inited) init();
    if (!g_incremental || !g_transition_enabled) return;
    if (!il2cpp::il2cpp_gc_start_incremental_collection || !il2cpp::il2cpp_gc_collect_a_little ||
        !il2cpp::il2cpp_gc_is_disabled) {
        return;
    }
    if (il2cpp::il2cpp_gc_is_disabled()) return;
    const int64_t used_before = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : 0;
    if (!should_sweep_at_transition(g_has_transition, g_frame_counter, g_last_transition_frame, used_before,
                                    g_last_transition_used)) {
        return;
    }
    // Drain incrementally under a wall-clock cap so timed world stops respect Boehm's stop limit (up to
    // max_prior_attempts before any fallback unbounded GC_never_stop_func stop) and audio does not starve.
    // Temporarily raise Boehm's GC_rate during the sweep: after an abandoned timed stop, bdwgc sets GC_deficit to
    // the iterations already done, and calling GC_collect_a_little at the gameplay rate (4) would spend thousands of
    // calls paying back GC_deficit without marking.
    constexpr double kMaxTransitionSeconds = 0.25;
    constexpr int32_t kTransitionRate = 128;
    struct RateGuard {
        int32_t prev = 0;
        explicit RateGuard(int32_t target) {
            if (il2cpp::radical_gc_set_rate) prev = il2cpp::radical_gc_set_rate(target);
        }
        ~RateGuard() {
            if (il2cpp::radical_gc_set_rate && prev > 0) il2cpp::radical_gc_set_rate(prev);
        }
    } rate_guard(kTransitionRate);
    const TransitionSweep r = run_transition_sweep(
        kMaxTransitionSeconds, [] { return platform::now(); },
        [] { return il2cpp::il2cpp_gc_is_disabled(); },
        [] { il2cpp::il2cpp_gc_start_incremental_collection(); },
        [] { return il2cpp::il2cpp_gc_collect_a_little() != 0; });
    const int64_t used_after = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : 0;
    const int64_t heap_after = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : 0;
    g_has_transition = true;
    g_last_transition_frame = g_frame_counter;
    g_last_transition_used = used_after;
    RLOG("gc", "transition (%s): %.2f ms (%d steps%s), used %.1f -> %.1f MiB (heap %.1f MiB)",
         where ? where : "scene", r.seconds * 1000.0, r.steps, r.finished ? "" : ", partial",
         double(used_before) / 1048576.0, double(used_after) / 1048576.0, double(heap_after) / 1048576.0);
}

void set_free_heap_probe(FreeHeapProbe fn) {
    g_free_heap_probe.store(fn, std::memory_order_release);
}

SceneLoadPauseScope::SceneLoadPauseScope() {
    if (!scene_load_pause_enabled()) return;
    if (!il2cpp::il2cpp_gc_disable || !il2cpp::il2cpp_gc_enable) return;
    if (g_scene_load_pause_state.depth == 0) {
        const int64_t start_heap = query_gc_heap_size();
        const size_t headroom = query_free_headroom();
        if (!should_enter_scene_load_pause(start_heap, headroom, scene_load_pause_config())) return;
        g_scene_load_pause_state.start_heap_bytes = start_heap;
        g_scene_load_pause_state.active = true;
        g_scene_load_pause_state.depth = 1;
        participating_ = true;
        il2cpp::il2cpp_gc_disable();
    } else {
        g_scene_load_pause_state.depth++;
        participating_ = true;
    }
}

SceneLoadPauseScope::~SceneLoadPauseScope() {
    if (!participating_) return;
    participating_ = false;
    if (g_scene_load_pause_state.depth > 0) g_scene_load_pause_state.depth--;
    if (g_scene_load_pause_state.depth == 0) {
        g_scene_load_pause_state.start_heap_bytes = -1;
        if (g_scene_load_pause_state.active) {
            g_scene_load_pause_state.active = false;
            if (il2cpp::il2cpp_gc_enable) il2cpp::il2cpp_gc_enable();
        }
    }
}

bool SceneLoadPauseScope::paused() const { return participating_ && g_scene_load_pause_state.active; }

void SceneLoadPauseScope::release() {
    if (!participating_) return;
    participating_ = false;
    if (g_scene_load_pause_state.depth > 0) g_scene_load_pause_state.depth--;
    if (g_scene_load_pause_state.active) {
        g_scene_load_pause_state.active = false;
        if (il2cpp::il2cpp_gc_enable) il2cpp::il2cpp_gc_enable();
    }
    if (g_scene_load_pause_state.depth == 0) g_scene_load_pause_state.start_heap_bytes = -1;
}

void SceneLoadPauseScope::check_pressure() {
    if (!participating_ || !g_scene_load_pause_state.active) return;
    const int64_t now_heap = query_gc_heap_size();
    const size_t headroom = query_free_headroom();
    if (!should_release_scene_load_pause(now_heap, g_scene_load_pause_state.start_heap_bytes, headroom,
                                         scene_load_pause_config())) {
        return;
    }
    const int64_t start_heap = g_scene_load_pause_state.start_heap_bytes;
    g_scene_load_pause_state.active = false;
    if (il2cpp::il2cpp_gc_enable) il2cpp::il2cpp_gc_enable();
    RLOG("gc", "scene-load GC pause released early under memory pressure (heap %.1f -> %.1f MiB)",
         double(start_heap) / 1048576.0, double(now_heap) / 1048576.0);
}

SliceFigures take_slices() {
    SliceFigures f = g_figures;
    g_figures = {};
    return f;
}

}  // namespace radical::gc
