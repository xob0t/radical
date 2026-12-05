// The GC rules that need no runtime: the frame slice's loop, and the
// difference between two samples of the allocation counter. Header-only, so tests/scripting/gc_rules_test.cpp checks
// them on the PC.
#pragma once

#include <cstddef>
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

}  // namespace radical::gc
