// Unity's legacy Input manager: keys by KeyCode, mouse, joysticks, and the InputManager axes.
//
// Devices (the window's keyboard and mouse, XInput pads, the replay script) write into a live
// state at any time through the event functions below. begin_frame() latches that state once
// per frame, before any script runs, and every query reads the latched copy, so FixedUpdate and
// Update of one frame see the same keys and GetKeyDown/GetKeyUp are true for exactly one frame,
// as in Unity. Press and release edges are kept apart from the held state: a key pressed and
// released between two latches reads GetKeyDown and GetKeyUp in the same frame, GetKey false.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace radical::input {

// UnityEngine.KeyCode values used by the device code.
namespace key {
constexpr int None = 0;
constexpr int Mouse0 = 323;           // Mouse0..Mouse6
constexpr int JoystickButton0 = 330;  // any joystick, buttons 0..19
constexpr int Joystick1Button0 = 350; // joystick n button b: 350 + (n - 1) * 20 + b, n 1..8
constexpr int Last = 680;             // F24 is 678
}  // namespace key

constexpr int kMaxJoysticks = 16;     // Unity's legacy Input numbers joysticks 1..16
constexpr int kJoystickButtons = 20;  // KeyCode has buttons 0..19
constexpr int kJoystickAxes = 28;     // "joystick n analog 0..27" / InputManager axis 0..27

// Unity's KeyCode for a name: the enum's own spelling ("Return", "Joystick1Button0",
// case-insensitive) or Unity's key-name strings ("return", "left shift", "[1]", "joystick 1
// button 0", "mouse 0"). key::None when unknown.
int keycode_from_enum_name(const std::string& name);
int keycode_from_key_name(const std::string& name);
// The KeyCode's enum name, for logs ("Return"); "KeyCode(n)" when it has none.
std::string keycode_name(int code);

// --- device events (any time; they reach scripts at the next latch) ---------------------------
void key_event(int keycode, bool down);
void text_input(char32_t c);                 // Input.inputString
void mouse_move(float x, float y);           // window client pixels, origin bottom-left
void mouse_scroll(float dx, float dy);       // notches
void mouse_present(bool present);
// Joysticks: number 1..16. connect() names the joystick (Input.GetJoystickNames); an empty name
// disconnects it and releases its buttons and axes.
void joystick_connect(int number, const std::string& name);
void joystick_button(int number, int button, bool down);
void joystick_axis(int number, int axis, float value);
// Focus loss releases every key and button, as Unity's player does.
void release_all();

// --- frame -----------------------------------------------------------------------------------
// Pumps devices (window messages, XInput, the replay script for `frame`) and latches the state.
// `dt` is the frame's unscaled delta time, for the axes' gravity and sensitivity.
void begin_frame(int frame, float dt);
void init();  // once, before the first frame: reads the axes, opens the devices and the script
// True when RADICAL_INPUT_SCRIPT names a script with errors (the run must not start).
bool script_failed();
// While the player is suspended (no frames run): pumps the devices, and lets an input script
// give focus back with its next `focus 1`.
void poll_suspended(int frame);

// --- queries (latched) ----------------------------------------------------------------------
bool get_key(int keycode);
bool get_key_down(int keycode);
bool get_key_up(int keycode);
bool any_key();
bool any_key_down();
const std::u16string& input_string();
bool get_mouse_button(int button);
bool get_mouse_button_down(int button);
bool get_mouse_button_up(int button);
void get_mouse_position(float& x, float& y);
void mouse_scroll_delta(float& x, float& y);
bool mouse_present();
// Joystick names, index = number - 1, "" for a gap (Unity keeps gaps for unplugged pads).
std::vector<std::string> joystick_names();

// InputManager axes by name. False in `found` when no axis has the name (Unity throws then).
float get_axis(const std::string& name, bool raw, bool* found = nullptr);
bool get_button(const std::string& name, int which /*0 held, 1 down, 2 up*/, bool* found = nullptr);
void reset_input_axes();

}  // namespace radical::input
