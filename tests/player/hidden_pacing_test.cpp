// Real-time pacing for a window that is never shown (player/timing.h, RADICAL_WINDOW=hidden), linked against the whole
// runtime with no game open: its present doesn't wait for vblank (swap interval 0), because a hidden window's vsync
// present can stall for half a second, and the frame loop holds vSyncCount / the display's refresh rate itself.
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "test_env.h"
#include "player/player.h"
#include "player/screen.h"
#include "player/timing.h"

namespace {

using namespace radical;
using player::state;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

int main() {
    radical::test::set_env("RADICAL_WINDOW", "hidden");
    radical::test::set_env("RADICAL_FIXED_DT", "0");
    state.vsync_count = 1;
    state.target_frame_rate = -1;
    player::timing::init();
    expect(!player::timing::deterministic(), "RADICAL_FIXED_DT=0 runs in real time");
    expect(player::timing::present_interval() == 0, "a hidden window presents without waiting for vblank");

    const double period = 1.0 / (screen::refresh_rate() > 1 ? screen::refresh_rate() : 1.0);
    using clock = std::chrono::steady_clock;
    player::timing::begin_frame(0);
    player::timing::end_frame();
    const auto t0 = clock::now();
    const int frames = 10;
    for (int f = 1; f <= frames; f++) {
        player::timing::begin_frame(f);
        player::timing::end_frame();
    }
    const double took = std::chrono::duration<double>(clock::now() - t0).count();
    char what[160];
    std::snprintf(what, sizeof(what), "the loop paces it at vSyncCount / refresh: %d frames in %.1f ms (period %.2f ms)",
                  frames, took * 1000, period * 1000);
    expect(took >= frames * period * 0.8 && took < frames * period * 3 + 0.05, what);

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ok", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
