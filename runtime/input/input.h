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
#include <string_view>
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
int keycode_from_enum_name(std::string_view name);
int keycode_from_key_name(std::string_view name);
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
// The joystick's name now ("" when none is connected there).
std::string joystick_name(int number);
void joystick_button(int number, int button, bool down);
void joystick_axis(int number, int axis, float value);
// Focus loss releases every key and button, as Unity's player does (and cancels touches).
void release_all();

// Touch screens: a device contact `source` (any number, unique while that contact lasts) is down
// at x, y (pixels, origin bottom-left), or lifted. Each contact is a finger with Unity's
// fingerId, the lowest one free. With simulate_mouse_with_touches (Unity's default), the finger
// that starts a gesture (the first one down while none is) moves the mouse and holds Mouse0; a
// second finger never takes the mouse over, so lifting the first is a clean Mouse0 up.
void touch_contact(int source, bool down, float x, float y);
void set_touch_supported(bool supported);
void set_simulate_mouse_with_touches(bool on);
void set_multi_touch_enabled(bool on);  // off: only the first finger is reported

// PS Vita rear touch panel (SCE_TOUCH_PORT_BACK): a device contact `source` (unique while that
// contact lasts) is down at normalized (x, y) in [0, 1] (origin bottom-left: x=0 left, y=0
// bottom), or lifted. Independent of front touches: never enters touch_count()/get_touch(),
// never simulates mouse input, and always tracks multi-touch contacts.
void back_touch_contact(int source, bool down, float x, float y);
void set_back_touch_supported(bool supported);

// --- frame -----------------------------------------------------------------------------------
// Pumps devices (window messages, XInput, the replay script for `frame`) and latches the state.
// `dt` is the frame's unscaled delta time, for the axes' gravity and sensitivity.
void begin_frame(int frame, float dt);
// Once, before the first frame and before any script's Awake: reads the axes, opens the devices and the script,
// and publishes the joysticks there at start-up (the platform's, and the script's `frame -1 connect`), so
// Input.GetJoystickNames names them from the start, as Unity's player does.
void init();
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
// UnityEngine.TouchPhase.
enum class TouchPhase : int32_t { Began = 0, Moved = 1, Stationary = 2, Ended = 3, Canceled = 4 };
// One latched touch (UnityEngine.Touch's fields).
struct Touch {
    int32_t finger_id = 0;
    float x = 0, y = 0;          // position
    float raw_x = 0, raw_y = 0;  // where the contact began
    float dx = 0, dy = 0;        // since the previous frame (0 when it began)
    float dt = 0;                // seconds since its position last changed
    int32_t tap_count = 1;
    TouchPhase phase = TouchPhase::Began;
};
// Touches of this frame: the fingers down, and those lifted since the previous frame (Ended,
// reported once). A finger that went down and up between two frames reads Ended.
int touch_count();
bool get_touch(int index, Touch& out);  // false if index is out of range
bool touch_supported();
bool simulate_mouse_with_touches();
bool multi_touch_enabled();
// Rear touch panel contacts of this frame (same lifecycle as front touches, normalized [0, 1]
// coordinates with origin bottom-left).
int back_touch_count();
bool get_back_touch(int index, Touch& out);  // false if index is out of range
bool back_touch_supported();
// Joystick names, index = number - 1, "" for a gap (Unity keeps gaps for unplugged pads).
std::vector<std::string> joystick_names();

// InputManager axes by name. False in `found` when no axis has the name (Unity throws then). A name the
// InputManager doesn't define of the form "joystick <n> analog <a>" reads that joystick's axis as the device
// reports it (Radical's extension; Unity throws).
float get_axis(std::string_view name, bool raw, bool* found = nullptr);
bool get_button(std::string_view name, int which /*0 held, 1 down, 2 up*/, bool* found = nullptr);
void reset_input_axes();

}  // namespace radical::input
