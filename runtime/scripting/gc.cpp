#include "scripting/gc.h"

#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "core/platform.h"
#include "scripting/gc_rules.h"
#include "scripting/il2cpp_api.h"

namespace radical::gc {

namespace {

bool g_inited = false;
bool g_incremental = false;
bool g_has_override = false;
double g_override_slice = 0;  // seconds, when RADICAL_GC_FRAME_SLICE overrides the runtime setting
SliceFigures g_figures;

void init() {
    g_inited = true;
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
    if (const char* e = std::getenv("RADICAL_GC_FRAME_SLICE"); e && *e) {
        char* end = nullptr;
        const double v = std::strtod(e, &end);
        if (end == e || *end || !(v >= 0) || v > 100) {
            RWARN("gc", "RADICAL_GC_FRAME_SLICE=%s: not a number of ms from 0 to 100; using the build's %.1f ms", e,
                  build_ms);
        } else {
            g_has_override = true;
            g_override_slice = v / 1000.0;
            ms = v;
        }
    }
    RLOG("gc", "incremental GC, time slice %.1f ms; frame slice %s%.1f ms", build_ms, ms > 0 ? "" : "off, ",
         ms);
}

}  // namespace

void frame_slice() {
    if (!g_inited) init();
    if (!g_incremental) return;
    // Re-read il2cpp_gc_get_max_time_slice_ns() unless RADICAL_GC_FRAME_SLICE overrides it, so
    // runtime changes to GarbageCollector.incrementalTimeSliceNanoseconds take effect.
    const double slice = g_has_override ? g_override_slice : double(il2cpp::il2cpp_gc_get_max_time_slice_ns()) / 1e9;
    if (slice <= 0) return;
    // Each call marks a little (Boehm's GC_collect_a_little: GC_RATE steps), or starts a collection that is due, or
    // finishes one, and says whether one is still in progress. A call that finds none due returns at once. With the GC
    // disabled the slice stops at once (gc_rules.h, run_slice).
    const SliceRun r = run_slice(
        slice, [] { return platform::now(); }, [] { return il2cpp::il2cpp_gc_is_disabled(); },
        [] { return il2cpp::il2cpp_gc_collect_a_little() != 0; });
    g_figures.seconds += r.seconds;
    if (r.busy) g_figures.busy_slices++;
    if (r.disabled) g_figures.disabled_slices++;
}

SliceFigures take_slices() {
    SliceFigures f = g_figures;
    g_figures = {};
    return f;
}

}  // namespace radical::gc
