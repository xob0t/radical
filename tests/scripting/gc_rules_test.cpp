// Unit tests of the GC rules (scripting/gc_rules.h), from radical#36's review:
// - the frame slice stops at once while the GC is disabled (Boehm then says a collection is in progress but does no
//   work), doesn't count that as a busy slice, and otherwise steps until no collection is in progress or the budget
//   is spent;
// - an allocation counter sample below the last one counts nothing (not nearly 4 GiB) and leaves the base where it was,
//   while a real advance across the counter's wrap still counts.
#include <cstdint>
#include <cstdio>
#include <string>

#include "scripting/gc_rules.h"
#include "test_runner.h"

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

RADICAL_TEST_MAIN() {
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

    // 5. Scene-transition sweep cooldown and incremental drain.
    {
        expect(should_sweep_at_transition(false, 0, 0, 0, 0), "transition: first sweep always runs");
        expect(!should_sweep_at_transition(true, 101, 100, 10 * 1024 * 1024, 10 * 1024 * 1024),
               "transition: back-to-back UnloadUnusedAssets + LoadScene does not double-sweep");
        expect(should_sweep_at_transition(true, 130, 100, 10 * 1024 * 1024, 10 * 1024 * 1024),
               "transition: sweeps again once min_frames have elapsed");
        expect(should_sweep_at_transition(true, 101, 100, 11 * 1024 * 1024, 10 * 1024 * 1024),
               "transition: sweeps again when used bytes grew by >= 1 MiB");
    }
    {
        Fake f;
        f.disabled = true;
        int starts = 0;
        const TransitionSweep r = run_transition_sweep(
            0.25, [&] { return f.t; }, [&] { return f.disabled; }, [&] { starts++; },
            [&] {
                f.steps++;
                return true;
            });
        expect(r.disabled && !r.started && !r.finished && starts == 0 && f.steps == 0,
               "transition sweep: GC disabled does nothing");
    }
    {
        Fake f;
        f.progress = 4;  // already in progress
        int starts = 0;
        const TransitionSweep r = run_transition_sweep(
            0.25, [&] { return f.t; }, [&] { return f.disabled; }, [&] { starts++; },
            [&] {
                f.steps++;
                f.t += f.step_s;
                if (f.progress > 0) f.progress--;
                return f.progress > 0;
            });
        expect(!r.disabled && !r.started && r.finished && starts == 0 && r.steps == 4,
               "transition sweep: drains in-progress collection without starting a second one");
    }
    {
        Fake f;
        f.progress = 0;  // idle until start() kicks off a collection
        int starts = 0;
        const TransitionSweep r = run_transition_sweep(
            0.25, [&] { return f.t; }, [&] { return f.disabled; },
            [&] {
                starts++;
                f.progress = 5;
            },
            [&] {
                f.steps++;
                f.t += f.step_s;
                if (f.progress > 0) f.progress--;
                return f.progress > 0;
            });
        expect(!r.disabled && r.started && r.finished && starts == 1 && r.steps == 6,
               "transition sweep: starts one incremental collection and drains it to completion");
    }
    {
        // High step count (e.g. draining GC_deficit after an abandoned stop) must not abort early when under max_seconds.
        Fake f;
        f.progress = 6000;
        f.step_s = 0.00001;  // 6000 * 10 us = 60 ms < 250 ms
        int starts = 0;
        const TransitionSweep r = run_transition_sweep(
            0.25, [&] { return f.t; }, [&] { return f.disabled; }, [&] { starts++; },
            [&] {
                f.steps++;
                f.t += f.step_s;
                if (f.progress > 0) f.progress--;
                return f.progress > 0;
            });
        expect(!r.disabled && !r.started && r.finished && r.steps == 6000,
               "transition sweep: capped by time, not step count");
    }
    {
        Fake f;
        f.progress = 1000;
        f.step_s = 0.01;
        int starts = 0;
        const TransitionSweep r = run_transition_sweep(
            0.05, [&] { return f.t; }, [&] { return f.disabled; }, [&] { starts++; },
            [&] {
                f.steps++;
                f.t += f.step_s;
                return true;
            });
        expect(!r.finished && !r.disabled && r.steps == 5, "transition sweep: respects max_seconds cap");
    }

    // 6. Adaptive frame slice policy (deadline-aware cap/deferral + bounded forward progress).
    {
        const AdaptiveSliceConfig vita = default_adaptive_slice_config(true);
        int deferred = 0;
        expect(choose_adaptive_slice(0.003, 0.010, 0, deferred, vita) == 0.0020 && deferred == 0,
               "adaptive (vita): light fixed=0 frame caps 3 ms build slice to 2.0 ms");
        expect(choose_adaptive_slice(0.001, 0.010, 0, deferred, vita) == 0.0010 && deferred == 0,
               "adaptive (vita): respects game-lowered base slice");
        expect(choose_adaptive_slice(0.003, 0.012, 1, deferred, vita) == 0.0005 && deferred == 1,
               "adaptive (vita): light fixed>=1 frame caps to 0.5 ms");
        expect(choose_adaptive_slice(0.003, 0.016, 1, deferred, vita) == 0.0 && deferred == 2,
               "adaptive (vita): heavy fixed>=1 frame defers completely");
        expect(choose_adaptive_slice(0.003, 0.019, 0, deferred, vita) == 0.0 && deferred == 3,
               "adaptive (vita): heavy fixed=0 frame (>= 18 ms) defers completely");
        expect(choose_adaptive_slice(0.003, 0.025, 2, deferred, vita) == 0.0 && deferred == 4,
               "adaptive (vita): 4th consecutive heavy frame still defers");
        expect(choose_adaptive_slice(0.003, 0.025, 2, deferred, vita) == 0.0010 && deferred == 0,
               "adaptive (vita): 5th consecutive heavy frame forces 1.0 ms forward-progress slice and resets counter");
        // Recovery to a light frame resets deferral counter.
        expect(choose_adaptive_slice(0.003, 0.020, 1, deferred, vita) == 0.0 && deferred == 1,
               "adaptive (vita): heavy frame increments deferred again");
        expect(choose_adaptive_slice(0.003, 0.009, 0, deferred, vita) == 0.0020 && deferred == 0,
               "adaptive (vita): light frame restores 2.0 ms slice and resets deferred counter");
        expect(choose_adaptive_slice(0.0, 0.010, 0, deferred, vita) == 0.0 && deferred == 0,
               "adaptive (vita): zero base slice stays zero");

        const AdaptiveSliceConfig pc = default_adaptive_slice_config(false);
        deferred = 0;
        expect(choose_adaptive_slice(0.003, 0.005, 1, deferred, pc) == 0.003 && deferred == 0,
               "adaptive (pc): light fixed>=1 frame keeps full 3.0 ms slice");
        expect(choose_adaptive_slice(0.003, 0.019, 0, deferred, pc) == 0.0005 && deferred == 1,
               "adaptive (pc): >= 18 ms frame caps to 0.5 ms");
        expect(choose_adaptive_slice(0.003, 0.025, 0, deferred, pc) == 0.0 && deferred == 2,
               "adaptive (pc): >= 22 ms frame defers");
    }

    // 7. SceneLoadPauseController RAII balancing, shared nested pressure state, and headroom/heap guards.
    {
        const SceneLoadPauseConfig vita = default_scene_load_pause_config(true);
        expect(vita.max_heap_growth_bytes == 32LL * 1024 * 1024 && vita.min_free_headroom_bytes == 28u * 1024 * 1024,
               "scene load pause (vita): default 32 MiB growth cap and 28 MiB kernel-free floor");

        SceneLoadPauseState state;
        int disables = 0, enables = 0;
        int64_t heap_bytes = 48LL * 1024 * 1024;
        size_t headroom_bytes = 64u * 1024 * 1024;
        auto make_scope = [&](bool enabled = true) {
            return SceneLoadPauseController(
                state, enabled, vita, [&] { disables++; }, [&] { enables++; }, [&] { return heap_bytes; },
                [&] { return headroom_bytes; });
        };

        // Basic balanced enter/exit and nested scopes.
        {
            auto outer = make_scope(true);
            expect(outer.paused() && state.depth == 1 && state.active && disables == 1 && enables == 0,
                   "scene load pause: outer scope disables GC once");
            {
                auto inner = make_scope(true);
                expect(inner.paused() && state.depth == 2 && state.active && disables == 1 && enables == 0,
                       "scene load pause: nested scope does not double-disable");
            }
            expect(outer.paused() && state.depth == 1 && state.active && disables == 1 && enables == 0,
                   "scene load pause: inner exit does not re-enable GC early");
        }
        expect(state.depth == 0 && !state.active && disables == 1 && enables == 1,
               "scene load pause: outer exit balances enable");

        // Early return from a function still balances via RAII.
        auto early_return = [&]() -> bool {
            auto sc = make_scope(true);
            if (!sc.paused()) return false;
            return true;
        };
        expect(early_return() && state.depth == 0 && !state.active && disables == 2 && enables == 2,
               "scene load pause: early return still balances disable/enable");

        // Disabled mode does nothing.
        {
            auto sc = make_scope(false);
            expect(!sc.paused() && state.depth == 0 && disables == 2 && enables == 2,
                   "scene load pause: enabled=false performs no GC calls");
        }

        // Low kernel headroom skips entering altogether.
        headroom_bytes = 16u * 1024 * 1024;
        {
            auto sc = make_scope(true);
            expect(!sc.paused() && state.depth == 0 && disables == 2 && enables == 2,
                   "scene load pause: skips entering when kernel headroom < min_free_headroom_bytes");
        }

        // Unavailable heap-size query (< 0) refuses growth-guarded pause.
        headroom_bytes = 64u * 1024 * 1024;
        heap_bytes = -1;
        {
            auto sc = make_scope(true);
            expect(!sc.paused() && state.depth == 0 && disables == 2 && enables == 2,
                   "scene load pause: skips entering when heap-size query is unavailable (< 0)");
        }

        // Growth cap trips check_pressure() early and destructor does not double-enable.
        heap_bytes = 48LL * 1024 * 1024;
        {
            auto sc = make_scope(true);
            expect(sc.paused() && disables == 3 && enables == 2, "scene load pause: entered before growth test");
            heap_bytes += 16LL * 1024 * 1024;
            expect(!sc.check_pressure() && sc.paused() && enables == 2,
                   "scene load pause: 16 MiB growth stays paused");
            heap_bytes += 16LL * 1024 * 1024;  // total +32 MiB -> hits cap
            expect(sc.check_pressure() && !sc.paused() && !state.active && enables == 3,
                   "scene load pause: 32 MiB growth releases pause early");
            expect(!sc.check_pressure() && enables == 3,
                   "scene load pause: subsequent check_pressure is a no-op");
        }
        expect(state.depth == 0 && !state.active && disables == 3 && enables == 3,
               "scene load pause: destructor after early release does not double-enable");

        // Nested scope check_pressure() releases shared pause immediately and neither inner nor outer double-enables.
        heap_bytes = 48LL * 1024 * 1024;
        headroom_bytes = 64u * 1024 * 1024;
        {
            auto outer = make_scope(true);
            expect(outer.paused() && disables == 4 && enables == 3, "scene load pause: outer entered for nested pressure test");
            {
                auto inner = make_scope(true);
                expect(inner.paused() && state.depth == 2, "scene load pause: inner joined shared pause");
                headroom_bytes = 12u * 1024 * 1024;
                expect(inner.check_pressure() && !inner.paused() && !outer.paused() && !state.active && enables == 4,
                       "scene load pause: nested check_pressure releases shared pause immediately");
                {
                    auto deeper = make_scope(true);
                    expect(!deeper.paused() && disables == 4 && enables == 4,
                           "scene load pause: scope entering after pressure release stays released");
                }
            }
            expect(state.depth == 1 && !state.active && enables == 4,
                   "scene load pause: inner exit after nested pressure release does not double-enable");
        }
        expect(state.depth == 0 && !state.active && disables == 4 && enables == 4,
               "scene load pause: outer exit after nested pressure release stays balanced");

        // Explicit release() re-enables GC before scope destruction (e.g. before managed callbacks).
        headroom_bytes = 64u * 1024 * 1024;
        {
            auto sc = make_scope(true);
            expect(sc.paused() && disables == 5 && enables == 4, "scene load pause: entered before explicit release");
            sc.release();
            expect(!sc.paused() && state.depth == 0 && enables == 5,
                   "scene load pause: explicit release() re-enables GC immediately");
        }
        expect(state.depth == 0 && disables == 5 && enables == 5,
               "scene load pause: destructor after explicit release() does not double-enable");

        // Nested explicit release() ends the shared pause immediately so inner callbacks never run with GC paused.
        {
            auto outer = make_scope(true);
            expect(outer.paused() && disables == 6 && enables == 5,
                   "scene load pause: outer entered before nested explicit release");
            {
                auto inner = make_scope(true);
                expect(inner.paused() && state.depth == 2 && disables == 6 && enables == 5,
                       "scene load pause: inner joined shared pause");
                inner.release();
                expect(!inner.paused() && !outer.paused() && !state.active && state.depth == 1 && enables == 6,
                       "scene load pause: nested explicit release() ends shared pause immediately");
                inner.release();  // idempotent
                expect(state.depth == 1 && enables == 6,
                       "scene load pause: duplicate nested release() is a no-op");
            }
            expect(state.depth == 1 && !state.active && enables == 6,
                   "scene load pause: inner destructor after release() does not double-enable");
        }
        expect(state.depth == 0 && !state.active && disables == 6 && enables == 6,
               "scene load pause: outer destructor after nested release() stays balanced");
    }

    std::printf("gc_rules: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
