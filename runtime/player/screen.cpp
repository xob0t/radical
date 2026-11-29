// Screen, the window and application focus; see screen.h.
#include "player/screen.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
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

bool is_hidden_mode() { return std::strcmp(gfx::window_mode(), "normal") != 0; }

// Fits a client size into the monitor's work area (less the window frame), keeping its aspect.
void fit_to_work_area(int& w, int& h) {
    if (std::strcmp(gfx::window_mode(), "hidden") == 0) return;  // never shown: any size
    RECT work;
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) return;
    RECT frame = {0, 0, 0, 0};
    AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
    int max_w = (work.right - work.left) - (frame.right - frame.left);
    int max_h = (work.bottom - work.top) - (frame.bottom - frame.top);
    if (w <= max_w && h <= max_h) return;
    double s = std::min(double(max_w) / w, double(max_h) / h);
    w = std::max(1, int(w * s));
    h = std::max(1, int(h * s));
}

void apply_size(int w, int h, const char* why) {
    int fw = w, fh = h;
    fit_to_work_area(fw, fh);
    if (fw != w || fh != h) RLOG("screen", "%dx%d does not fit the work area: window %dx%d", w, h, fw, fh);
    if (fw == player::state.screen_width && fh == player::state.screen_height) return;
    RLOG("screen", "screen %dx%d -> %dx%d (%s)", player::state.screen_width, player::state.screen_height, fw, fh, why);
    player::state.screen_width = fw;
    player::state.screen_height = fh;
    if (gfx::Device* dev = gfx::existing_device()) dev->resize(fw, fh);
    else gfx::set_window_size(fw, fh);
}

}  // namespace

void init() {
    if (g_inited) return;
    g_inited = true;
    DEVMODEW dm = {};
    dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++) {
        if (dm.dmBitsPerPel != 32 && dm.dmBitsPerPel != 0) continue;
        Resolution r{int32_t(dm.dmPelsWidth), int32_t(dm.dmPelsHeight), dm.dmDisplayFrequency, 1};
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
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
        g_desktop = {int32_t(dm.dmPelsWidth), int32_t(dm.dmPelsHeight), dm.dmDisplayFrequency, 1};
        if (dm.dmDisplayFrequency > 1) g_refresh = dm.dmDisplayFrequency;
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

}  // namespace radical::screen
