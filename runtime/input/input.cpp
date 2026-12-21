// Unity's legacy Input manager over the live device state; see input.h.
#include "input/input.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_map>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "input/devices.h"

namespace radical::input {

namespace {

// --- KeyCode names ---------------------------------------------------------------------------

struct KeyName {
    int code;
    const char* enum_name;
    const char* key_name;  // Unity's string name (Input.GetKey(string), InputManager buttons)
};

std::vector<KeyName> build_key_names() {
    std::vector<KeyName> k = {
        {8, "Backspace", "backspace"}, {9, "Tab", "tab"}, {12, "Clear", "clear"}, {13, "Return", "return"},
        {19, "Pause", "pause"}, {27, "Escape", "escape"}, {32, "Space", "space"}, {33, "Exclaim", "!"},
        {34, "DoubleQuote", "\""}, {35, "Hash", "#"}, {36, "Dollar", "$"}, {37, "Percent", "%"},
        {38, "Ampersand", "&"}, {39, "Quote", "'"}, {40, "LeftParen", "("}, {41, "RightParen", ")"},
        {42, "Asterisk", "*"}, {43, "Plus", "+"}, {44, "Comma", ","}, {45, "Minus", "-"}, {46, "Period", "."},
        {47, "Slash", "/"}, {58, "Colon", ":"}, {59, "Semicolon", ";"}, {60, "Less", "<"}, {61, "Equals", "="},
        {62, "Greater", ">"}, {63, "Question", "?"}, {64, "At", "@"}, {91, "LeftBracket", "["},
        {92, "Backslash", "\\"}, {93, "RightBracket", "]"}, {94, "Caret", "^"}, {95, "Underscore", "_"},
        {96, "BackQuote", "`"}, {123, "LeftCurlyBracket", "{"}, {124, "Pipe", "|"}, {125, "RightCurlyBracket", "}"},
        {126, "Tilde", "~"}, {127, "Delete", "delete"}, {266, "KeypadPeriod", "[.]"}, {267, "KeypadDivide", "[/]"},
        {268, "KeypadMultiply", "[*]"}, {269, "KeypadMinus", "[-]"}, {270, "KeypadPlus", "[+]"},
        {271, "KeypadEnter", "enter"}, {272, "KeypadEquals", "equals"}, {273, "UpArrow", "up"},
        {274, "DownArrow", "down"}, {275, "RightArrow", "right"}, {276, "LeftArrow", "left"}, {277, "Insert", "insert"},
        {278, "Home", "home"}, {279, "End", "end"}, {280, "PageUp", "page up"}, {281, "PageDown", "page down"},
        {300, "Numlock", "numlock"}, {301, "CapsLock", "caps lock"}, {302, "ScrollLock", "scroll lock"},
        {303, "RightShift", "right shift"}, {304, "LeftShift", "left shift"}, {305, "RightControl", "right ctrl"},
        {306, "LeftControl", "left ctrl"}, {307, "RightAlt", "right alt"}, {308, "LeftAlt", "left alt"},
        {309, "RightMeta", "right cmd"}, {310, "LeftMeta", "left cmd"}, {311, "LeftWindows", "left windows"},
        {312, "RightWindows", "right windows"}, {313, "AltGr", "alt gr"}, {315, "Help", "help"}, {316, "Print", "print"},
        {317, "SysReq", "sys req"}, {318, "Break", "break"}, {319, "Menu", "menu"}, {321, "WheelUp", "wheel up"},
        {322, "WheelDown", "wheel down"},
    };
    static std::vector<std::string> storage;  // generated names, kept alive for the const char*s
    storage.reserve(1200);
    auto add = [&](int code, std::string e, std::string n) {
        storage.push_back(std::move(e));
        const char* ep = storage.back().c_str();
        storage.push_back(std::move(n));
        k.push_back({code, ep, storage.back().c_str()});
    };
    for (int i = 0; i <= 9; i++) add(48 + i, "Alpha" + std::to_string(i), std::to_string(i));
    for (int i = 0; i < 26; i++) add(97 + i, std::string(1, char('A' + i)), std::string(1, char('a' + i)));
    for (int i = 0; i <= 9; i++) add(256 + i, "Keypad" + std::to_string(i), "[" + std::to_string(i) + "]");
    for (int i = 1; i <= 15; i++) add(281 + i, "F" + std::to_string(i), "f" + std::to_string(i));
    for (int i = 16; i <= 24; i++) add(670 + i - 16, "F" + std::to_string(i), "f" + std::to_string(i));
    for (int i = 0; i <= 6; i++) add(key::Mouse0 + i, "Mouse" + std::to_string(i), "mouse " + std::to_string(i));
    for (int b = 0; b < kJoystickButtons; b++)
        add(key::JoystickButton0 + b, "JoystickButton" + std::to_string(b), "joystick button " + std::to_string(b));
    for (int j = 1; j <= 8; j++)
        for (int b = 0; b < kJoystickButtons; b++)
            add(key::Joystick1Button0 + (j - 1) * kJoystickButtons + b,
                "Joystick" + std::to_string(j) + "Button" + std::to_string(b),
                "joystick " + std::to_string(j) + " button " + std::to_string(b));
    return k;
}

const std::vector<KeyName>& key_names() {
    static const std::vector<KeyName> names = build_key_names();
    return names;
}

std::string_view to_lower_view(std::string_view s, char (&buf)[64], std::string& spill) {
    if (s.size() <= sizeof buf) {
        for (size_t i = 0; i < s.size(); i++) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            buf[i] = (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : char(c);
        }
        return std::string_view(buf, s.size());
    }
    spill.resize(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        spill[i] = (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : char(c);
    }
    return spill;
}

const std::unordered_map<std::string_view, int>& key_name_map() {
    static const std::unordered_map<std::string_view, int> map = [] {
        std::unordered_map<std::string_view, int> m;
        const auto& names = key_names();
        m.reserve(names.size() + 4);
        m.emplace("left super", 311);
        m.emplace("right super", 312);
        for (const KeyName& k : names) m.emplace(std::string_view(k.key_name), k.code);
        return m;
    }();
    return map;
}

const std::unordered_map<std::string_view, int>& enum_name_map() {
    struct EnumMap {
        std::deque<std::string> storage;
        std::unordered_map<std::string_view, int> map;
        EnumMap() {
            const auto& names = key_names();
            map.reserve(names.size() + 8);
            map.emplace("leftcommand", 310);
            map.emplace("leftapple", 310);
            map.emplace("rightcommand", 309);
            map.emplace("rightapple", 309);
            for (const KeyName& k : names) {
                std::string lo(k.enum_name);
                for (char& c : lo) {
                    const unsigned char uc = static_cast<unsigned char>(c);
                    if (uc >= 'A' && uc <= 'Z') c = char(uc + ('a' - 'A'));
                }
                storage.push_back(std::move(lo));
                map.emplace(std::string_view(storage.back()), k.code);
            }
        }
    };
    static const EnumMap m;
    return m.map;
}

// --- state -----------------------------------------------------------------------------------

constexpr int kKeys = key::Last + 1;

struct Snapshot {
    std::array<bool, kKeys> keys{};  // held at the latch (GetKey)
    std::array<bool, kKeys> down{};  // went down since the previous latch (GetKeyDown)
    std::array<bool, kKeys> up{};    // went up since the previous latch (GetKeyUp)
    float axes[kMaxJoysticks + 1][kJoystickAxes] = {};
    float mouse_x = 0, mouse_y = 0;
    float scroll_x = 0, scroll_y = 0;
};

struct Joystick {
    std::string name;  // empty: not connected
    bool buttons[kJoystickButtons] = {};
    bool down_edge[kJoystickButtons] = {};  // since the last latch
    bool up_edge[kJoystickButtons] = {};
    float axes[kJoystickAxes] = {};
};

// Live state, written by devices.
// Held state plus the press and release edges seen since the last latch, kept apart so that a
// press and release (or release and press) between two latches keeps both edges.
std::array<bool, kKeys> g_live{};
std::array<bool, kKeys> g_down_edge{};
std::array<bool, kKeys> g_up_edge{};
Joystick g_joy[kMaxJoysticks + 1];    // 1..16
float g_mouse_x = 0, g_mouse_y = 0, g_scroll_x = 0, g_scroll_y = 0;
float g_mouse_dx = 0, g_mouse_dy = 0;
bool g_mouse_locked = false;
bool g_rebase_mouse = false, g_mouse_moved = false;
bool g_mouse_present = true;
std::u16string g_text;

// Touch: live fingers (lifted ones stay until the next latch reports them Ended).
// Shared between the front touch screen (pixels) and the PS Vita rear touch panel (normalized [0, 1]).
struct Finger {
    int source = -1;  // the device's contact; -1 once lifted
    int32_t finger_id = 0;
    float x = 0, y = 0, start_x = 0, start_y = 0;
    float last_x = 0, last_y = 0;  // at the previous latch
    float since_change = 0;
    bool began = true;     // not latched yet
    bool ended = false;    // lifted since the previous latch
    bool canceled = false;
};

struct TouchSurface {
    std::vector<Finger> fingers;
    std::vector<Touch> latched;

    Finger* find(int source) {
        if (source < 0) return nullptr;
        for (Finger& g : fingers)
            if (g.source == source) return &g;
        return nullptr;
    }

    // Updates a device contact (`source >= 0`). Returns true if a new contact was created.
    bool contact(int source, bool down, float x, float y, bool* any_down_before = nullptr) {
        if (source < 0) return false;
        Finger* f = find(source);
        if (down) {
            bool created = false;
            if (!f) {
                int32_t id = 0;
                for (bool taken = true; taken; id += taken) {
                    taken = false;
                    for (const Finger& g : fingers) taken = taken || g.finger_id == id;
                }
                if (any_down_before) {
                    *any_down_before = false;
                    for (const Finger& g : fingers) *any_down_before = *any_down_before || g.source >= 0;
                }
                fingers.push_back(Finger());
                f = &fingers.back();
                f->source = source;
                f->finger_id = id;
                f->start_x = f->last_x = x;
                f->start_y = f->last_y = y;
                created = true;
            }
            f->x = x;
            f->y = y;
            return created;
        }
        if (f) {
            f->x = x;
            f->y = y;
            f->source = -1;
            f->ended = true;
        }
        return false;
    }

    void cancel_all() {
        for (Finger& f : fingers)
            if (f.source >= 0) {
                f.source = -1;
                f.ended = f.canceled = true;
            }
    }

    // Each finger's phase for this frame, then the lifted ones go.
    void latch(float dt, bool multi_touch) {
        latched.clear();
        for (Finger& f : fingers) {
            Touch t;
            t.finger_id = f.finger_id;
            t.x = f.x;
            t.y = f.y;
            t.raw_x = f.start_x;
            t.raw_y = f.start_y;
            const bool moved = f.x != f.last_x || f.y != f.last_y;
            if (!f.began) {
                t.dx = f.x - f.last_x;
                t.dy = f.y - f.last_y;
            }
            f.since_change += dt;
            t.dt = f.began ? 0 : f.since_change;
            if (f.canceled) t.phase = TouchPhase::Canceled;
            else if (f.ended) t.phase = TouchPhase::Ended;
            else if (f.began) t.phase = TouchPhase::Began;
            else if (moved) t.phase = TouchPhase::Moved;
            else t.phase = TouchPhase::Stationary;
            if (f.began || moved) f.since_change = 0;
            f.began = false;
            f.last_x = f.x;
            f.last_y = f.y;
            if (multi_touch || latched.empty()) latched.push_back(t);
        }
        fingers.erase(std::remove_if(fingers.begin(), fingers.end(), [](const Finger& f) { return f.ended; }),
                      fingers.end());
    }
};

TouchSurface g_front_touch;
TouchSurface g_back_touch;
int g_mouse_source = -1;       // the front-touch contact simulating the mouse
bool g_touch_supported = false, g_simulate_mouse = true, g_multi_touch = true;
bool g_back_touch_supported = false;

float clamp01(float v) {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, 0.0f, 1.0f);
}

// Latched.
Snapshot g_cur;
std::u16string g_input_string;
std::vector<std::string> g_joystick_names;
float g_frame_dt = 0;

// InputManager axes with their smoothed values.
struct Axis {
    serialize::unity::InputAxis def;
    int pos = 0, neg = 0, alt_pos = 0, alt_neg = 0;  // KeyCodes
    float smooth = 0;  // key axes: the smoothed value before invert
    float value = 0;   // GetAxis
    float raw = 0;     // GetAxisRaw
};
std::vector<Axis> g_axes;
std::deque<std::string> g_axis_names;  // pointer-stable keys for g_axis_index
std::unordered_map<std::string_view, std::vector<size_t>> g_axis_index;
bool g_inited = false;

bool valid(int code) { return code > 0 && code < kKeys; }

int joystick_key(int number, int button) {
    if (number < 1 || number > 8 || button < 0 || button >= kJoystickButtons) return key::None;
    return key::Joystick1Button0 + (number - 1) * kJoystickButtons + button;
}

// A key-type axis button that names "joystick button b" belongs to the axis's own joystick.
int axis_button(const std::string& name, int joy_num) {
    if (name.empty()) return key::None;
    int code = keycode_from_key_name(name);
    if (code == key::None) {
        RWARN_ONCE_KEY("input", name.c_str(), "InputManager button '%s' is not a key name Unity knows", name.c_str());
        return code;
    }
    if (joy_num > 0 && code >= key::JoystickButton0 && code < key::JoystickButton0 + kJoystickButtons)
        code = joystick_key(joy_num, code - key::JoystickButton0);
    return code;
}

float move_towards(float v, float target, float step) {
    if (std::fabs(target - v) <= step) return target;
    return v + (target > v ? step : -step);
}

// Input.GetJoystickNames from the live joysticks: index = number - 1, "" for a gap. Unity's list ends at the
// last joystick it ever saw; trailing gaps are dropped here.
void publish_joystick_names() {
    int last = kMaxJoysticks;
    while (last >= 1 && g_joy[last].name.empty()) --last;
    g_joystick_names.clear();
    g_joystick_names.reserve(size_t(last));
    for (int n = 1; n <= last; n++) g_joystick_names.push_back(g_joy[n].name);
}

void update_axes(float dt, float mouse_dx, float mouse_dy) {
    const Snapshot& s = g_cur;
    for (Axis& a : g_axes) {
        const auto& d = a.def;
        float raw = 0, value = 0;
        if (d.type == 0) {
            auto held = [&](int code) { return valid(code) && s.keys[size_t(code)]; };
            bool pos = held(a.pos) || held(a.alt_pos);
            bool neg = held(a.neg) || held(a.alt_neg);
            float target = float(pos) - float(neg);
            raw = target;
            value = a.smooth;
            if (d.snap && target != 0 && value * target < 0) value = 0;
            if (target != 0) {
                value = d.sensitivity <= 0 ? target : move_towards(value, target, d.sensitivity * dt);
            } else {
                value = d.gravity <= 0 ? 0 : move_towards(value, 0, d.gravity * dt);
            }
        } else if (d.type == 1) {
            // Mouse movement: axis 0 x, 1 y (pixels or locked mouse counts), 2 the scroll wheel.
            float delta = d.axis == 0 ? mouse_dx : d.axis == 1 ? mouse_dy : s.scroll_y;
            raw = value = delta * d.sensitivity;
        } else if (d.type == 2) {
            if (d.axis >= 0 && d.axis < kJoystickAxes) {
                float v = 0;
                if (d.joy_num > 0 && d.joy_num <= kMaxJoysticks) {
                    v = s.axes[d.joy_num][d.axis];
                } else {
                    for (int j = 1; j <= kMaxJoysticks; j++)
                        if (std::fabs(s.axes[j][d.axis]) > std::fabs(v)) v = s.axes[j][d.axis];
                }
                if (std::fabs(v) < d.dead) v = 0;
                raw = value = std::clamp(v * (d.sensitivity > 0 ? d.sensitivity : 1.0f), -1.0f, 1.0f);
            }
        }
        a.smooth = value;  // smoothing runs on the uninverted value
        a.raw = d.invert ? -raw : raw;
        a.value = d.invert ? -value : value;
    }
}

}  // namespace

// --- names -----------------------------------------------------------------------------------

int keycode_from_enum_name(std::string_view name) {
    char buf[64];
    std::string spill;
    const std::string_view n = to_lower_view(name, buf, spill);
    const auto& map = enum_name_map();
    auto it = map.find(n);
    return it != map.end() ? it->second : key::None;
}

int keycode_from_key_name(std::string_view name) {
    char buf[64];
    std::string spill;
    const std::string_view n = to_lower_view(name, buf, spill);
    const auto& map = key_name_map();
    auto it = map.find(n);
    return it != map.end() ? it->second : key::None;
}

std::string keycode_name(int code) {
    for (const KeyName& k : key_names())
        if (k.code == code) return k.enum_name;
    return "KeyCode(" + std::to_string(code) + ")";
}

// --- events ----------------------------------------------------------------------------------

void key_event(int code, bool down) {
    if (!valid(code)) return;
    bool& live = g_live[size_t(code)];
    if (down && !live) g_down_edge[size_t(code)] = true;
    if (!down && live) g_up_edge[size_t(code)] = true;
    live = down;
}

void text_input(char32_t c) {
    if (c < 0x10000) {
        g_text.push_back(char16_t(c));
    } else {
        c -= 0x10000;
        g_text.push_back(char16_t(0xD800 + (c >> 10)));
        g_text.push_back(char16_t(0xDC00 + (c & 0x3FF)));
    }
}

void mouse_move(float x, float y) {
    if (g_mouse_locked) return;
    g_mouse_x = x;
    g_mouse_y = y;
    g_mouse_moved = true;
}

void set_mouse_lock(bool locked, float center_x, float center_y) {
    if (locked != g_mouse_locked) {
        g_mouse_locked = locked;
        g_mouse_dx = g_mouse_dy = 0;
        // The first absolute sample after unlock can arrive several frames later.
        g_rebase_mouse = !locked;
        g_mouse_moved = false;
    }
    if (locked) {
        g_mouse_x = center_x;
        g_mouse_y = center_y;
    }
}

void mouse_relative(float dx, float dy) {
    if (!g_mouse_locked) return;
    g_mouse_dx += dx;
    g_mouse_dy += dy;
}

void mouse_scroll(float dx, float dy) {
    g_scroll_x += dx;
    g_scroll_y += dy;
}

void mouse_present(bool present) { g_mouse_present = present; }

void joystick_connect(int number, const std::string& name) {
    if (number < 1 || number > kMaxJoysticks) return;
    Joystick& j = g_joy[number];
    if (j.name == name) return;
    RLOG("input", "joystick %d %s%s%s", number, name.empty() ? "disconnected" : "connected: '",
         name.c_str(), name.empty() ? "" : "'");
    if (name.empty()) {
        for (int b = 0; b < kJoystickButtons; b++) joystick_button(number, b, false);
        std::memset(j.axes, 0, sizeof j.axes);
    }
    j.name = name;
    publish_joystick_names();
}

std::string joystick_name(int number) {
    if (number < 1 || number > kMaxJoysticks) return std::string();
    return g_joy[number].name;
}

void joystick_button(int number, int button, bool down) {
    if (number < 1 || number > kMaxJoysticks || button < 0 || button >= kJoystickButtons) return;
    Joystick& j = g_joy[number];
    if (down && !j.buttons[button]) j.down_edge[button] = true;
    if (!down && j.buttons[button]) j.up_edge[button] = true;
    j.buttons[button] = down;
}

void joystick_axis(int number, int axis, float value) {
    if (number < 1 || number > kMaxJoysticks || axis < 0 || axis >= kJoystickAxes) return;
    g_joy[number].axes[axis] = std::clamp(value, -1.0f, 1.0f);
}

void touch_contact(int source, bool down, float x, float y) {
    if (source < 0) return;
    if (down) {
        bool any_down = false;
        const bool created = g_front_touch.contact(source, true, x, y, &any_down);
        if (created && g_simulate_mouse && g_mouse_source < 0 && !any_down) {
            g_mouse_source = source;
            mouse_move(x, y);
            key_event(key::Mouse0, true);
        }
        if (source == g_mouse_source) mouse_move(x, y);
    } else if (g_front_touch.find(source)) {
        g_front_touch.contact(source, false, x, y);
        if (source == g_mouse_source) {
            mouse_move(x, y);
            key_event(key::Mouse0, false);
            g_mouse_source = -1;
        }
    }
}

void set_touch_supported(bool supported) { g_touch_supported = supported; }

void set_simulate_mouse_with_touches(bool on) {
    if (!on && g_mouse_source >= 0) {
        key_event(key::Mouse0, false);
        g_mouse_source = -1;
    }
    g_simulate_mouse = on;
}

void set_multi_touch_enabled(bool on) { g_multi_touch = on; }

void back_touch_contact(int source, bool down, float x, float y) {
    if (source < 0) return;
    g_back_touch.contact(source, down, clamp01(x), clamp01(y));
}

void set_back_touch_supported(bool supported) { g_back_touch_supported = supported; }

void release_all() {
    set_mouse_lock(false);
    g_front_touch.cancel_all();
    g_back_touch.cancel_all();
    g_mouse_source = -1;
    for (int k = 1; k < kKeys; k++) key_event(k, false);
    for (int n = 1; n <= kMaxJoysticks; n++) {
        for (int b = 0; b < kJoystickButtons; b++) joystick_button(n, b, false);
        std::memset(g_joy[n].axes, 0, sizeof g_joy[n].axes);
    }
}

// --- frame -----------------------------------------------------------------------------------

void init() {
    if (g_inited) return;
    g_inited = true;
    if (assets::is_open()) {
        const auto& defs = assets::settings().input_axes;
        int kinds[3] = {0, 0, 0};
        for (const auto& d : defs) {
            Axis a;
            a.def = d;
            a.pos = axis_button(d.positive_button, d.joy_num);
            a.neg = axis_button(d.negative_button, d.joy_num);
            a.alt_pos = axis_button(d.alt_positive_button, d.joy_num);
            a.alt_neg = axis_button(d.alt_negative_button, d.joy_num);
            if (d.type >= 0 && d.type < 3) kinds[d.type]++;
            auto it = g_axis_index.find(std::string_view(d.name));
            if (it == g_axis_index.end()) {
                g_axis_names.push_back(d.name);
                it = g_axis_index.emplace(std::string_view(g_axis_names.back()), std::vector<size_t>{}).first;
            }
            it->second.push_back(g_axes.size());
            g_axes.push_back(a);
        }
        RLOG("input", "InputManager: %zu axes (%d key/button, %d mouse, %d joystick)", g_axes.size(), kinds[0],
             kinds[1], kinds[2]);
    }
    script_init();  // first: the platform's pads stay off while a script drives input
    platform_init();
    // The pads there at start-up are named before any script runs, as in Unity's player: the scene's Awake and
    // OnEnable come before the first frame's latch, and code there (InControl's set-up) asks for the names.
    script_poll(-1);
    publish_joystick_names();
}

void poll_suspended(int frame) {
    if (!g_inited) init();
    platform_poll(frame);
    script_resume_focus(frame);
}

static void latch_touches(float dt) {
    g_front_touch.latch(dt, g_multi_touch);
    g_back_touch.latch(dt, true);
}

void begin_frame(int frame, float dt) {
    if (!g_inited) init();
    // The script first: its keys are posted to the window as WM_KEYDOWN/WM_KEYUP, which the
    // platform's pump then delivers through the same handler as real keys.
    script_poll(frame);
    platform_poll(frame);

    // Latch held state and both edges, then clear the edges. Like Unity's legacy input, a key
    // pressed and released between two latches reads GetKeyDown and GetKeyUp in the same frame
    // with GetKey false; released and pressed again, GetKeyUp and GetKeyDown with GetKey true.
    Snapshot& s = g_cur;
    s.keys = g_live;
    s.down = g_down_edge;
    s.up = g_up_edge;
    g_down_edge.fill(false);
    g_up_edge.fill(false);
    for (int b = 0; b < kJoystickButtons; b++) {
        size_t any = size_t(key::JoystickButton0 + b);
        s.keys[any] = s.down[any] = s.up[any] = false;
    }
    for (int n = 1; n <= kMaxJoysticks; n++) {
        Joystick& j = g_joy[n];
        for (int b = 0; b < kJoystickButtons; b++) {
            bool held = j.buttons[b], down = j.down_edge[b], up = j.up_edge[b];
            j.down_edge[b] = j.up_edge[b] = false;
            if (int code = joystick_key(n, b)) {
                s.keys[size_t(code)] = held;
                s.down[size_t(code)] = down;
                s.up[size_t(code)] = up;
            }
            // JoystickButton<b>: any joystick.
            size_t any = size_t(key::JoystickButton0 + b);
            s.keys[any] = s.keys[any] || held;
            s.down[any] = s.down[any] || down;
            s.up[any] = s.up[any] || up;
        }
        std::memcpy(s.axes[n], j.axes, sizeof j.axes);
    }
    static bool first = true;
    float dx = g_mouse_locked ? g_mouse_dx : g_mouse_x - s.mouse_x;
    float dy = g_mouse_locked ? g_mouse_dy : g_mouse_y - s.mouse_y;
    if (first || g_rebase_mouse) dx = dy = 0;
    first = false;
    if (g_mouse_moved) g_rebase_mouse = false;
    g_mouse_moved = false;
    g_mouse_dx = g_mouse_dy = 0;
    s.mouse_x = g_mouse_x;
    s.mouse_y = g_mouse_y;
    s.scroll_x = g_scroll_x;
    s.scroll_y = g_scroll_y;
    g_scroll_x = g_scroll_y = 0;
    g_input_string = g_text;
    g_text.clear();
    g_frame_dt = dt;
    update_axes(dt, dx, dy);
    latch_touches(dt);
}

// --- queries ---------------------------------------------------------------------------------

bool get_key(int code) { return valid(code) && g_cur.keys[size_t(code)]; }
bool get_key_down(int code) { return valid(code) && g_cur.down[size_t(code)]; }
bool get_key_up(int code) { return valid(code) && g_cur.up[size_t(code)]; }

bool any_key() {
    for (int k = 1; k < kKeys; k++)
        if (g_cur.keys[size_t(k)]) return true;
    return false;
}

bool any_key_down() {
    for (int k = 1; k < kKeys; k++)
        if (g_cur.down[size_t(k)]) return true;
    return false;
}

const std::u16string& input_string() { return g_input_string; }

bool get_mouse_button(int b) { return b >= 0 && b <= 6 && get_key(key::Mouse0 + b); }
bool get_mouse_button_down(int b) { return b >= 0 && b <= 6 && get_key_down(key::Mouse0 + b); }
bool get_mouse_button_up(int b) { return b >= 0 && b <= 6 && get_key_up(key::Mouse0 + b); }

void get_mouse_position(float& x, float& y) {
    x = g_cur.mouse_x;
    y = g_cur.mouse_y;
}

void mouse_scroll_delta(float& x, float& y) {
    x = g_cur.scroll_x;
    y = g_cur.scroll_y;
}

bool mouse_present() { return g_mouse_present; }

int touch_count() { return int(g_front_touch.latched.size()); }

bool get_touch(int index, Touch& out) {
    if (index < 0 || size_t(index) >= g_front_touch.latched.size()) return false;
    out = g_front_touch.latched[size_t(index)];
    return true;
}

bool touch_supported() { return g_touch_supported; }
bool simulate_mouse_with_touches() { return g_simulate_mouse; }
bool multi_touch_enabled() { return g_multi_touch; }

int back_touch_count() { return int(g_back_touch.latched.size()); }

bool get_back_touch(int index, Touch& out) {
    if (index < 0 || size_t(index) >= g_back_touch.latched.size()) return false;
    out = g_back_touch.latched[size_t(index)];
    return true;
}

bool back_touch_supported() { return g_back_touch_supported; }

std::vector<std::string> joystick_names() { return g_joystick_names; }

// "joystick <n> analog <a>" (n 1..16, a 0..27), the name InControl's Unity path reads each joystick axis by; the
// axis number, or false. Rejects leading zeros ("01") and signs ("+1").
static bool parse_canonical_uint(std::string_view s, size_t& pos, unsigned& out) {
    if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
    if (s[pos] == '0') {
        pos++;
        if (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') return false;
        out = 0;
        return true;
    }
    unsigned v = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
        if (v > 1000u) return false;
        v = v * 10u + unsigned(s[pos] - '0');
        pos++;
    }
    out = v;
    return true;
}

static bool joystick_axis_name(std::string_view name, int& number, int& axis) {
    constexpr std::string_view kPrefix = "joystick ";
    constexpr std::string_view kMid = " analog ";
    if (name.size() < kPrefix.size() + kMid.size() + 2) return false;
    if (name.substr(0, kPrefix.size()) != kPrefix) return false;
    size_t pos = kPrefix.size();
    unsigned n = 0, a = 0;
    if (!parse_canonical_uint(name, pos, n)) return false;
    if (n < 1 || n > unsigned(kMaxJoysticks)) return false;
    if (pos + kMid.size() > name.size() || name.substr(pos, kMid.size()) != kMid) return false;
    pos += kMid.size();
    if (!parse_canonical_uint(name, pos, a) || pos != name.size()) return false;
    if (a >= unsigned(kJoystickAxes)) return false;
    number = int(n);
    axis = int(a);
    return true;
}

float get_axis(std::string_view name, bool raw, bool* found) {
    auto it = g_axis_index.find(name);
    if (found) *found = it != g_axis_index.end();
    int number = 0, axis = 0;
    if (it == g_axis_index.end()) {
        if (joystick_axis_name(name, number, axis)) {
            // Not in the game's InputManager (Unity throws there): Radical answers the device's axis as it is, so a
            // reader of every axis gets the ones past those the InputManager names (e.g. separate triggers on 8 and 9).
            if (found) *found = true;
            return g_cur.axes[number][axis];
        }
        return 0.0f;
    }
    float best = 0;
    for (size_t idx : it->second) {
        float v = raw ? g_axes[idx].raw : g_axes[idx].value;
        if (std::fabs(v) > std::fabs(best)) best = v;
    }
    return best;
}

bool get_button(std::string_view name, int which, bool* found) {
    auto it = g_axis_index.find(name);
    if (found) *found = it != g_axis_index.end();
    if (it == g_axis_index.end()) return false;
    for (size_t idx : it->second) {
        const Axis& a = g_axes[idx];
        for (int code : {a.pos, a.alt_pos}) {
            if (!valid(code)) continue;
            if (which == 0 ? get_key(code) : which == 1 ? get_key_down(code) : get_key_up(code)) return true;
        }
    }
    return false;
}

void reset_input_axes() {
    for (Axis& a : g_axes) a.smooth = a.value = a.raw = 0;
    g_live.fill(false);
    g_down_edge.fill(false);
    g_up_edge.fill(false);
    g_cur.keys.fill(false);
    g_cur.down.fill(false);
    g_cur.up.fill(false);
    g_mouse_dx = g_mouse_dy = 0;
    for (Joystick& j : g_joy) {
        std::memset(j.buttons, 0, sizeof j.buttons);
        std::memset(j.down_edge, 0, sizeof j.down_edge);
        std::memset(j.up_edge, 0, sizeof j.up_edge);
    }
}

}  // namespace radical::input
