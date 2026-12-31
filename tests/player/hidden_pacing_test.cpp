// Real-time pacing for a window that is never shown (player/timing.h, RADICAL_WINDOW=hidden), linked against the whole
// runtime with no game open: its present doesn't wait for vblank (swap interval 0), because a hidden window's vsync
// present can stall for half a second, and the frame loop holds vSyncCount / the display's refresh rate itself.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "test_env.h"
#include "player/player.h"
#include "player/screen.h"
#include "player/timing.h"
#include "test_runner.h"

namespace {

using namespace radical;
using player::state;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::set_env("RADICAL_WINDOW", "hidden");
    radical::test::set_env("RADICAL_FIXED_DT", "0");
    state.vsync_count = 1;
    state.target_frame_rate = -1;
    player::timing::init();
    expect(!player::timing::deterministic(), "RADICAL_FIXED_DT=0 runs in real time");
    expect(player::timing::present_interval() == 0, "a hidden window presents without waiting for vblank");

    const double period = 1.0 / (screen::refresh_rate() > 1 ? screen::refresh_rate() : 1.0);
    using clock = std::chrono::steady_clock;
    // The loop never ends a frame early, so every run of 10 frames takes at least 10 periods; a run can take longer
    // only when the test thread isn't scheduled in time (parallel ctest, a 2-vCPU VM). The upper bound is checked on
    // the fastest of up to kRuns runs: a pacing that oversleeps does so every run, a preempted run doesn't repeat.
    constexpr int kRuns = 5;
    const int frames = 10;
    int frame = 0;
    player::timing::begin_frame(frame++);
    player::timing::end_frame();
    double fastest = 1e9;
    for (int run = 0; run < kRuns; run++) {
        const auto t0 = clock::now();
        for (int f = 1; f <= frames; f++) {
            player::timing::begin_frame(frame++);
            player::timing::end_frame();
        }
        const double took = std::chrono::duration<double>(clock::now() - t0).count();
        fastest = std::min(fastest, took);
        if (fastest < frames * period * 3 + 0.05) break;
    }
    char what[200];
    std::snprintf(what, sizeof(what),
                  "the loop paces it at vSyncCount / refresh: %d frames in %.1f ms (fastest run; period %.2f ms)",
                  frames, fastest * 1000, period * 1000);
    expect(fastest >= frames * period * 0.8 && fastest < frames * period * 3 + 0.05, what);

    // A synchronous scene load on the previous frame caps the next real-time frame's unscaled delta
    // to one nominal frame so unscaled scene-entry transitions don't complete in one frame.
    state.fixed_delta_time = 0.02f;
    player::timing::note_scene_load();
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    player::timing::begin_frame(frame++);
    expect(state.unscaled_delta_time <= 0.0205f && state.unscaled_delta_time >= 0.0195f,
           "note_scene_load caps the next real-time frame's unscaled delta to one nominal frame");
    // The cap applies only once; a subsequent slow frame reports its real unscaled delta.
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    player::timing::begin_frame(frame++);
    expect(state.unscaled_delta_time >= 0.06f,
           "subsequent real-time frame without note_scene_load keeps its real unscaled delta");

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ok", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
