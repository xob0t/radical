// The input replay script, RADICAL_INPUT_SCRIPT=<file>: scripted devices for tests and agents,
// who never give the window focus. Its events go into the same live state as the keyboard and
// the pads, at the start of the frame they name, before the frame's latch.
//
//   # comment to the end of the line; blank lines are ignored
//   frame 120 down Return              KeyCode by its enum name, case-insensitive
//   frame 125 up Return
//   frame 130 tap Z [frames]           down now, up `frames` (>= 1, default 2) frames later
//   frame 200 axis joystick1 1 -1.0    joystick 1..16, axis 0..27 (InputManager's), value -1..1
//   frame 200 button joystick1 0 down  joystick 1..16, button 0..19, down|up
//                                      (Joystick1Button0 and JoystickButton0 work with down/up too)
//   frame 210 connect joystick2 "Some Pad"   name a joystick (a scripted one connects on first use)
//   frame -1 connect joystick1 "PS Vita"     a joystick there at start-up: named before the scene's Awake
//                                            (frame -1 takes only connect)
//   frame 300 mouse 100 200            mouse position, window pixels from the bottom left
//   frame 300 mousedown 0 / mouseup 0  mouse buttons 0..6
//   frame 300 scroll -1 [dx]           wheel notches (vertical, then optional horizontal)
//   frame 300 text "hello # 1"         Input.inputString; UTF-8; quote text with spaces or '#'
//   frame 310 backtouch 0 down 0.25 0.75   rear touch panel contact (id 0..1023, normalized x,y 0..1,
//   frame 312 backtouch 0 move 0.30 0.70   origin bottom-left); enables BackTouchSupported on PC
//   frame 315 backtouch 0 up [x y]         lifts contact (defaults to its last position)
//   frame 400 focus 0                  the app loses focus (1: gets it back)
//   frame 500 close                    posts WM_CLOSE to the window, as its close button does
//   frame 900 end                      the end of the script (below); no event may come after it
//
// A joystick the platform already named (the Vita's joystick 1 "PS Vita") keeps its name when the
// script first uses it; one nobody named is connected as "Radical Input Script".
//
// The end of a script. Without `end`, the script drives input to the end of the run: after its last
// event every key, button and axis stays as the script left it, and the platform's own devices stay
// unread (the Vita's pad and touch panel are off, PC reads no XInput pads). `end` hands input back:
// every key, joystick button and axis and mouse button is released (as at a focus loss, Unity's
// legacy input sees the releases at the next latch), joysticks the script connected itself are
// disconnected, the script stops, and the platform reads its own devices from the next frame (the
// Vita's pad and touch panel; XInput pads when the window isn't hidden or RADICAL_XINPUT=1).
//
// Quoted arguments ("...") may hold spaces and '#'; inside them \" is a quote and \\ a backslash.
// A line with a missing or bad argument is an error: the run stops before the first frame.
// Events of one frame apply in file order, so a key can go down and up within a frame (the frame
// then reads GetKeyDown and GetKeyUp, GetKey false, as Unity does for a tap that short).
//
// While the app is suspended (focus lost with runInBackground off) frames don't advance; the
// script then skips ahead to its next `focus 1`, as real time passes for a person.
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/log.h"
#include "input/devices.h"
#include "input/input.h"
#include "player/screen.h"

namespace radical::input {

namespace {

enum class Verb { Down, Up, Axis, Button, Connect, Mouse, MouseDown, MouseUp, Scroll, Text, BackTouch, Focus, Close, End };

struct Event {
    int frame = 0;
    int line = 0;
    Verb verb = Verb::Down;
    int code = 0;        // KeyCode; button and mouse button index; axis index; backtouch contact id
    int joystick = 0;    // 1..16
    float x = 0, y = 0;  // axis value; mouse position; scroll; backtouch normalized position
    bool flag = false;   // button down; backtouch down/move; focus
    bool has_pos = false;  // backtouch explicit x, y
    std::string text;    // connect name; text (UTF-8, validated)
    std::string source;  // the line, for the log
};

std::multimap<int, Event> g_events;
bool g_active = false;
bool g_failed = false;
bool g_joy_connected[kMaxJoysticks + 1] = {};
bool g_joy_named_by_script[kMaxJoysticks + 1] = {};  // the script gave it its name: disconnected at `end`
bool g_has_back_touch = false;
bool g_back_touch_by_script = false;
std::unordered_map<int, std::pair<float, float>> g_back_touch_pos;

// --- parsing ---------------------------------------------------------------------------------

// Splits a line into tokens: whitespace separates, "..." quotes (with \" and \\), '#' outside
// quotes starts a comment. Returns false with `error` set on an unterminated quote.
bool tokenize(const std::string& line, std::vector<std::string>& out, std::string& error) {
    size_t i = 0;
    while (i < line.size()) {
        char c = line[i];
        if (c == ' ' || c == '\t' || c == '\r') {
            i++;
            continue;
        }
        if (c == '#') break;
        std::string tok;
        if (c == '"') {
            i++;
            bool closed = false;
            while (i < line.size()) {
                char d = line[i++];
                if (d == '\\' && i < line.size() && (line[i] == '"' || line[i] == '\\')) {
                    tok += line[i++];
                } else if (d == '"') {
                    closed = true;
                    break;
                } else {
                    tok += d;
                }
            }
            if (!closed) {
                error = "unterminated quote";
                return false;
            }
        } else {
            while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '#') {
                if (line[i] == '"') {
                    error = "a quote inside an unquoted argument";
                    return false;
                }
                tok += line[i++];
            }
        }
        out.push_back(tok);
    }
    return true;
}

bool parse_int(const std::string& s, int lo, int hi, int& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (errno || *end || v < lo || v > hi) return false;
    out = int(v);
    return true;
}

bool parse_float(const std::string& s, float& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    float v = std::strtof(s.c_str(), &end);
    if (errno || *end || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool parse_joystick(const std::string& s, int& out) {
    std::string t = s.rfind("joystick", 0) == 0 ? s.substr(8) : s;
    return parse_int(t, 1, kMaxJoysticks, out);
}

// Strict UTF-8 to code points: no overlongs, surrogates or values past U+10FFFF.
bool decode_utf8(const std::string& s, std::u32string& out) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        int n = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (n < 0) return false;
        char32_t cp = n == 0 ? c : n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
        for (int k = 1; k <= n; k++) {
            if (i + size_t(k) >= s.size()) return false;
            unsigned char cc = static_cast<unsigned char>(s[i + size_t(k)]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        static const char32_t min_for[4] = {0, 0x80, 0x800, 0x10000};
        if (cp < min_for[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return false;
        out.push_back(cp);
        i += size_t(n) + 1;
    }
    return true;
}

// Parses one line's verb and arguments into `e`. Returns an error message, empty when fine.
std::string parse_event(const std::string& verb, const std::vector<std::string>& a, Event& e, int& tap_hold) {
    auto want = [&](size_t lo, size_t hi, const char* usage) -> std::string {
        if (a.size() < lo || a.size() > hi) return std::string("usage: ") + usage;
        return "";
    };
    std::string err;
    if (verb == "down" || verb == "up" || verb == "tap") {
        if (!(err = want(1, verb == "tap" ? 2 : 1, verb == "tap" ? "tap <KeyCode> [frames]" : "down|up <KeyCode>")).empty())
            return err;
        e.verb = verb == "up" ? Verb::Up : Verb::Down;
        e.code = keycode_from_enum_name(a[0]);
        if (!e.code) return "unknown KeyCode '" + a[0] + "'";
        if (verb == "tap") {
            tap_hold = 2;
            if (a.size() > 1 && !parse_int(a[1], 1, 1 << 20, tap_hold)) return "tap frames must be an integer >= 1";
        }
        return "";
    }
    if (verb == "axis") {
        if (!(err = want(3, 3, "axis joystick<1..16> <axis 0..27> <value -1..1>")).empty()) return err;
        e.verb = Verb::Axis;
        if (!parse_joystick(a[0], e.joystick)) return "bad joystick '" + a[0] + "'";
        if (!parse_int(a[1], 0, kJoystickAxes - 1, e.code)) return "bad axis '" + a[1] + "'";
        if (!parse_float(a[2], e.x) || e.x < -1 || e.x > 1) return "bad axis value '" + a[2] + "'";
        return "";
    }
    if (verb == "button") {
        if (!(err = want(3, 3, "button joystick<1..16> <button 0..19> down|up")).empty()) return err;
        e.verb = Verb::Button;
        if (!parse_joystick(a[0], e.joystick)) return "bad joystick '" + a[0] + "'";
        if (!parse_int(a[1], 0, kJoystickButtons - 1, e.code)) return "bad button '" + a[1] + "'";
        if (a[2] != "down" && a[2] != "up") return "button state must be down or up, not '" + a[2] + "'";
        e.flag = a[2] == "down";
        return "";
    }
    if (verb == "connect") {
        if (!(err = want(1, 2, "connect joystick<1..16> [\"name\"]")).empty()) return err;
        e.verb = Verb::Connect;
        if (!parse_joystick(a[0], e.joystick)) return "bad joystick '" + a[0] + "'";
        e.text = a.size() > 1 ? a[1] : "Radical Input Script";
        if (e.text.empty()) return "an empty joystick name would disconnect it";
        return "";
    }
    if (verb == "mouse") {
        if (!(err = want(2, 2, "mouse <x> <y>")).empty()) return err;
        e.verb = Verb::Mouse;
        if (!parse_float(a[0], e.x) || !parse_float(a[1], e.y)) return "mouse position must be two numbers";
        return "";
    }
    if (verb == "mousedown" || verb == "mouseup") {
        if (!(err = want(1, 1, "mousedown|mouseup <button 0..6>")).empty()) return err;
        e.verb = verb == "mousedown" ? Verb::MouseDown : Verb::MouseUp;
        if (!parse_int(a[0], 0, 6, e.code)) return "bad mouse button '" + a[0] + "'";
        return "";
    }
    if (verb == "scroll") {
        if (!(err = want(1, 2, "scroll <dy> [dx]")).empty()) return err;
        e.verb = Verb::Scroll;
        if (!parse_float(a[0], e.y) || (a.size() > 1 && !parse_float(a[1], e.x))) return "scroll amounts must be numbers";
        return "";
    }
    if (verb == "text") {
        if (!(err = want(1, 1, "text <word> or text \"<text>\"")).empty()) return err;
        e.verb = Verb::Text;
        std::u32string cps;
        if (!decode_utf8(a[0], cps)) return "text is not valid UTF-8";
        e.text = a[0];
        return "";
    }
    if (verb == "backtouch") {
        if (!(err = want(2, 4, "backtouch <id 0..1023> down|move <x 0..1> <y 0..1> | up [<x 0..1> <y 0..1>]")).empty())
            return err;
        e.verb = Verb::BackTouch;
        if (!parse_int(a[0], 0, 1023, e.code)) return "bad backtouch id '" + a[0] + "'";
        if (a[1] == "down" || a[1] == "move") {
            if (a.size() != 4) return "usage: backtouch <id 0..1023> down|move <x 0..1> <y 0..1>";
            e.flag = true;
            if (!parse_float(a[2], e.x) || !parse_float(a[3], e.y) || e.x < 0.0f || e.x > 1.0f || e.y < 0.0f ||
                e.y > 1.0f)
                return "backtouch coordinates must be in 0..1";
            e.has_pos = true;
            return "";
        }
        if (a[1] == "up") {
            if (a.size() != 2 && a.size() != 4) return "usage: backtouch <id 0..1023> up [<x 0..1> <y 0..1>]";
            e.flag = false;
            if (a.size() == 4) {
                if (!parse_float(a[2], e.x) || !parse_float(a[3], e.y) || e.x < 0.0f || e.x > 1.0f || e.y < 0.0f ||
                    e.y > 1.0f)
                    return "backtouch coordinates must be in 0..1";
                e.has_pos = true;
            }
            return "";
        }
        return "backtouch action must be down, move or up, not '" + a[1] + "'";
    }
    if (verb == "close") {
        if (!(err = want(0, 0, "close")).empty()) return err;
        e.verb = Verb::Close;
        return "";
    }
    if (verb == "end") {
        if (!(err = want(0, 0, "end")).empty()) return err;
        e.verb = Verb::End;
        return "";
    }
    if (verb == "focus") {
        if (!(err = want(1, 1, "focus 0|1")).empty()) return err;
        e.verb = Verb::Focus;
        if (a[0] != "0" && a[0] != "1") return "focus must be 0 or 1, not '" + a[0] + "'";
        e.flag = a[0] == "1";
        return "";
    }
    return "unknown verb '" + verb + "'";
}

bool parse(const std::string& path) {
    g_events.clear();
    g_has_back_touch = false;
    g_back_touch_pos.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        RERROR("input-script", "cannot open %s", path.c_str());
        return false;
    }
    std::string text;
    int line_no = 0, count = 0, errors = 0;
    bool has_back_touch = false;
    auto fail = [&](const std::string& why) {
        errors++;
        RERROR("input-script", "%s:%d: %s: %s", path.c_str(), line_no, why.c_str(), text.c_str());
    };
    while (std::getline(in, text)) {
        line_no++;
        if (!text.empty() && text.back() == '\r') text.pop_back();
        std::vector<std::string> tok;
        std::string error;
        if (!tokenize(text, tok, error)) {
            fail(error);
            continue;
        }
        if (tok.empty()) continue;
        int frame = 0;
        if (tok.size() < 3 || tok[0] != "frame" || !parse_int(tok[1], -1, 1 << 30, frame)) {
            fail("expected 'frame <n> <verb> ...'");
            continue;
        }
        if (frame == -1 && tok[2] != "connect") {
            fail("frame -1 (start-up) takes only connect");
            continue;
        }
        std::vector<std::string> args(tok.begin() + 3, tok.end());
        Event e;
        e.frame = frame;
        e.line = line_no;
        e.source = tok[2];
        for (const std::string& t : args) e.source += " " + t;
        int hold = 0;
        error = parse_event(tok[2], args, e, hold);
        if (!error.empty()) {
            fail(error);
            continue;
        }
        if (e.verb == Verb::BackTouch) has_back_touch = true;
        g_events.emplace(frame, e);
        count++;
        if (tok[2] == "tap") {
            Event up = e;
            up.frame = frame + hold;
            up.verb = Verb::Up;
            up.source = "up " + args[0] + " (tap)";
            g_events.emplace(up.frame, up);
            count++;
        }
    }
    // Nothing after the end: `end` is the script's last event (several at its frame run first, in file order).
    for (auto it = g_events.begin(); it != g_events.end(); ++it)
        if (it->second.verb == Verb::End) {
            for (auto later = std::next(it); later != g_events.end(); ++later) {
                errors++;
                RERROR("input-script", "%s:%d: an event after the end (line %d): %s", path.c_str(), later->second.line,
                       it->second.line, later->second.source.c_str());
            }
            break;
        }
    if (errors) {
        g_events.clear();
        RERROR("input-script", "%s: %d bad line(s); not running", path.c_str(), errors);
        return false;
    }
    g_has_back_touch = has_back_touch;
    RLOG("input-script", "%s: %d events", path.c_str(), count);
    return true;
}

// --- applying --------------------------------------------------------------------------------

// A joystick the script uses: one the platform named keeps its name (the Vita's "PS Vita").
void ensure_joystick(int n) {
    if (n < 1 || n > kMaxJoysticks || g_joy_connected[n]) return;
    g_joy_connected[n] = true;
    if (!joystick_name(n).empty()) return;
    g_joy_named_by_script[n] = true;
    joystick_connect(n, "Radical Input Script");
}

void end_script() {
    platform_flush_messages();
    g_back_touch_pos.clear();
    release_all();
    for (int n = 1; n <= kMaxJoysticks; n++)
        if (g_joy_named_by_script[n]) joystick_connect(n, "");
    if (g_back_touch_by_script) {
        g_back_touch_by_script = false;
        set_back_touch_supported(false);
    }
    g_active = false;
    RLOG("input-script", "end: the script's keys, buttons and axes are released; the platform's devices drive input");
    platform_script_ended();
}

void key(int code, bool down) {
    if (code >= key::Joystick1Button0 && code < key::Joystick1Button0 + 8 * kJoystickButtons) {
        int n = 1 + (code - key::Joystick1Button0) / kJoystickButtons;
        ensure_joystick(n);
        joystick_button(n, (code - key::Joystick1Button0) % kJoystickButtons, down);
    } else if (code >= key::JoystickButton0 && code < key::JoystickButton0 + kJoystickButtons) {
        ensure_joystick(1);
        joystick_button(1, code - key::JoystickButton0, down);
    } else if (!post_key_message(code, down)) {
        // No window yet, or a KeyCode no virtual key produces (Exclaim, Mouse0, ...).
        key_event(code, down);
    }
}

void apply(const Event& e) {
    RLOG("input-script", "frame %d: %s", e.frame, e.source.c_str());
    switch (e.verb) {
        case Verb::Down:
        case Verb::Up:
            key(e.code, e.verb == Verb::Down);
            break;
        case Verb::Axis:
            ensure_joystick(e.joystick);
            joystick_axis(e.joystick, e.code, e.x);
            break;
        case Verb::Button:
            ensure_joystick(e.joystick);
            joystick_button(e.joystick, e.code, e.flag);
            break;
        case Verb::Connect:
            g_joy_connected[e.joystick] = true;
            if (joystick_name(e.joystick) != e.text) g_joy_named_by_script[e.joystick] = true;
            joystick_connect(e.joystick, e.text);
            break;
        case Verb::Mouse:
            mouse_move(e.x, e.y);
            break;
        case Verb::MouseDown:
        case Verb::MouseUp:
            key_event(key::Mouse0 + e.code, e.verb == Verb::MouseDown);
            break;
        case Verb::Scroll:
            mouse_scroll(e.x, e.y);
            break;
        case Verb::Text: {
            std::u32string cps;
            decode_utf8(e.text, cps);
            for (char32_t c : cps) text_input(c);
            break;
        }
        case Verb::BackTouch:
            if (e.flag) {
                g_back_touch_pos[e.code] = {e.x, e.y};
                back_touch_contact(e.code, true, e.x, e.y);
            } else {
                float x = e.x, y = e.y;
                if (!e.has_pos) {
                    auto it = g_back_touch_pos.find(e.code);
                    if (it != g_back_touch_pos.end()) {
                        x = it->second.first;
                        y = it->second.second;
                    }
                }
                g_back_touch_pos.erase(e.code);
                back_touch_contact(e.code, false, x, y);
            }
            break;
        case Verb::Close:
            if (!post_close_message()) RWARN("input-script", "close: no window to close yet");
            break;
        case Verb::Focus:
            screen::script_focus(e.flag);
            if (!e.flag) {
                platform_flush_messages();
                g_back_touch_pos.clear();
                release_all();
            }
            break;
        case Verb::End:
            end_script();
            break;
    }
}

}  // namespace

void script_init() {
    const char* path = std::getenv("RADICAL_INPUT_SCRIPT");
    if (!path || !*path) return;
    g_active = parse(path);
    g_failed = !g_active;
    if (g_active && g_has_back_touch) {
        g_back_touch_by_script = true;
        set_back_touch_supported(true);
    }
}

bool script_active() { return g_active; }
bool script_failed() { return g_failed; }

void script_poll(int frame) {
    if (!g_active) return;
    auto range = g_events.equal_range(frame);
    for (auto it = range.first; it != range.second && g_active; ++it) apply(it->second);
}

bool script_resume_focus(int frame) {
    if (!g_active) return false;
    for (auto it = g_events.upper_bound(frame - 1); it != g_events.end(); ++it) {
        if (it->second.verb == Verb::Focus && it->second.flag) {
            RLOG("input-script", "suspended at frame %d: taking 'focus 1' from frame %d now", frame, it->first);
            screen::script_focus(true);
            return true;
        }
    }
    return false;
}

}  // namespace radical::input
