// The input replay script, RADICAL_INPUT_SCRIPT=<file>: scripted devices for tests and agents,
// who never give the window focus. Its events go into the same live state as the keyboard and
// the pads, at the start of the frame they name, before the frame's latch.
//
//   # comment; blank lines are ignored
//   frame 120 down Return              KeyCode by its enum name, case-insensitive
//   frame 125 up Return
//   frame 130 tap Z [frames]           down now, up `frames` later (default 2)
//   frame 200 axis joystick1 1 -1.0    joystick 1, axis 1 (InputManager's 0-based axis) to -1
//   frame 200 button joystick1 0 down  joystick 1 button 0; Joystick1Button0 works with down/up too
//   frame 210 connect joystick2 Some Pad Name   (a scripted joystick is connected on first use)
//   frame 300 mouse 100 200            mouse position, window pixels from the bottom left
//   frame 300 mousedown 0 / mouseup 0  mouse buttons
//   frame 300 scroll -1                wheel notches
//   frame 300 text hello               Input.inputString
//   frame 400 focus 0                  the app loses focus (1: gets it back)
//
// A key that goes down and up in the same frame is still held for that one frame.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

#include "core/log.h"
#include "input/devices.h"
#include "input/input.h"
#include "player/screen.h"

namespace radical::input {

namespace {

struct Event {
    int frame = 0;
    int line = 0;
    std::string verb;
    std::vector<std::string> args;
    std::string rest;  // text after the verb, for names and text
};

std::multimap<int, Event> g_events;
bool g_active = false;
bool g_joy_connected[kMaxJoysticks + 1] = {};

int joystick_number(const std::string& s) {
    // "joystick1" / "joystick 1" / "1"
    std::string t = s;
    if (t.rfind("joystick", 0) == 0) t = t.substr(8);
    int n = std::atoi(t.c_str());
    return n >= 1 && n <= kMaxJoysticks ? n : 0;
}

void ensure_joystick(int n) {
    if (n < 1 || n > kMaxJoysticks || g_joy_connected[n]) return;
    g_joy_connected[n] = true;
    joystick_connect(n, "Radical Input Script");
}

void key(int code, bool down) {
    if (code >= key::Joystick1Button0 && code < key::Joystick1Button0 + 8 * kJoystickButtons) {
        int n = 1 + (code - key::Joystick1Button0) / kJoystickButtons;
        ensure_joystick(n);
        joystick_button(n, (code - key::Joystick1Button0) % kJoystickButtons, down);
    } else if (code >= key::JoystickButton0 && code < key::JoystickButton0 + kJoystickButtons) {
        ensure_joystick(1);
        joystick_button(1, code - key::JoystickButton0, down);
    } else {
        key_event(code, down);
    }
}

void add(int frame, int line, const std::string& verb, std::vector<std::string> args, std::string rest) {
    Event e;
    e.frame = frame;
    e.line = line;
    e.verb = verb;
    e.args = std::move(args);
    e.rest = std::move(rest);
    g_events.emplace(frame, std::move(e));
}

bool parse(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        RERROR("input-script", "cannot open %s", path.c_str());
        return false;
    }
    std::string text;
    int line_no = 0, count = 0;
    while (std::getline(in, text)) {
        line_no++;
        if (!text.empty() && text.back() == '\r') text.pop_back();
        size_t hash = text.find('#');
        std::string body = hash == std::string::npos ? text : text.substr(0, hash);
        std::istringstream ss(body);
        std::string word, verb;
        int frame = 0;
        if (!(ss >> word)) continue;
        if (word != "frame" || !(ss >> frame) || !(ss >> verb)) {
            RWARN("input-script", "%s:%d: expected 'frame <n> <verb> ...': %s", path.c_str(), line_no, text.c_str());
            continue;
        }
        std::string rest;
        std::getline(ss, rest);
        size_t start = rest.find_first_not_of(" \t");
        rest = start == std::string::npos ? "" : rest.substr(start);
        while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\t')) rest.pop_back();
        std::vector<std::string> args;
        std::istringstream as(rest);
        for (std::string a; as >> a;) args.push_back(a);
        if (verb == "tap") {
            int code = args.empty() ? 0 : keycode_from_enum_name(args[0]);
            int hold = args.size() > 1 ? std::atoi(args[1].c_str()) : 2;
            if (!code || hold < 1) {
                RWARN("input-script", "%s:%d: bad tap: %s", path.c_str(), line_no, text.c_str());
                continue;
            }
            add(frame, line_no, "down", {args[0]}, args[0]);
            add(frame + hold, line_no, "up", {args[0]}, args[0]);
            count += 2;
            continue;
        }
        static const char* verbs[] = {"down", "up", "axis", "button", "connect", "mouse", "mousedown", "mouseup",
                                      "scroll", "text", "focus"};
        bool known = false;
        for (const char* v : verbs) known |= verb == v;
        if (!known) {
            RWARN("input-script", "%s:%d: unknown verb '%s'", path.c_str(), line_no, verb.c_str());
            continue;
        }
        if ((verb == "down" || verb == "up") && (args.empty() || !keycode_from_enum_name(args[0]))) {
            RWARN("input-script", "%s:%d: unknown KeyCode '%s'", path.c_str(), line_no, args.empty() ? "" : args[0].c_str());
            continue;
        }
        add(frame, line_no, verb, std::move(args), std::move(rest));
        count++;
    }
    RLOG("input-script", "%s: %d events", path.c_str(), count);
    return true;
}

void apply(const Event& e) {
    const auto& a = e.args;
    auto arg_f = [&](size_t i) { return i < a.size() ? float(std::atof(a[i].c_str())) : 0.0f; };
    auto arg_i = [&](size_t i) { return i < a.size() ? std::atoi(a[i].c_str()) : 0; };
    RLOG("input-script", "frame %d: %s %s", e.frame, e.verb.c_str(), e.rest.c_str());
    if (e.verb == "down" || e.verb == "up") {
        key(keycode_from_enum_name(a[0]), e.verb == "down");
    } else if (e.verb == "axis") {
        int n = a.empty() ? 0 : joystick_number(a[0]);
        ensure_joystick(n);
        joystick_axis(n, arg_i(1), arg_f(2));
    } else if (e.verb == "button") {
        int n = a.empty() ? 0 : joystick_number(a[0]);
        ensure_joystick(n);
        joystick_button(n, arg_i(1), a.size() > 2 && a[2] != "up" && a[2] != "0");
    } else if (e.verb == "connect") {
        int n = a.empty() ? 0 : joystick_number(a[0]);
        if (n) {
            g_joy_connected[n] = true;
            size_t sp = e.rest.find(' ');
            joystick_connect(n, sp == std::string::npos ? "Radical Input Script" : e.rest.substr(sp + 1));
        }
    } else if (e.verb == "mouse") {
        mouse_move(arg_f(0), arg_f(1));
    } else if (e.verb == "mousedown" || e.verb == "mouseup") {
        int b = arg_i(0);
        if (b >= 0 && b <= 6) key_event(key::Mouse0 + b, e.verb == "mousedown");
    } else if (e.verb == "scroll") {
        mouse_scroll(a.size() > 1 ? arg_f(1) : 0.0f, arg_f(0));
    } else if (e.verb == "text") {
        for (char c : e.rest) text_input(char32_t(static_cast<unsigned char>(c)));
    } else if (e.verb == "focus") {
        screen::script_focus(arg_i(0) != 0);
    }
}

}  // namespace

void script_init() {
    const char* path = std::getenv("RADICAL_INPUT_SCRIPT");
    if (!path || !*path) return;
    g_active = parse(path);
}

bool script_active() { return g_active; }

void script_poll(int frame) {
    if (!g_active) return;
    // In file order. A key that goes down and up here is still held for this frame: the latch
    // keeps presses it has not seen yet (input.cpp).
    auto range = g_events.equal_range(frame);
    for (auto it = range.first; it != range.second; ++it) apply(it->second);
}

}  // namespace radical::input
