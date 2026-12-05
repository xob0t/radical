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
