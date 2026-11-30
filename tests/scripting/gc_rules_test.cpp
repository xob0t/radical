// Unit tests of the GC rules (scripting/gc_rules.h), from radical#36's review:
// - a build without write barriers refuses GC_ENABLE_INCREMENTAL, whatever its value ("0" too: Boehm only asks whether
//   it is set), and takes everything else;
// - the frame slice stops at once while the GC is disabled (Boehm then says a collection is in progress but does no
//   work), doesn't count that as a busy slice, and otherwise steps until no collection is in progress or the budget
//   is spent;
// - an allocation counter sample below the last one counts nothing (not nearly 4 GiB) and leaves the base where it was,
//   while a real advance across the counter's wrap still counts.
#include <cstdint>
#include <cstdio>
#include <string>

#include "scripting/gc_rules.h"

using namespace radical::gc;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

// A fake clock and collector for run_slice: each step takes step_s seconds; the collector reports a collection in
// progress for `progress` steps, and `disabled` says whether the GC is disabled.
struct Fake {
    double t = 0;
    double step_s = 0.001;
    int progress = 0;
    int steps = 0;
    bool disabled = false;

    SliceRun run(double budget) {
        return run_slice(
            budget, [this] { return t; }, [this] { return disabled; },
            [this] {
                steps++;
                t += step_s;
                if (progress > 0) progress--;
                return disabled || progress > 0;  // Boehm with GC_dont_gc: no work, a collection "in progress"
            });
    }
};

}  // namespace

int main() {
    // 1. The environment a build may take.
    for (const char* v : {"GC_ENABLE_INCREMENTAL=0", "GC_ENABLE_INCREMENTAL=1", "GC_ENABLE_INCREMENTAL=",
                          "GC_ENABLE_INCREMENTAL"}) {
        expect(!env_allowed(v, false), std::string("no barriers: refuses ") + v);
        expect(env_allowed(v, true), std::string("barriers: takes ") + v);
    }
    for (const char* v : {"GC_DISABLE_INCREMENTAL=1", "RADICAL_GC_FRAME_SLICE=0", "GC_ENABLE_INCREMENTALX=1",
                          "RADICAL_RENDER_SHOT=10", "GC_INITIAL_HEAP_SIZE=8M"}) {
        expect(env_allowed(v, false), std::string("no barriers: takes ") + v);
    }

    // 4. The frame slice.
    {
        Fake f;
        f.disabled = true;
        f.progress = 1000;
        const SliceRun r = f.run(0.003);
        expect(r.disabled, "GC disabled: the slice says so");
        expect(!r.busy, "GC disabled: not a busy slice");
        expect(f.steps == 0, "GC disabled: no step taken");
        expect(r.seconds < 0.001, "GC disabled: the slice takes no time");
    }
    {
        Fake f;
        f.progress = 0;
        const SliceRun r = f.run(0.003);
        expect(!r.busy && !r.disabled && f.steps == 1, "nothing due: one step, not busy");
    }
    {
        Fake f;
        f.progress = 2;
        const SliceRun r = f.run(0.010);
        expect(r.busy && f.steps == 2, "a collection that finishes within the budget: steps until it does");
    }
    {
        Fake f;
        f.step_s = 0.25;  // exact in binary, so the budget is met on the third step
        f.progress = 1000;
        const SliceRun r = f.run(0.75);
        expect(r.busy && f.steps == 3, "a long collection: steps until the budget is spent");
        expect(r.seconds == 0.75, "a long collection: the budget");
    }

    // 3. The allocation counter.
    {
        uint32_t base = 1000;
        expect(counter_advance(base, uint32_t(1500)) == 500 && base == 1500, "an advance counts");
        expect(counter_advance(base, uint32_t(1400)) == 0 && base == 1500,
               "a sample below the base counts nothing and keeps the base");
        expect(counter_advance(base, uint32_t(1600)) == 100 && base == 1600, "the next sample counts from the base");
        base = 0xFFFFFF00u;
        expect(counter_advance(base, uint32_t(0x100)) == 0x200 && base == 0x100, "an advance across the wrap counts");
        uint64_t b64 = 10;
        expect(counter_advance(b64, uint64_t(5)) == 0 && b64 == 10, "64 bits: a low sample counts nothing");
    }

    std::printf("gc_rules: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
