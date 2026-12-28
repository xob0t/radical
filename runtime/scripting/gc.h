// The incremental GC's work at the end of a frame, as Unity's player does it.
//
// A game built with Unity's incremental GC (IL2CPP's write barriers, Boehm's incremental mode) marks in small steps
// instead of stopping the world for the whole mark. Boehm takes those steps when a thread allocates; Unity's player also
// gives the collector a slice of time after each frame's work (GarbageCollector.incrementalTimeSliceNanoseconds, the
// build's time slice by default), so most of the marking happens between frames, and a collection that is due starts
// there rather than in the middle of a frame's scripts.
//
// frame_slice() does that: while a collection is in progress (or one is due and starts), il2cpp_gc_collect_a_little
// until the slice is spent. It does nothing when the runtime's GC isn't incremental, or when the IL2CPP API lacks the
// calls (an older GameAssembly), and stops at once while the game has the GC disabled: Boehm then does no work but
// still says a collection is in progress, so polling would spend the whole slice for nothing.
//
// RADICAL_GC_FRAME_SLICE=<ms> (or alias RADICAL_GC_SLICE_MS=<ms>) pins the slice (0 turns it off); unset, it uses
// the build's time slice (il2cpp_gc_get_max_time_slice_ns: 3 ms in Unity's default and in Radical's builds), adapted
// to each frame's work and fixed-step load (RADICAL_GC_ADAPTIVE=0 disables adaptation).
//
// The slice is checked between calls, so it can be overrun by one call: a call marks a little (Boehm's GC_RATE steps),
// or runs a whole stop of the world, a collection's start or its end (a few ms on the Vita with dn2cpp's small roots),
// and nothing inside Boehm can cut one short.
#pragma once

#include <cstddef>
#include <cstdint>

namespace radical::gc {

// Optional probe returning free kernel/OS memory available to Boehm GC heap expansion (e.g. Vita's
// kernel user free bytes, NOT the native TLSF C-heap pool). Used by SceneLoadPauseScope to skip or
// release GC pausing under memory pressure.
using FreeHeapProbe = size_t (*)();
void set_free_heap_probe(FreeHeapProbe fn);

// Opt-in RAII scope (enabled only when RADICAL_GC_PAUSE_SCENE_LOAD=1) that temporarily disables
// automatic/incremental GC during bulk scene deserialization (assets::load_scene), while preserving
// memory headroom via periodic check_pressure() checks across both outer and nested scopes. Call
// release() before running managed callbacks (OnAfterDeserialize/OnEnable/Awake); destruction also
// guarantees a balanced re-enable on early return.
class SceneLoadPauseScope {
public:
    SceneLoadPauseScope();
    ~SceneLoadPauseScope();
    SceneLoadPauseScope(const SceneLoadPauseScope&) = delete;
    SceneLoadPauseScope& operator=(const SceneLoadPauseScope&) = delete;

    // Periodically called during bulk load; re-enables GC early if heap growth or free RAM gets tight.
    void check_pressure();
    // Explicitly ends this scope's participation early (e.g. before managed callbacks run).
    void release();
    bool paused() const;

private:
    bool participating_ = false;
};

// Called once a frame, after the frame's scripts and rendering and before its work time is taken, on the thread that
// runs managed code. When frame_work_seconds >= 0 and no explicit slice override is active, caps/defers the slice on
// heavy or fixed-step frames while guaranteeing forward progress via a bounded deferral cap.
void frame_slice(double frame_work_seconds = -1.0, int fixed_steps = 0);

// Called at natural transition points (Resources.UnloadUnusedAssets() and after unloading scenes in LoadScene(Single))
// to reclaim dead scene garbage incrementally before the next scene allocates, keeping timed world stops within the
// collector's incremental time limit (up to max_prior_attempts before any fallback unbounded stop) so audio is not
// starved. Set RADICAL_GC_TRANSITION=0 to disable.
void collect_at_transition(const char* where);

// The time frame_slice took since the last call, in seconds; how many of its calls did collector work (found a
// collection in progress); and how many found the GC disabled (GarbageCollector.GCMode), and so did nothing.
struct SliceFigures {
    double seconds = 0;
    int busy_slices = 0;
    int disabled_slices = 0;
};
SliceFigures take_slices();

}  // namespace radical::gc
