// Inside runtime/input: the device sources begin_frame() pumps. The platform's file
// (window_win32.cpp, xinput_win32.cpp on PC) and the replay script (script.cpp) implement these.
#pragma once

namespace radical::input {

// Platform devices: window messages (keyboard, mouse, focus, size) and gamepads.
void platform_init();
void platform_poll(int frame);
// The platform has actually locked the pointer. Refresh the Screen-space center on resize.
// Relative motion is in Unity's axes (right/up positive), accumulated until the next latch.
void set_mouse_lock(bool locked, float center_x = 0, float center_y = 0);
void mouse_relative(float dx, float dy);
// Posts a key as the window's own WM_KEYDOWN/WM_KEYUP (virtual key, scan code, extended bit)
// for the next platform_poll to deliver. False when there is no window yet or the KeyCode has
// no virtual key; the caller then sets the key directly.
bool post_key_message(int keycode, bool down);
// Posts WM_CLOSE to the window. False when there is no window yet.
bool post_close_message();
// Delivers any queued platform window messages (e.g. posted script WM_KEYDOWN/WM_KEYUP)
// immediately, before an in-frame barrier such as focus loss or script `end` calls release_all().
void platform_flush_messages();

// The script's `end` ran: the platform reads its own devices from now on (the Vita's pad and touch
// panel; XInput pads on PC, when the window isn't hidden or RADICAL_XINPUT=1).
void platform_script_ended();

// RADICAL_INPUT_SCRIPT: events for `frame` go into the live state before the latch.
void script_init();
void script_poll(int frame);
// True while a script drives input: from start-up to its `end`, or for the whole run without one.
bool script_active();
// While suspended: applies the script's next `focus 1` (at or after `frame`), if any.
bool script_resume_focus(int frame);

}  // namespace radical::input
