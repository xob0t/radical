// Inside runtime/input: the device sources begin_frame() pumps. The platform's file
// (window_win32.cpp, xinput_win32.cpp on PC) and the replay script (script.cpp) implement these.
#pragma once

namespace radical::input {

// Platform devices: window messages (keyboard, mouse, focus, size) and gamepads.
void platform_init();
void platform_poll(int frame);
// Posts a key as the window's own WM_KEYDOWN/WM_KEYUP (virtual key, scan code, extended bit)
// for the next platform_poll to deliver. False when there is no window yet or the KeyCode has
// no virtual key; the caller then sets the key directly.
bool post_key_message(int keycode, bool down);
// Posts WM_CLOSE to the window. False when there is no window yet.
bool post_close_message();

// RADICAL_INPUT_SCRIPT: events for `frame` go into the live state before the latch.
void script_init();
void script_poll(int frame);
bool script_active();
// While suspended: applies the script's next `focus 1` (at or after `frame`), if any.
bool script_resume_focus(int frame);

}  // namespace radical::input
