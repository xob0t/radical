// Screen resolution clamping on fixed-display platforms (e.g. PS Vita 960x544) and desktop work-area fitting:
// - fixed-display platforms pin init(), Screen.SetResolution(), and window_resized() to the native display so
//   Screen.SetResolution(1920, 1080) never inflates Screen.width/height (and screen-sized RenderTextures) past 960x544;
// - resizable desktop platforms preserve aspect ratio when fitting oversized sizes into a work-area limit, and
//   leave RADICAL_WINDOW=hidden runs free to accept requested sizes (matching PC test/headless behavior).
#include <cstdio>

#include "core/platform.h"
#include "player/player.h"
#include "player/screen.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. Platform contract on PC host.
    expect(!platform::fixed_display(), "PC platform reports fixed_display() == false");

    // 2. Pure display-fit helper: fixed display vs resizable work-area.
    {
        int w = 1920, h = 1080;
        screen::fit_size_for_display(w, h, true, 960, 544);
        expect(w == 960 && h == 544, "fixed display: 1920x1080 clamps to 960x544");

        w = 1280;
        h = 720;
        screen::fit_size_for_display(w, h, true, 960, 544);
        expect(w == 960 && h == 544, "fixed display: 1280x720 clamps to 960x544");

        w = 640;
        h = 360;
        screen::fit_size_for_display(w, h, true, 960, 544);
        expect(w == 960 && h == 544, "fixed display: 640x360 stays pinned at 960x544");

        w = 1920;
        h = 1080;
        screen::fit_size_for_display(w, h, false, 1280, 720);
        expect(w == 1280 && h == 720, "desktop work area: 1920x1080 fits into 1280x720");

        w = 1600;
        h = 1200;
        screen::fit_size_for_display(w, h, false, 1280, 720);
        expect(w == 960 && h == 720, "desktop work area: 1600x1200 preserves 4:3 aspect into 1280x720");

        w = 1000;
        h = 600;
        screen::fit_size_for_display(w, h, false, 1280, 720);
        expect(w == 1000 && h == 600, "desktop work area: size within bounds is unchanged");
    }

    // 3. Fixed-display end-to-end (Vita 960x544): init(), SetResolution(), and window_resized() never inflate.
    {
        screen::reset_for_test();
        screen::set_display_policy_for_test(true, true, 960, 544);
        player::state.screen_width = 1920;
        player::state.screen_height = 1080;
        screen::init();
        expect(player::state.screen_width == 960 && player::state.screen_height == 544,
               "fixed display init(): 1920x1080 default clamps to 960x544");

        screen::set_resolution(1920, 1080, 1, 60, 1);
        screen::begin_frame();
        expect(player::state.screen_width == 960 && player::state.screen_height == 544,
               "fixed display SetResolution(1920, 1080): Screen.width/height stay 960x544");
        expect(screen::full_screen_mode() == 1 && screen::full_screen(),
               "fixed display SetResolution still records requested FullScreenMode");

        screen::set_resolution(1280, 720, 3, 60, 1);
        screen::begin_frame();
        expect(player::state.screen_width == 960 && player::state.screen_height == 544,
               "fixed display SetResolution(1280, 720, Windowed): Screen.width/height stay 960x544");
        expect(screen::full_screen_mode() == 3 && !screen::full_screen(),
               "fixed display SetResolution(Windowed) records mode 3");

        screen::set_resolution(640, 360, 1, 60, 1);
        screen::begin_frame();
        expect(player::state.screen_width == 960 && player::state.screen_height == 544,
               "fixed display SetResolution(640, 360): Screen.width/height stay pinned at 960x544");

        screen::window_resized(1920, 1080);
        screen::begin_frame();
        expect(player::state.screen_width == 960 && player::state.screen_height == 544,
               "fixed display window_resized(1920, 1080): Screen.width/height stay 960x544");
    }

    // 4. Desktop PC hidden-window mode (RADICAL_WINDOW=hidden): SetResolution(1920, 1080) applies unclipped.
    {
        screen::reset_for_test();
        player::state.screen_width = 1280;
        player::state.screen_height = 720;
        screen::init();
        screen::set_resolution(1920, 1080, 3, 60, 1);
        screen::begin_frame();
        expect(player::state.screen_width == 1920 && player::state.screen_height == 1080,
               "PC hidden window: SetResolution(1920, 1080) updates Screen.width/height to 1920x1080");
    }

    screen::reset_for_test();
    std::printf("screen_test: %s (%d failure(s))\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
