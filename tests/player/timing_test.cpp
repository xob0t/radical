// Deterministic frame time (player/timing.h, RADICAL_FIXED_DT=1), linked against the whole runtime with no game open:
// - every frame advances unscaled time and realtimeSinceStartup by the project's fixed step, whatever timeScale is;
// - game time advances by that step times timeScale (0 at timeScale 0);
// - a game that scales fixedDeltaTime with a slow motion doesn't change the cadence, so a 0.02 s hit-stop timed in
//   unscaled time ends after two 0.016 s frames, not 50 times later or sooner.
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "test_env.h"
#include "player/player.h"
#include "player/timing.h"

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
    auto drain_steps = [&] {
        int n = 0;
        while (player::timing::step_fixed_time()) {
            n++;
            if (n > 100) break;
        }
        return n;
    };

    // Frame 0 with timeScale 0 (paused in Awake): no fixed step runs at time 0.
    state.time = 0.0;
    state.fixed_time = 0.0;
    state.fixed_steps = 0;
    state.time_scale = 0.0f;
    state.fixed_delta_time = 0.02f;
    expect(drain_steps() == 0 && state.fixed_steps == 0, "timeScale 0 at frame 0 runs 0 fixed steps");

    // Unpausing at time 0 runs the initial step at fixed_time = 0.
    state.time_scale = 1.0f;
    expect(drain_steps() == 1 && near(state.fixed_time, 0.0) && state.fixed_steps == 1,
           "frame 0 runs 1 fixed step at fixed_time 0");

    // Changing fixedDeltaTime from TimeManager's 0.02 to 0.016 after frame 0 takes effect immediately on frame 1.
    state.fixed_delta_time = 0.016f;
    state.time = 0.016;
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016),
           "reducing fixedDeltaTime 0.02 -> 0.016 runs frame 1 at 0.016 instead of waiting for 0.02");

    // Entering a slow-motion hit-stop (timeScale = 0.2, fixedDeltaTime = 0.016 * 0.2 = 0.0032, 50 fps frame = 0.02 s):
    // game time advances 0.004 s; with current fixedDeltaTime, 1 step runs at 0.016 + 0.0032 = 0.0192 (never skipped).
    state.time_scale = 0.2f;
    state.fixed_delta_time = 0.016f * 0.2f;
    state.time += 0.020 * 0.2;  // 0.020 s -> 0.004 s game time (total 0.020)
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016 + 0.016 * 0.2),
           "entering hit-stop runs 1 fixed step at current scaled fixedDeltaTime (no skipped step)");

    // Exiting the hit-stop back to timeScale = 1.0, fixedDeltaTime = 0.016 on the next 50 fps frame (+0.020 s):
    // next due is 0.0192 + 0.016 = 0.0352 <= 0.040 -> exactly 1 step (no 2-step burst from stale 0.0032 commit).
    state.time_scale = 1.0f;
    state.fixed_delta_time = 0.016f;
    state.time += 0.020;  // 0.040
    expect(drain_steps() == 1 && near(state.fixed_time, 0.016 + 0.016 * 0.2 + 0.016),
           "exiting hit-stop runs 1 fixed step at restored fixedDeltaTime (no post-hit-stop burst)");

    // Changing fixedDeltaTime inside a FixedUpdate step takes effect on the very next loop check.
    state.fixed_time = 1.0;
    state.time = 1.025;
    state.fixed_delta_time = 0.016f;
    bool s1 = player::timing::step_fixed_time();
    double t1 = state.fixed_time;
    state.fixed_delta_time = 0.004f;  // changed mid-FixedUpdate
    bool s2 = player::timing::step_fixed_time();
    double t2 = state.fixed_time;
    bool s3 = player::timing::step_fixed_time();
    double t3 = state.fixed_time;
    bool s4 = player::timing::step_fixed_time();
    expect(s1 && near(t1, 1.016) && s2 && near(t2, 1.020) && s3 && near(t3, 1.024) && !s4,
           "changing fixedDeltaTime inside FixedUpdate takes effect on the next loop check");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
