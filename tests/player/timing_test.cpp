// Deterministic frame time (player/timing.h, RADICAL_FIXED_DT=1), linked against the whole runtime with no game open:
// - every frame advances unscaled time and realtimeSinceStartup by the project's fixed step, whatever timeScale is;
// - game time advances by that step times timeScale (0 at timeScale 0);
// - a game that scales fixedDeltaTime with a slow motion doesn't change the cadence, so a 0.02 s hit-stop timed in
//   unscaled time ends after two 0.016 s frames, not 50 times later or sooner.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "test_env.h"
#include "player/player.h"
#include "player/timing.h"
#include "scripting/icalls.h"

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

int main() {
    radical::test::set_env("RADICAL_FIXED_DT", "1");
    state.fixed_delta_time = 0.016f;  // the project's Fixed Timestep when no game is open
    state.time_scale = 1;
    player::timing::init();
    expect(player::timing::deterministic(), "RADICAL_FIXED_DT=1 is deterministic");

    int frame = 0;
    player::timing::begin_frame(frame++);
    expect(state.unscaled_delta_time == 0 && state.delta_time == 0, "frame 0 has no delta");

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

    // Frame 0 with timeScale 0 (paused in Awake): no fixed step runs at time 0.
    reset_clock(0.02f, 0.0f);
    player::timing::advance_frame_time(0, 0.0f);
    expect(drain_steps() == 0 && state.fixed_steps == 0, "timeScale 0 at frame 0 runs 0 fixed steps");

    // Unpausing at time 0 runs the initial step at fixed_time = 0.
    state.time_scale = 1.0f;
    player::timing::advance_frame_time(1, 0.0f);
    expect(drain_steps() == 1 && near(state.fixed_time, 0.0) && state.fixed_steps == 1,
           "frame 0 runs 1 fixed step at fixed_time 0");

    // Changing fixedDeltaTime from TimeManager's 0.02 to 0.016 after frame 0 takes effect immediately on frame 1.
    state.fixed_delta_time = 0.016f;
    player::timing::advance_frame_time(2, 0.016f);
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016),
           "reducing fixedDeltaTime 0.02 -> 0.016 runs frame 1 at 0.016 instead of waiting for 0.02");

    // Entering a slow-motion hit-stop (timeScale = 0.2, fixedDeltaTime = 0.016 * 0.2 = 0.0032, 50 fps frame = 0.02 s):
    // game time advances 0.004 s; with current fixedDeltaTime, 1 step runs at 0.016 + 0.0032 = 0.0192 (never skipped).
    state.time_scale = 0.2f;
    state.fixed_delta_time = 0.016f * 0.2f;
    player::timing::advance_frame_time(3, 0.020f);  // 0.020 s -> 0.004 s game time (total 0.020)
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016 + 0.016 * 0.2),
           "entering hit-stop runs 1 fixed step at current scaled fixedDeltaTime (no skipped step)");

    // Exiting the hit-stop back to timeScale = 1.0, fixedDeltaTime = 0.016 on the next 50 fps frame (+0.020 s):
    // next due is 0.0192 + 0.016 = 0.0352 <= 0.040 -> exactly 1 step (no 2-step burst from stale 0.0032 commit).
    state.time_scale = 1.0f;
    state.fixed_delta_time = 0.016f;
    player::timing::advance_frame_time(4, 0.020f);  // 0.040
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016 + 0.016 * 0.2 + 0.016),
           "exiting hit-stop runs 1 fixed step at restored fixedDeltaTime (no post-hit-stop burst)");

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

    // Exact bit-identity test: for constant fixedDeltaTime, the new loop produces bit-identical
    // fixed timestamps and step counts to the previous pre-committed next_fixed_time loop across
    // zero-step frames, catch-up frames, hitch frames, paused frames, and exact step boundaries.
    auto check_constant_identity = [&](float fdt, float max_dt, const char* label) {
        struct FrameSpec {
            float dt;
            float ts;
        };
        const FrameSpec seq[] = {
            {0.0f, 1.0f},     // frame 0: initial step at 0.0
            {0.005f, 1.0f},   // zero-step frame (partial remainder)
            {0.007f, 1.0f},   // still partial (or crosses if fdt <= 0.012)
            {0.008f, 1.0f},   // hits exact 0.020 boundary for fdt = 0.02
            {0.020f, 1.0f},   // exact 1-step boundary
            {0.040f, 1.0f},   // exact 2-step boundary
            {0.016f, 1.0f},   // exact 1-step boundary for fdt = 0.016
            {0.032f, 1.0f},   // exact 2-step boundary for fdt = 0.016
            {0.011f, 1.0f},   // partial
            {0.016f, 0.0f},   // paused frame with leftover partial remainder -> 0 steps
            {0.050f, 0.0f},   // second paused frame -> 0 steps
            {0.013f, 1.0f},   // resume
            {0.075f, 1.0f},   // multi-step catch-up
            {0.500f, 1.0f},   // hitch capped at maximumDeltaTime
            {0.019f, 1.0f},   // partial before another hitch
            {1.000f, 1.0f},   // hitch capped at maximumDeltaTime with large leftover
            {0.016f, 0.25f},  // slow motion with constant fixedDeltaTime
            {0.016f, 0.25f},  // slow motion zero-step
            {0.100f, 0.25f},  // slow motion step
            {0.020f, 0.0f},   // pause right after step
            {0.020f, 1.0f},   // resume
        };

        // Reference: previous pre-committed next_fixed_time / step_due algorithm.
        double ref_time = 0.0;
        double ref_fixed_time = 0.0;
        double ref_next_fixed_time = 0.0;
        std::vector<std::vector<double>> ref_log;
        for (const auto& f : seq) {
            float ref_dt = std::min(f.dt * f.ts, max_dt);
            ref_time += ref_dt;
            std::vector<double> stamps;
            auto old_step_due = [&] {
                if (!(fdt > 0)) return false;
                if (ref_next_fixed_time < ref_time - 1e-9) return true;
                return ref_next_fixed_time <= ref_time + 1e-9 && f.ts > 0;
            };
            while (old_step_due()) {
                ref_fixed_time = ref_next_fixed_time;
                ref_next_fixed_time += fdt;
                stamps.push_back(ref_fixed_time);
            }
            ref_log.push_back(std::move(stamps));
        }

        // New loop: advance_frame_time + step_fixed_time.
        reset_clock(fdt, 1.0f, max_dt);
        bool identical = true;
        int fidx = 0;
        for (const auto& f : seq) {
            state.time_scale = f.ts;
            player::timing::advance_frame_time(fidx, f.dt);
            std::vector<double> stamps;
            while (player::timing::step_fixed_time()) stamps.push_back(state.fixed_time);
            const auto& ref_stamps = ref_log[fidx];
            if (stamps.size() != ref_stamps.size()) {
                std::printf("  [%s] frame %d step count mismatch: got %zu, ref %zu\n",
                            label, fidx, stamps.size(), ref_stamps.size());
                identical = false;
                break;
            }
            for (size_t i = 0; i < stamps.size(); i++) {
                if (std::memcmp(&stamps[i], &ref_stamps[i], sizeof(double)) != 0) {
                    std::printf("  [%s] frame %d step %zu timestamp mismatch: got %.17g, ref %.17g\n",
                                label, fidx, i, stamps[i], ref_stamps[i]);
                    identical = false;
                    break;
                }
            }
            if (!identical) break;
            fidx++;
        }
        expect(identical, label);
    };

    check_constant_identity(0.02f, 1.0f / 3.0f,
                            "constant fixedDeltaTime=0.02 (max=1/3) is bit-identical to previous loop");
    check_constant_identity(0.016f, 0.10f,
                            "constant fixedDeltaTime=0.016 (max=0.10) is bit-identical to previous loop");
    check_constant_identity(0.25f, 0.10f,
                            "constant fixedDeltaTime=0.25 (> max=0.10) is bit-identical to previous loop");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
