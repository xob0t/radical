// Deterministic frame time (player/timing.h, RADICAL_FIXED_DT=1), linked against the whole runtime with no game open:
// - every frame advances unscaled time and realtimeSinceStartup by the project's fixed step, whatever timeScale is;
// - game time advances by that step times timeScale (0 at timeScale 0);
// - a game that scales fixedDeltaTime with a slow motion doesn't change the cadence, so a 0.02 s hit-stop timed in
//   unscaled time ends after two 0.016 s frames, not 50 times later or sooner.
#include <algorithm>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

#include "test_env.h"
#include "player/player.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "test_runner.h"

namespace {

using namespace radical;
using player::state;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(double a, double b) { return std::fabs(a - b) < 1e-6; }

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::set_env("RADICAL_FIXED_DT", "1");
    radical::test::set_env("RADICAL_FIXED_DT_AFTER_UPDATE", "0");
    state.fixed_delta_time = 0.016f;  // the project's Fixed Timestep when no game is open
    state.time_scale = 1;
    player::timing::init();
    expect(player::timing::deterministic(), "RADICAL_FIXED_DT=1 is deterministic");

    int frame = 0;
    player::timing::begin_frame(frame++);
    expect(near(state.unscaled_delta_time, 0.016) && near(state.delta_time, 0.016) && near(state.time, 0.016),
           "frame 0 already advances one step, as Unity's captureFramerate");
    expect(state.frame_count == 1, "frame 0's Time.frameCount is 1");

    player::timing::begin_frame(frame++);
    expect(near(state.unscaled_delta_time, 0.016) && near(state.delta_time, 0.016), "timeScale 1: one fixed step");

    // A slow motion that scales fixedDeltaTime with timeScale, as Rubinite's hit-stop does.
    state.time_scale = 0.02f;
    state.fixed_delta_time = 0.016f * 0.02f;
    const double unscaled_before = state.unscaled_time, game_before = state.time;
    const double real_before = player::timing::realtime_since_startup();
    player::timing::begin_frame(frame++);
    expect(near(state.unscaled_delta_time, 0.016), "timeScale 0.02: the unscaled step stays one fixed step");
    expect(near(state.delta_time, 0.016 * 0.02), "timeScale 0.02: game time advances step * timeScale");
    expect(near(state.unscaled_time - unscaled_before, 0.016), "unscaledTime advances by the step");
    expect(near(state.time - game_before, 0.016 * 0.02), "time advances by the scaled step");
    expect(near(player::timing::realtime_since_startup() - real_before, 0.016),
           "realtimeSinceStartup follows the virtual clock");

    // A 0.02 s hit-stop timed in unscaled time (WaitForSecondsRealtime, unscaledDeltaTime sums).
    double waited = 0;
    int frames = 0;
    while (waited < 0.02 && frames < 1000) {
        player::timing::begin_frame(frame++);
        waited += state.unscaled_delta_time;
        frames++;
    }
    expect(frames == 2, "a 0.02 s unscaled hit-stop lasts two 0.016 s frames");

    state.time_scale = 0;
    player::timing::begin_frame(frame++);
    expect(near(state.unscaled_delta_time, 0.016) && state.delta_time == 0,
           "timeScale 0: game time stops, unscaled time keeps the step");

    state.time_scale = 1;
    state.fixed_delta_time = 0.016f;
    player::timing::begin_frame(frame++);
    expect(near(state.unscaled_delta_time, 0.016) && near(state.delta_time, 0.016), "back to timeScale 1");

    // --- Fixed-step catch-up loop (timing::step_fixed_time) ---
    auto drain_steps = [&](int limit = 10000) {
        int n = 0;
        while (player::timing::step_fixed_time()) {
            n++;
            if (n >= limit) break;
        }
        return n;
    };

    auto reset_clock = [&](float fdt, float ts = 1.0f, float max_dt = 1.0f / 3.0f) {
        state.frame_count = 0;
        state.time = 0.0;
        state.unscaled_time = 0.0;
        state.fixed_time = 0.0;
        state.delta_time = 0.0f;
        state.unscaled_delta_time = 0.0f;
        state.fixed_delta_time = fdt;
        state.fixed_step_delta_time = fdt;
        state.time_scale = ts;
        state.maximum_delta_time = max_dt;
        state.in_fixed_update = false;
        state.fixed_steps = 0;
    };

    // Enabling captureFramerate from Update leaves the first frame at time zero.
    radical::test::set_env("RADICAL_FIXED_DT_AFTER_UPDATE", "1");
    reset_clock(0.016f);
    player::timing::begin_frame(0);
    expect(state.frame_count == 1 && state.time == 0 && state.unscaled_time == 0 &&
               near(state.delta_time, .02) && near(state.unscaled_delta_time, .02) && drain_steps() == 1,
           "capture from Update starts at zero with the usual startup delta");
    player::timing::begin_frame(1);
    expect(state.frame_count == 2 && near(state.time, .016) && near(state.unscaled_time, .016) &&
               near(state.delta_time, .016) && drain_steps() == 1,
           "capture from Update advances on the next frame");
    radical::test::set_env("RADICAL_FIXED_DT_AFTER_UPDATE", "0");

    // A recorder can observe variable unscaled intervals at a fixed simulation rate.
    {
        reset_clock(0.016f);
        std::istringstream samples("1\t0.6\t0.6\r\n2 1.5 2.1\n3 0 2.1");
        player::timing::begin_frame(0);
        expect(player::timing::apply_unscaled_sample(samples, 0) && near(state.unscaled_delta_time, .6) &&
                   near(player::timing::realtime_since_startup(), .6) && near(state.time, .016) && drain_steps() == 2,
               "recorded startup time does not add physics steps");
        state.time_scale = 0;
        player::timing::begin_frame(1);
        expect(player::timing::apply_unscaled_sample(samples, .6) && near(state.unscaled_delta_time, 1.5) &&
                   near(state.unscaled_time, 2.1) && state.delta_time == 0 && near(state.time, .016) && drain_steps() == 0,
               "the recorded wall clock keeps running while paused");
        player::timing::begin_frame(2);
        expect(player::timing::apply_unscaled_sample(samples, 2.1) && state.unscaled_delta_time == 0,
               "an equal timestamp without a final newline is valid");
        player::timing::begin_frame(3);
        const double previous = state.unscaled_time;
        const float delta = state.unscaled_delta_time;
        bool rejected = !player::timing::apply_unscaled_sample(samples, 2.1);
        for (const char* bad : {"3 1 3", "5 1 3", "4 -1 3", "4 1 2", "4 1 inf", "4 nan 3",
                                "4 60.01 62.11", "4 1e12 1e12", "4 1e99 3", "4.0 3", "4 1.0.2",
                                "4 1\n3", "4 1 3 junk", ""}) {
            std::istringstream row(bad);
            if (player::timing::apply_unscaled_sample(row, 2.1) ||
                state.unscaled_time != previous || state.unscaled_delta_time != delta)
                rejected = false;
        }
        expect(rejected, "reject invalid, oversized, truncated and misnumbered rows without changing time");
        // Exact upper bound (60 s) is accepted.
        std::istringstream max_row("4 60 62.1");
        expect(player::timing::apply_unscaled_sample(max_row, 2.1) && near(state.unscaled_delta_time, 60.0) &&
                   near(state.unscaled_time, 62.1),
               "accept unscaled trace delta at the 60 s cap");
    }

    // Unity runs the initial step on frame 0 even when Awake paused the clock.
    reset_clock(0.02f, 0.0f);
    player::timing::advance_frame_time(0, 0.016f);
    expect(drain_steps() == 1 && near(state.fixed_time, 0.0) && state.fixed_steps == 1,
           "paused startup runs one fixed step at zero");
    player::timing::advance_frame_time(1, 0.016f);
    expect(drain_steps() == 0 && near(state.time, 0.0), "no repeated steps while paused");
    state.time_scale = 1.0f;
    player::timing::advance_frame_time(2, 0.0f);
    expect(drain_steps() == 0 && state.fixed_steps == 1, "unpause does not replay the startup step");

    // Changing fixedDeltaTime from 0.02 to 0.016 takes effect on the next frame.
    state.fixed_delta_time = 0.016f;
    player::timing::advance_frame_time(3, 0.016f);
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016),
           "reducing fixedDeltaTime 0.02 -> 0.016 runs the next frame at 0.016 instead of waiting for 0.02");

    // Entering a slow-motion hit-stop (timeScale = 0.2, fixedDeltaTime = 0.016 * 0.2 = 0.0032, 50 fps frame = 0.02 s):
    // game time advances 0.004 s; with current fixedDeltaTime, 1 step runs at 0.016 + 0.0032 = 0.0192 (never skipped).
    state.time_scale = 0.2f;
    state.fixed_delta_time = 0.016f * 0.2f;
    player::timing::advance_frame_time(4, 0.020f);  // 0.020 s -> 0.004 s game time (total 0.020)
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016 + 0.016 * 0.2),
           "entering hit-stop runs 1 fixed step at current scaled fixedDeltaTime (no skipped step)");

    // Exiting the hit-stop back to timeScale = 1.0, fixedDeltaTime = 0.016 on the next 50 fps frame (+0.020 s):
    // next due is 0.0192 + 0.016 = 0.0352 <= 0.040 -> exactly 1 step (no 2-step burst from stale 0.0032 commit).
    state.time_scale = 1.0f;
    state.fixed_delta_time = 0.016f;
    player::timing::advance_frame_time(5, 0.020f);  // 0.040
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016 + 0.016 * 0.2 + 0.016),
           "exiting hit-stop runs 1 fixed step at restored fixedDeltaTime (no post-hit-stop burst)");

    // Pausing in Start happens after this frame's advance, unlike pausing in Awake.
    reset_clock(0.02f);
    player::timing::advance_frame_time(0, 0.02f);
    state.time_scale = 0.0f;
    expect(drain_steps() == 2 && near(state.fixed_time, 0.02), "Start pause keeps both steps already due");
    player::timing::advance_frame_time(1, 0.02f);
    expect(drain_steps() == 0, "Start pause applies from the following frame");

    // Paused frame (sampled timeScale 0): accumulating a partial step, pausing, and lowering
    // fixedDeltaTime must run zero fixed steps on the paused frame.
    reset_clock(0.02f, 1.0f);
    player::timing::advance_frame_time(0, 0.0f);
    expect(drain_steps() == 1 && near(state.fixed_time, 0.0), "paused-shrink setup: frame 0 step");
    player::timing::advance_frame_time(1, 0.015f);  // leftover 0.015 s < 0.02 s
    expect(drain_steps() == 0 && near(state.time, 0.015) && near(state.fixed_time, 0.0),
           "paused-shrink setup: partial step accumulated");
    state.time_scale = 0.0f;
    state.fixed_delta_time = 0.004f;
    player::timing::advance_frame_time(2, 0.016f);  // sampled timeScale == 0
    expect(drain_steps() == 0 && near(state.fixed_time, 0.0) && state.fixed_steps == 1,
           "paused frame with lowered fixedDeltaTime runs 0 fixed steps");
    // Even if timeScale is toggled back to 1 after advance_frame_time on that paused frame,
    // FixedUpdate stays skipped until the next unpaused frame.
    state.time_scale = 1.0f;
    expect(drain_steps() == 0 && state.fixed_steps == 1,
           "unpausing mid-frame does not fire FixedUpdate on a frame whose sampled timeScale was 0");
    player::timing::advance_frame_time(3, 0.006f);  // time = 0.021 -> 5 steps of 0.004 (up to 0.020)
    expect(drain_steps() == 5 && near(state.fixed_time, 0.020),
           "resuming on next unpaused frame runs fixed steps at the lowered fixedDeltaTime");

    // Catch-up budget: lowering fixedDeltaTime with a large leftover remainder from a coarser
    // step stays bounded per frame consistently with maximumDeltaTime (no 5,733-step spike).
    reset_clock(0.250f, 1.0f, 1.0f / 3.0f);
    player::timing::advance_frame_time(0, 0.0f);
    expect(drain_steps() == 1 && near(state.fixed_time, 0.0), "budget setup: frame 0 step");
    player::timing::advance_frame_time(1, 0.240f);  // leftover 0.240 s < 0.250 s
    expect(drain_steps() == 0 && near(state.time, 0.240), "budget setup: 0.240 s leftover accumulated");
    state.fixed_delta_time = 0.0001f;
    player::timing::advance_frame_time(2, 1.0f);  // delta capped at 1/3 s -> time = 0.57333...
    const int capped_steps = drain_steps(20000);
    const int expected_max_steps = int(std::ceil(double(state.maximum_delta_time) / double(0.0001f))) + 1;
    expect(capped_steps > 0 && capped_steps <= expected_max_steps && capped_steps < 3400,
           "shrinking fixedDeltaTime 0.25 -> 0.0001 with 0.24 s leftover is bounded by maximumDeltaTime");
    // Remaining lag catches up on the following normal frame without dropping fixed time.
    player::timing::advance_frame_time(3, 0.016f);
    const int follow_steps = drain_steps(20000);
    expect(follow_steps > 0 && state.time - state.fixed_time < 0.0001 + 1e-9,
           "remaining fixed-step lag finishes catching up on subsequent frame");

    // Mid-step fixedDeltaTime mutation: step's delta is snapshotted at step start for
    // Time.deltaTime (in fixed phase), animation and Physics2D; Time.fixedTime is published
    // before dispatch; new fixedDeltaTime applies from the next step check.
    using GetFloatFn = float (*)();
    using SetFloatFn = void (*)(float);
    auto* get_delta_time = reinterpret_cast<GetFloatFn>(icalls::registered_for_test("UnityEngine.Time::get_deltaTime()"));
    auto* get_fixed_dt = reinterpret_cast<GetFloatFn>(icalls::registered_for_test("UnityEngine.Time::get_fixedDeltaTime()"));
    auto* set_fixed_dt = reinterpret_cast<SetFloatFn>(icalls::registered_for_test("UnityEngine.Time::set_fixedDeltaTime(System.Single)"));
    auto* get_fixed_time = reinterpret_cast<GetFloatFn>(icalls::registered_for_test("UnityEngine.Time::get_fixedTime()"));
    auto* get_time = reinterpret_cast<GetFloatFn>(icalls::registered_for_test("UnityEngine.Time::get_time()"));
    expect(get_delta_time && get_fixed_dt && set_fixed_dt && get_fixed_time && get_time,
           "Time icalls registered for mid-step consistency test");
    if (get_delta_time && get_fixed_dt && set_fixed_dt && get_fixed_time && get_time) {
        reset_clock(0.016f, 1.0f);
        state.fixed_time = 1.0;
        state.fixed_steps = 10;
        state.time = 1.0;
        player::timing::advance_frame_time(10, 0.025f);  // time = 1.025
        state.in_fixed_update = true;
        bool s1 = player::timing::step_fixed_time();
        double t1 = state.fixed_time;
        float ft1_before = get_fixed_time();
        float t1_before = get_time();
        float dt1_before = get_delta_time();
        set_fixed_dt(0.004f);  // changed mid-FixedUpdate
        float dt1_after = get_delta_time();
        float fdt1_after = get_fixed_dt();
        float snap1_after = state.fixed_step_delta_time;
        bool s2 = player::timing::step_fixed_time();
        double t2 = state.fixed_time;
        float dt2 = get_delta_time();
        bool s3 = player::timing::step_fixed_time();
        double t3 = state.fixed_time;
        bool s4 = player::timing::step_fixed_time();
        state.in_fixed_update = false;
        float dt_outside = get_delta_time();
        expect(s1 && near(t1, 1.016) && near(ft1_before, 1.016) && near(t1_before, 1.016),
               "Time.fixedTime and Time.time reflect published step timestamp before dispatch");
        expect(dt1_before == 0.016f && dt1_after == 0.016f && snap1_after == 0.016f && fdt1_after == 0.004f,
               "mid-step fixedDeltaTime change keeps Time.deltaTime and step snapshot at 0.016 for in-flight step");
        expect(s2 && near(t2, 1.020) && dt2 == 0.004f && s3 && near(t3, 1.024) && !s4,
               "mid-step fixedDeltaTime change applies from the next step check");
        expect(dt_outside == state.delta_time, "outside FixedUpdate, Time.deltaTime returns frame deltaTime");
    }

    // Unity's clock is in ticks (1/141120000 s). Measured in the real Rubinite at captureFramerate 50: a frame is
    // 2822399 ticks (0.02f truncated), a 0.016 s fixed step 2257920 (Time.fixedDeltaTime = 0.016f), and the fixed
    // steps per frame run 1,1,1,2 with the double step on the frame where the leftover first reaches a whole step;
    // Time.fixedDeltaTime = 0.02f reads back as 0.0199999921 (2822399 ticks).
    if (set_fixed_dt && get_fixed_dt) {
        set_fixed_dt(0.02f);
        expect(get_fixed_dt() == float(2822399.0 / 141120000.0), "fixedDeltaTime 0.02f reads back as 2822399 ticks");
        // The TimeManager asset's RationalTime (2822399 ticks), read as a double, keeps its tick.
        player::timing::set_fixed_delta_time(2822399.0 / 141120000.0);
        expect(get_fixed_dt() == float(2822399.0 / 141120000.0), "a whole-tick project timestep keeps its tick");
        set_fixed_dt(0.016f * 0.02f);
        expect(get_fixed_dt() == float(45158.0 / 141120000.0), "fixedDeltaTime 0.016 * 0.02 reads back as 45158 ticks");
    }
    {
        reset_clock(0.016f, 1.0f);
        const int64_t frame_ticks = 2822399, step_ticks = 2257920;
        int64_t time = 0, fixed = -step_ticks;
        bool identical = true;
        for (int f = 0; f < 3000 && identical; f++) {
            player::timing::advance_frame_time(f, f == 0 ? 0.0f : 0.02f);
            if (f > 0) time += frame_ticks;
            int want = 0;
            while (fixed + step_ticks <= time) { fixed += step_ticks; want++; }
            int got = drain_steps();
            if (got != want || std::llround(state.time * 141120000.0) != time ||
                std::llround(state.fixed_time * 141120000.0) != fixed) {
                std::printf("  frame %d: %d steps (want %d), time %.17g, fixed %.17g\n", f, got, want, state.time,
                            state.fixed_time);
                identical = false;
            }
        }
        expect(identical, "50 fps frames with 0.016 s fixed steps land on Unity's frames for 3000 frames");
        expect(state.delta_time == float(2822399.0 / 141120000.0), "a 50 fps frame's deltaTime is 2822399 ticks");
    }
    {
        // A hit-stop at timeScale 0.02f: the scaled delta is truncated (56447 ticks), fixedDeltaTime 45158 ticks.
        reset_clock(0.016f, 1.0f);
        player::timing::advance_frame_time(0, 0.0f);
        drain_steps();
        state.time_scale = 0.02f;
        state.fixed_delta_time = 0.016f * 0.02f;
        player::timing::advance_frame_time(1, 0.02f);
        int n = drain_steps();
        expect(std::llround(state.time * 141120000.0) == 56447 && n == 1,
               "timeScale 0.02f: 56447 ticks of game time, one 45158-tick step");
    }

    // Unity 2020.3.49f1, 120 fps, initially paused. Time.time is a float
    // view of accumulated frame deltas, including the 40 slow frames.
    {
        player::timing::use_float_timestep(true);
        player::timing::set_fixed_delta_time(1.f / 60);
        state.time = state.fixed_time = 0;
        state.fixed_steps = 0;
        state.time_scale = 0.0055f;
        state.maximum_delta_time = 1;
        for (int i = 0; i < 40; ++i) {
            player::timing::advance_frame_time(i, 1.f / 120);
            drain_steps();
        }
        const float start = float(state.time);
        expect(state.time == 0.00183333337190561, "float products accumulate in double");
        state.time_scale = 1;
        for (int i = 1; i <= 60; ++i) {
            player::timing::advance_frame_time(40 + i, 1.f / 120);
            drain_steps();
            expect((float(state.time) - start > 0.5f) == (i == 60), "strict half-second boundary");
        }
        expect(state.fixed_time == 0.5000000260770321 && state.fixed_steps == 31, "float fixed steps include zero");
        player::timing::set_fixed_delta_time(0.02f);
        expect(state.fixed_delta_time == 0.02f, "legacy setter keeps the float timestep");
        player::timing::use_float_timestep(false);
    }

    // A wait taken out of the frame's work (a present that only waits for the GPU) leaves frame_work_seconds and
    // comes back at the next frame.
    {
        player::timing::begin_frame(1000);
        const double before = player::timing::frame_work_seconds();
        player::timing::exclude_from_frame_work(5.0);
        const double after = player::timing::frame_work_seconds();
        expect(after < before - 4.0, "an excluded wait leaves the frame's work time");
        player::timing::exclude_from_frame_work(-1.0);
        expect(player::timing::frame_work_seconds() <= after + 1.0, "a negative wait excludes nothing");
        player::timing::begin_frame(1001);
        expect(player::timing::frame_work_seconds() >= 0.0, "the next frame starts with nothing excluded");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
