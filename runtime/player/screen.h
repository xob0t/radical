// Screen, the window and application focus, with Unity's semantics.
//
// Radical's window is always a window: Screen.fullScreen and fullScreenMode record what the game
// asked for (and read back as it set them), but the window is never made exclusive full screen
// or borderless. Screen.SetResolution sizes the window's client area (shrunk, keeping its aspect,
// when it doesn't fit the monitor's work area); like Unity it takes effect at the next frame.
//
// Focus: with RADICAL_WINDOW=hidden or noactivate the app counts as focused (the window never
// takes focus by design); with a normal window, focus follows the window's activation. The
// input script can take focus away to test OnApplicationFocus/OnApplicationPause.
#pragma once

#include <cstdint>
#include <vector>

namespace radical::screen {

// UnityEngine.Resolution, field for field: width, height, refreshRateRatio.
struct Resolution {
    int32_t width = 0, height = 0;
    uint32_t numerator = 0, denominator = 1;
};

// From the project settings (player::state must hold them) and the display. Call once at start.
void init();

const std::vector<Resolution>& resolutions();  // the primary display's modes, ascending
Resolution current_resolution();               // the desktop's mode (windowed players)
double refresh_rate();                         // the display's refresh rate, Hz

// UnityEngine.FullScreenMode: 0 ExclusiveFullScreen, 1 FullScreenWindow, 2 MaximizedWindow, 3 Windowed.
int full_screen_mode();
bool full_screen();
void set_full_screen(bool value);
void set_full_screen_mode(int mode);
void set_resolution(int width, int height, int mode, uint32_t refresh_num, uint32_t refresh_den);

// Applies pending size changes to the window and back buffer, at the start of a frame.
void begin_frame();

// Window events (the platform's window code).
void window_resized(int width, int height);  // the user changed the client area
void window_activated(bool active);
void script_focus(bool focused);              // RADICAL_INPUT_SCRIPT "focus 0|1"
bool focused();                               // the app has focus (Application.isFocused)
bool real_focus_matters();                    // a normal window: focus follows activation

// Cursor.visible / Cursor.lockState (0 None, 1 Locked, 2 Confined).
bool cursor_visible();
void set_cursor_visible(bool visible);
int cursor_lock_state();
void set_cursor_lock_state(int state);

}  // namespace radical::screen
