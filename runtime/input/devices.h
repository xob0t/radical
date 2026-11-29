// Inside runtime/input: the device sources begin_frame() pumps. The platform's file
// (window_win32.cpp, xinput_win32.cpp on PC) and the replay script (script.cpp) implement these.
#pragma once

namespace radical::input {

// Platform devices: window messages (keyboard, mouse, focus, size) and gamepads.
void platform_init();
void platform_poll(int frame);

// RADICAL_INPUT_SCRIPT: events for `frame` go into the live state before the latch.
void script_init();
void script_poll(int frame);
bool script_active();

}  // namespace radical::input
