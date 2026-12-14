// Screen, the window and application focus; see screen.h.
#include "player/screen.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/object.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "player/player.h"

namespace radical::screen {

namespace {

std::vector<Resolution> g_modes;
Resolution g_desktop;
double g_refresh = 60;
bool g_inited = false;

int g_mode = 3;              // FullScreenMode as the game set it
int g_pending_w = 0, g_pending_h = 0;
int g_pending_mode = -1;
bool g_window_resized = false;
int g_resized_w = 0, g_resized_h = 0;

bool g_window_active = true;  // the window's activation (normal windows only)
bool g_script_focus = true;
bool g_cursor_visible = true;
int g_lock_state = 0;

bool g_test_policy_override = false;
bool g_test_fixed_display = false;
int g_test_max_w = 0, g_test_max_h = 0;

bool is_hidden_mode() { return std::strcmp(gfx::window_mode(), "normal") != 0; }

bool is_fixed_display(int& max_w, int& max_h) {
    if (g_test_policy_override) {
        if (!g_test_fixed_display || g_test_max_w <= 0 || g_test_max_h <= 0) return false;
        max_w = g_test_max_w;
        max_h = g_test_max_h;
        return true;
    }
    // RADICAL_FIXED_DISPLAY=<w>x<h>: a fixed display of that size, as on a console (the PS Vita's
    // 960x544), so a PC run shows what the game draws at the console's resolution.
    static const std::pair<int, int> env_display = [] {
        int w = 0, h = 0;
        if (const char* e = std::getenv("RADICAL_FIXED_DISPLAY"); e && std::sscanf(e, "%dx%d", &w, &h) == 2 &&
                                                                  w > 0 && h > 0 && w <= 16384 && h <= 16384)
            return std::pair<int, int>(w, h);
        return std::pair<int, int>(0, 0);
    }();
    if (env_display.first > 0) {
        max_w = env_display.first;
        max_h = env_display.second;
        return true;
    }
    if (!platform::fixed_display()) return false;
    if (platform::window_client_limit(max_w, max_h) && max_w > 0 && max_h > 0) return true;
    if (g_desktop.width > 0 && g_desktop.height > 0) {
        max_w = g_desktop.width;
        max_h = g_desktop.height;
        return true;
    }
    return false;
}

bool query_client_limit(int& max_w, int& max_h) {
    if (g_test_policy_override) {
        if (g_test_max_w <= 0 || g_test_max_h <= 0) return false;
        max_w = g_test_max_w;
        max_h = g_test_max_h;
        return true;
    }
    return platform::window_client_limit(max_w, max_h);
}

// Fits a client size into the fixed display or monitor work area (less the window frame).
void fit_to_work_area(int& w, int& h, bool* clamped_fixed = nullptr) {
    if (clamped_fixed) *clamped_fixed = false;
    int max_w = 0, max_h = 0;
    if (is_fixed_display(max_w, max_h)) {
        const int orig_w = w, orig_h = h;
        fit_size_for_display(w, h, true, max_w, max_h);
        if (clamped_fixed) *clamped_fixed = (w != orig_w || h != orig_h);
        return;
    }
    if (std::strcmp(gfx::window_mode(), "hidden") == 0) return;  // never shown: any size
    if (!query_client_limit(max_w, max_h)) return;
    fit_size_for_display(w, h, false, max_w, max_h);
}

void apply_size(int w, int h, const char* why) {
    int fw = w, fh = h;
    bool fixed = false;
    fit_to_work_area(fw, fh, &fixed);
    if (fw != w || fh != h) {
        if (fixed)
            RLOG("screen", "%dx%d clamped to fixed display %dx%d", w, h, fw, fh);
        else
            RLOG("screen", "%dx%d does not fit the work area: window %dx%d", w, h, fw, fh);
    }
    if (fw == player::state.screen_width && fh == player::state.screen_height) return;
    RLOG("screen", "screen %dx%d -> %dx%d (%s)", player::state.screen_width, player::state.screen_height, fw, fh, why);
    player::state.screen_width = fw;
    player::state.screen_height = fh;
    bump_canvas_drive_generation();
    if (gfx::Device* dev = gfx::existing_device()) dev->resize(fw, fh);
    else gfx::set_window_size(fw, fh);
}

}  // namespace

void init() {
    if (g_inited) return;
    g_inited = true;
    std::vector<platform::DisplayMode> modes;
    platform::DisplayMode current;
    platform::display_modes(modes, current);
    for (const platform::DisplayMode& dm : modes) {
        Resolution r{int32_t(dm.width), int32_t(dm.height), dm.hz, 1};
        bool dup = false;
        for (const Resolution& m : g_modes)
            dup |= m.width == r.width && m.height == r.height && m.numerator == r.numerator;
        if (!dup) g_modes.push_back(r);
    }
    std::sort(g_modes.begin(), g_modes.end(), [](const Resolution& a, const Resolution& b) {
        if (a.width != b.width) return a.width < b.width;
        if (a.height != b.height) return a.height < b.height;
        return double(a.numerator) / a.denominator < double(b.numerator) / b.denominator;
    });
    if (current.width > 0) {
        g_desktop = {int32_t(current.width), int32_t(current.height), current.hz, 1};
        if (current.hz > 1) g_refresh = current.hz;
    }
    if (g_modes.empty()) g_modes.push_back(g_desktop);

    const auto& s = assets::settings();
    // PlayerSettings.fullscreenMode: Unity starts a full-screen mode at the desktop's size, and
    // Windowed at defaultScreenWidth x Height. Radical's window takes that size (fitted to the
    // work area when shown); the game usually picks its own with SetResolution in its first frames.
    g_mode = assets::is_open() ? s.fullscreen_mode : 3;
    player::state.full_screen = g_mode != 3;
    int w = assets::is_open() ? s.default_screen_width : player::state.screen_width;
    int h = assets::is_open() ? s.default_screen_height : player::state.screen_height;
    if (g_mode != 3 && g_desktop.width > 0) {
        w = g_desktop.width;
        h = g_desktop.height;
    }
    if (w <= 0 || h <= 0) {
        w = 1024;
        h = 768;
    }
    fit_to_work_area(w, h);
    player::state.screen_width = w;
    player::state.screen_height = h;
    gfx::set_window_size(w, h);
    RLOG("screen",
         "display %dx%d @ %.0f Hz, %zu modes; PlayerSettings fullscreenMode %d, %dx%d, runInBackground %d; window %dx%d (%s)",
         g_desktop.width, g_desktop.height, g_refresh, g_modes.size(), g_mode, s.default_screen_width,
         s.default_screen_height, int(s.run_in_background), w, h, gfx::window_mode());
}

const std::vector<Resolution>& resolutions() { return g_modes; }
Resolution current_resolution() { return g_desktop; }
double refresh_rate() { return g_refresh; }

int full_screen_mode() { return g_mode; }
bool full_screen() { return player::state.full_screen; }

void set_full_screen(bool value) {
    // Unity: true switches to the project's full-screen mode (FullScreenWindow when that is
    // Windowed), false to Windowed. It applies at the end of the frame.
    int mode = value ? (assets::settings().fullscreen_mode != 3 ? assets::settings().fullscreen_mode : 1) : 3;
    if (g_pending_mode < 0 ? mode == g_mode : mode == g_pending_mode) return;
    RLOG("screen", "Screen.fullScreen = %d (mode %d; the window stays a window)", int(value), mode);
    g_pending_mode = mode;
}

void set_full_screen_mode(int mode) {
    if (mode < 0 || mode > 3) return;
    RLOG("screen", "Screen.fullScreenMode = %d (the window stays a window)", mode);
    g_pending_mode = mode;
}

void set_resolution(int width, int height, int mode, uint32_t num, uint32_t den) {
    RLOG("screen", "Screen.SetResolution(%d, %d, mode %d, %u/%u Hz)", width, height, mode, num, den ? den : 1);
    if (width <= 0 || height <= 0) return;
    g_pending_w = width;
    g_pending_h = height;
    if (mode >= 0 && mode <= 3) g_pending_mode = mode;
}

void begin_frame() {
    if (g_pending_mode >= 0) {
        g_mode = g_pending_mode;
        player::state.full_screen = g_mode != 3;
        g_pending_mode = -1;
    }
    if (g_pending_w > 0) {
        apply_size(g_pending_w, g_pending_h, "SetResolution");
        g_pending_w = g_pending_h = 0;
        g_window_resized = false;
    } else if (g_window_resized) {
        g_window_resized = false;
        if (g_resized_w > 0 && g_resized_h > 0) apply_size(g_resized_w, g_resized_h, "window resized");
    }
}

void window_resized(int width, int height) {
    if (width == player::state.screen_width && height == player::state.screen_height) return;
    g_window_resized = true;
    g_resized_w = width;
    g_resized_h = height;
}

void window_activated(bool active) { g_window_active = active; }
void script_focus(bool focused) { g_script_focus = focused; }
bool real_focus_matters() { return !is_hidden_mode(); }
bool focused() { return g_script_focus && (!real_focus_matters() || g_window_active); }

bool cursor_visible() { return g_cursor_visible; }
void set_cursor_visible(bool visible) {
    g_cursor_visible = visible;
    player::state.cursor_visible = visible;
}
int cursor_lock_state() { return g_lock_state; }
void set_cursor_lock_state(int state) { g_lock_state = state < 0 || state > 2 ? 0 : state; }

void fit_size_for_display(int& w, int& h, bool fixed_display, int max_w, int max_h) {
    if (max_w <= 0 || max_h <= 0) return;
    if (fixed_display) {
        w = max_w;
        h = max_h;
        return;
    }
    if (w <= max_w && h <= max_h) return;
    const double s = std::min(double(max_w) / w, double(max_h) / h);
    w = std::max(1, int(w * s));
    h = std::max(1, int(h * s));
}

void reset_for_test() {
    g_modes.clear();
    g_desktop = {};
    g_refresh = 60;
    g_inited = false;
    g_mode = 3;
    g_pending_w = g_pending_h = 0;
    g_pending_mode = -1;
    g_window_resized = false;
    g_resized_w = g_resized_h = 0;
    g_window_active = true;
    g_script_focus = true;
    g_cursor_visible = true;
    g_lock_state = 0;
    g_test_policy_override = false;
    g_test_fixed_display = false;
    g_test_max_w = g_test_max_h = 0;
}

void set_display_policy_for_test(bool override_active, bool fixed_display, int max_w, int max_h) {
    g_test_policy_override = override_active;
    g_test_fixed_display = fixed_display;
    g_test_max_w = max_w;
    g_test_max_h = max_h;
}

}  // namespace radical::screen
