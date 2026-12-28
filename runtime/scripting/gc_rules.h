// The GC rules that need no runtime: the frame slice's loop, and the
// difference between two samples of the allocation counter. Header-only, so tests/scripting/gc_rules_test.cpp checks
// them on the PC.
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace radical::gc {

// One frame's slice: the time it took, whether a collection was in progress (the collector had work), and whether it
// stopped because the GC is disabled.
struct SliceRun {
    double seconds = 0;
    bool busy = false;
    bool disabled = false;
};

// Steps the collector until no collection is in progress or the budget (seconds) is spent. step() is
// il2cpp_gc_collect_a_little: it marks a little, or starts or finishes a collection, and says whether one is still in
// progress. With the GC disabled (GarbageCollector.GCMode, il2cpp_gc_disable) Boehm does no work but still says a
// collection is in progress (bdwgc alloc.c, GC_collect_a_little), so the loop asks disabled() before each step and
// stops: polling would spend the whole budget for nothing.
template <class Now, class Disabled, class Step>
SliceRun run_slice(double budget, Now now, Disabled disabled, Step step) {
    SliceRun r;
    const double t0 = now();
    for (;;) {
        if (disabled()) {
            r.disabled = true;
            break;
        }
        if (!step()) break;
        r.busy = true;
        if (now() - t0 >= budget) break;
    }
    r.seconds = now() - t0;
    return r;
}

// Whether a scene transition should kick off a new incremental collection sweep. Returns true on the first transition,
// after at least min_frames frames since the last transition sweep, or when managed used bytes grew by at least
// min_delta_bytes since the last sweep (prevents double-sweeping when Resources.UnloadUnusedAssets() is immediately
// followed by LoadScene(Single)).
inline bool should_sweep_at_transition(bool has_prev, uint64_t frame, uint64_t last_frame, int64_t used_bytes,
                                       int64_t last_used_bytes, uint64_t min_frames = 30,
                                       int64_t min_delta_bytes = 1024 * 1024) {
    if (!has_prev) return true;
    if (frame >= last_frame && (frame - last_frame) >= min_frames) return true;
    if (used_bytes > last_used_bytes && (used_bytes - last_used_bytes) >= min_delta_bytes) return true;
    return false;
}

// Result of draining an incremental collection behind a scene transition or Resources.UnloadUnusedAssets().
struct TransitionSweep {
    double seconds = 0;
    int steps = 0;
    bool started = false;
    bool finished = false;
    bool disabled = false;
};

// Drains an in-progress incremental collection, or starts one via start() and drains it to completion using
// step() calls (il2cpp_gc_collect_a_little) capped by wall-clock time (max_seconds). Timed world stops
// stay within Boehm's configured stop limit up to max_prior_attempts before any fallback unbounded stop
// (GC_never_stop_func), avoiding a full unpaced stop that would starve audio.
template <class Now, class Disabled, class Start, class Step>
TransitionSweep run_transition_sweep(double max_seconds, Now now, Disabled disabled, Start start, Step step) {
    TransitionSweep r;
    if (disabled()) {
        r.disabled = true;
        return r;
    }
    const double t0 = now();
    bool in_progress = step();
    r.steps++;
    if (!in_progress) {
        if (disabled()) {
            r.disabled = true;
            r.seconds = now() - t0;
            return r;
        }
        start();
        r.started = true;
        in_progress = step();
        r.steps++;
    }
    while (in_progress) {
        if (disabled()) {
            r.disabled = true;
            break;
        }
        if (now() - t0 >= max_seconds) break;
        in_progress = step();
        r.steps++;
    }
    r.finished = !in_progress && !r.disabled;
    r.seconds = now() - t0;
    return r;
}

// Result of choosing an adaptive per-frame incremental GC budget.
struct AdaptiveSliceConfig {
    // Maximum slice on a light (fixed_steps == 0) frame; <= 0 leaves base_slice_s uncapped.
    double normal_cap_s = 0.0;
    // Frame work threshold above which the slice is capped to busy_cap_s.
    double warn_work_s = 0.018;
    // Frame work threshold above which the slice is deferred (0 s) until max_defer_frames.
    double defer_work_s = 0.022;
    // Cap applied on moderately heavy or fixed-step frames before deferral kicks in.
    double busy_cap_s = 0.0005;
    // Whether any fixed_steps > 0 frame is treated as busy (Vita's tight 30/60 FPS CPU budget).
    bool cap_on_fixed_step = false;
    // Defer completely on fixed_steps > 0 once frame work reaches this threshold.
    double fixed_defer_work_s = 0.018;
    // Guaranteed forward-progress slice once deferred_frames reaches max_defer_frames.
    double progress_slice_s = 0.0010;
    int max_defer_frames = 4;
};

inline AdaptiveSliceConfig default_adaptive_slice_config(bool vita) {
    AdaptiveSliceConfig cfg;
    if (vita) {
        cfg.normal_cap_s = 0.0020;       // 2.0 ms on light fixed=0 frames (down from 3.0 ms)
        cfg.warn_work_s = 0.015;         // 15 ms: cap to 0.5 ms
        cfg.defer_work_s = 0.018;        // 18 ms: defer until max_defer_frames
        cfg.busy_cap_s = 0.0005;         // 0.5 ms
        cfg.cap_on_fixed_step = true;    // fixed>=1 frames cap to 0.5 ms (or defer >= 15 ms)
        cfg.fixed_defer_work_s = 0.015;  // 15 ms with fixed>=1: defer
        cfg.progress_slice_s = 0.0010;   // 1.0 ms forced forward progress every 5th heavy frame
        cfg.max_defer_frames = 4;
    } else {
        cfg.normal_cap_s = 0.0;          // desktop: keep full build/game slice on light frames
        cfg.warn_work_s = 0.018;
        cfg.defer_work_s = 0.022;
        cfg.busy_cap_s = 0.0005;
        cfg.cap_on_fixed_step = false;
        cfg.fixed_defer_work_s = 0.018;
        cfg.progress_slice_s = 0.0010;
        cfg.max_defer_frames = 4;
    }
    return cfg;
}

// Chooses this frame's incremental GC time budget given how much CPU work the frame has already spent
// and how many FixedUpdate steps ran. Updates `deferred_frames` so consecutive heavy frames can defer
// or cap GC slices without starving collection progress indefinitely.
inline double choose_adaptive_slice(double base_slice_s, double frame_work_s, int fixed_steps, int& deferred_frames,
                                    const AdaptiveSliceConfig& cfg) {
    if (!(base_slice_s > 0.0)) {
        deferred_frames = 0;
        return 0.0;
    }
    const double normal = (cfg.normal_cap_s > 0.0 && cfg.normal_cap_s < base_slice_s) ? cfg.normal_cap_s : base_slice_s;
    const bool defer_now =
        frame_work_s >= cfg.defer_work_s || (cfg.cap_on_fixed_step && fixed_steps > 0 && frame_work_s >= cfg.fixed_defer_work_s);
    const bool cap_now = !defer_now && (frame_work_s >= cfg.warn_work_s || (cfg.cap_on_fixed_step && fixed_steps > 0));
    if (!defer_now && !cap_now) {
        deferred_frames = 0;
        return normal;
    }
    if (cfg.max_defer_frames > 0 && deferred_frames >= cfg.max_defer_frames) {
        deferred_frames = 0;
        const double prog = cfg.progress_slice_s < base_slice_s ? cfg.progress_slice_s : base_slice_s;
        return prog > 0.0 ? prog : normal;
    }
    deferred_frames++;
    if (defer_now) return 0.0;
    return cfg.busy_cap_s < normal ? cfg.busy_cap_s : normal;
}

// How far a byte counter moved since base, which then moves to the sample. The counter is unsigned and wraps, so the
// difference is taken modulo its range. A sample below base (half the range or more "ahead") can't be an advance: it
// counts nothing, and base stays at the last good sample, so the next sample counts from there. GC_get_total_bytes
// read outside the collector's lock can be such a sample (a collection moves bytes from one of its two counters into
// the other); read under the lock it can't, so this only guards the reading.
template <class U>
U counter_advance(U& base, U sample) {
    const U d = U(sample - base);
    if (d > std::numeric_limits<U>::max() / 2) return 0;
    base = sample;
    return d;
}

// Memory-pressure guard for opt-in pausing of automatic GC during bulk scene deserialization
// (RADICAL_GC_PAUSE_SCENE_LOAD=1). Allows load_scene() to skip mid-load GC pauses while
// re-enabling GC early if heap growth or kernel free memory crosses a safe threshold.
struct SceneLoadPauseConfig {
    // Release the pause early if GC heap size grows by at least this many bytes during the load (0 disables cap).
    // When > 0, entering the pause requires a usable heap-size query (>= 0).
    int64_t max_heap_growth_bytes = 0;
    // Release the pause early (or skip entering) if the platform GC free-memory probe reports fewer than this many
    // bytes (SIZE_MAX from an unprobed platform always passes).
    size_t min_free_headroom_bytes = 0;
};

inline SceneLoadPauseConfig default_scene_load_pause_config(bool vita) {
    SceneLoadPauseConfig cfg;
    if (vita) {
        cfg.max_heap_growth_bytes = 32LL * 1024 * 1024;   // 32 MiB growth cap during one scene load
        cfg.min_free_headroom_bytes = 28u * 1024 * 1024;  // 28 MiB kernel user free memory (8 MiB above 20 MiB reserve)
    } else {
        cfg.max_heap_growth_bytes = 128LL * 1024 * 1024;  // 128 MiB on desktop
        cfg.min_free_headroom_bytes = 28u * 1024 * 1024;
    }
    return cfg;
}

inline bool should_enter_scene_load_pause(int64_t start_heap_bytes, size_t free_headroom_bytes,
                                          const SceneLoadPauseConfig& cfg) {
    if (cfg.max_heap_growth_bytes > 0 && start_heap_bytes < 0) return false;
    if (free_headroom_bytes != std::numeric_limits<size_t>::max() &&
        free_headroom_bytes < cfg.min_free_headroom_bytes) {
        return false;
    }
    return true;
}

inline bool should_release_scene_load_pause(int64_t current_heap_bytes, int64_t start_heap_bytes,
                                            size_t free_headroom_bytes, const SceneLoadPauseConfig& cfg) {
    if (free_headroom_bytes != std::numeric_limits<size_t>::max() &&
        free_headroom_bytes < cfg.min_free_headroom_bytes) {
        return true;
    }
    if (cfg.max_heap_growth_bytes > 0) {
        if (current_heap_bytes < 0) return true;
        if (current_heap_bytes > start_heap_bytes &&
            (current_heap_bytes - start_heap_bytes) >= cfg.max_heap_growth_bytes) {
            return true;
        }
    }
    return false;
}

// Shared state across nested scene-load pause scopes so both outer and nested scopes enforce
// check_pressure() against the active pause and balance disable/enable exactly 1:1.
struct SceneLoadPauseState {
    int depth = 0;
    bool active = false;
    int64_t start_heap_bytes = -1;
};

// Header-only RAII controller for scene-load GC pausing, parameterized on runtime callbacks so unit tests
// can verify balanced enter/exit across nesting, early return, and memory-pressure release without Boehm.
template <class DisableFn, class EnableFn, class HeapSizeFn, class FreeHeadroomFn>
class SceneLoadPauseController {
public:
    SceneLoadPauseController(SceneLoadPauseState& state, bool enabled, const SceneLoadPauseConfig& cfg,
                             DisableFn disable_fn, EnableFn enable_fn, HeapSizeFn heap_size_fn,
                             FreeHeadroomFn free_headroom_fn)
        : state_(state),
          cfg_(cfg),
          disable_fn_(disable_fn),
          enable_fn_(enable_fn),
          heap_size_fn_(heap_size_fn),
          free_headroom_fn_(free_headroom_fn) {
        if (!enabled) return;
        if (state_.depth == 0) {
            const int64_t start_heap = heap_size_fn_();
            const size_t headroom = free_headroom_fn_();
            if (!should_enter_scene_load_pause(start_heap, headroom, cfg_)) return;
            state_.start_heap_bytes = start_heap;
            state_.active = true;
            state_.depth = 1;
            participating_ = true;
            disable_fn_();
        } else {
            state_.depth++;
            participating_ = true;
        }
    }

    ~SceneLoadPauseController() {
        if (!participating_) return;
        participating_ = false;
        if (state_.depth > 0) state_.depth--;
        if (state_.depth == 0) {
            state_.start_heap_bytes = -1;
            if (state_.active) {
                state_.active = false;
                enable_fn_();
            }
        }
    }

    SceneLoadPauseController(const SceneLoadPauseController&) = delete;
    SceneLoadPauseController& operator=(const SceneLoadPauseController&) = delete;

    bool paused() const { return participating_ && state_.active; }

    // Checks heap growth / free-RAM headroom and releases the GC pause early if memory gets tight,
    // whether called on the outer scope or any nested scope. Returns true if this call released it.
    bool check_pressure() {
        if (!participating_ || !state_.active) return false;
        const int64_t now_heap = heap_size_fn_();
        const size_t headroom = free_headroom_fn_();
        if (!should_release_scene_load_pause(now_heap, state_.start_heap_bytes, headroom, cfg_)) return false;
        state_.active = false;
        enable_fn_();
        return true;
    }

    // Explicitly ends the shared pause immediately (even when nested inside an outer scope) so
    // managed callbacks about to execute never run with GC disabled. Idempotent; destructor stays balanced.
    void release() {
        if (!participating_) return;
        participating_ = false;
        if (state_.depth > 0) state_.depth--;
        if (state_.active) {
            state_.active = false;
            enable_fn_();
        }
        if (state_.depth == 0) state_.start_heap_bytes = -1;
    }

private:
    SceneLoadPauseState& state_;
    SceneLoadPauseConfig cfg_;
    DisableFn disable_fn_;
    EnableFn enable_fn_;
    HeapSizeFn heap_size_fn_;
    FreeHeadroomFn free_headroom_fn_;
    bool participating_ = false;
};

}  // namespace radical::gc
