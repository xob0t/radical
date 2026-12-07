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

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
