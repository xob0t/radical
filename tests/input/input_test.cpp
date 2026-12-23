// Headless tests of Unity's legacy Input manager (runtime/input/input.cpp, runtime/input/script.cpp):
// - InputManager axis smoothing loaded from a synthetic format-22 globalgamemanagers:
//   sensitivity ramp, gravity decay, snap on direction reversal vs non-snap crossing, GetAxis vs GetAxisRaw,
//   opposite keys cancelling, invert, joystick deadzone, mouse movement delta, GetButton*, reset_input_axes;
// - GetKey / GetKeyDown / GetKeyUp (and mouse buttons, any_key, any_key_down) frame transitions,
//   including sub-frame press+release and release+press edge latching;
// - RADICAL_INPUT_SCRIPT parsing and playback: comments, startup frame -1 connect, down/up/tap, mouse/scroll,
//   joystick axis/button, quoted UTF-8 text with '#', end teardown, and malformed-script rejection;
// - touch-to-mouse simulation: Began/Moved/Stationary/Ended/Canceled phases, fingerId assignment, first-finger
//   mouse ownership (second finger never hijacks Mouse0), simulate_mouse_with_touches off, multi_touch off;
// - PS Vita rear touch panel (back_touch_contact, Radical.Input icalls, `backtouch` script verb):
//   full phase lifecycle, multi-finger ID reuse, coordinate clamping, focus-loss cancellation,
//   front-touch and mouse isolation, and out-of-range / null out-pointer handling.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "gfx/device.h"
#include "input/devices.h"
#include "test_env.h"
#include "input/input.h"
#include "player/screen.h"
#include "scripting/managed.h"
#include "test_assert.h"

// Stand in for the scripting backend's opaque strings during input script playback.
struct Il2CppString {
    std::u16string text;
};

namespace {

using namespace radical;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;

// ---- synthetic format-22 globalgamemanagers with embedded InputManager (ClassID 13) TypeTree ----

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}
void push_be64(std::vector<uint8_t>& v, uint64_t x) {
    push_be32(v, uint32_t(x >> 32));
    push_be32(v, uint32_t(x));
}
void push_le16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
}
void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}
void push_le64(std::vector<uint8_t>& v, uint64_t x) {
    push_le32(v, uint32_t(x));
    push_le32(v, uint32_t(x >> 32));
}
void push_f32(std::vector<uint8_t>& v, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    push_le32(v, u);
}
void align4(std::vector<uint8_t>& v) {
    while (v.size() & 3u) v.push_back(0);
}
void push_unity_string(std::vector<uint8_t>& v, const std::string& s) {
    push_le32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
    align4(v);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t type_flags;
    uint32_t meta_flag;
};

constexpr uint32_t kAlign = 0x4000u;

void append_string_nodes(std::vector<NodeSpec>& nodes, uint8_t level, const char* name) {
    nodes.push_back({level, "string", name, -1, 0, kAlign});
    nodes.push_back({uint8_t(level + 1), "Array", "Array", -1, 1, kAlign});
    nodes.push_back({uint8_t(level + 2), "int", "size", 4, 0, 0});
    nodes.push_back({uint8_t(level + 2), "char", "data", 1, 0, 0});
}

struct AxisSpec {
    std::string name;
    std::string neg;
    std::string pos;
    std::string alt_neg;
    std::string alt_pos;
    float gravity = 0;
    float dead = 0;
    float sensitivity = 0;
    bool snap = false;
    bool invert = false;
    int32_t type = 0;
    int32_t axis = 0;
    int32_t joy_num = 0;
};

std::vector<uint8_t> build_ggm_with_input_manager(const std::vector<AxisSpec>& axes) {
    std::vector<NodeSpec> nodes;
    nodes.push_back({0, "InputManager", "Base", -1, 0, 0});
    nodes.push_back({1, "vector", "m_Axes", -1, 0, 0});
    nodes.push_back({2, "Array", "Array", -1, 1, 0});
    nodes.push_back({3, "int", "size", 4, 0, 0});
    nodes.push_back({3, "InputAxis", "data", -1, 0, 0});
    append_string_nodes(nodes, 4, "m_Name");
    append_string_nodes(nodes, 4, "descriptiveName");
    append_string_nodes(nodes, 4, "descriptiveNegativeName");
    append_string_nodes(nodes, 4, "negativeButton");
    append_string_nodes(nodes, 4, "positiveButton");
    append_string_nodes(nodes, 4, "altNegativeButton");
    append_string_nodes(nodes, 4, "altPositiveButton");
    nodes.push_back({4, "float", "gravity", 4, 0, 0});
    nodes.push_back({4, "float", "dead", 4, 0, 0});
    nodes.push_back({4, "float", "sensitivity", 4, 0, 0});
    nodes.push_back({4, "bool", "snap", 1, 0, 0});
    nodes.push_back({4, "bool", "invert", 1, 0, kAlign});
    nodes.push_back({4, "int", "type", 4, 0, 0});
    nodes.push_back({4, "int", "axis", 4, 0, 0});
    nodes.push_back({4, "int", "joyNum", 4, 0, 0});

    // Serialize TypeTree blob (format 22: 32 bytes per node + local string table).
    std::vector<uint8_t> strtab;
    std::unordered_map<std::string, uint32_t> str_off;
    auto intern = [&](const std::string& s) -> uint32_t {
        auto it = str_off.find(s);
        if (it != str_off.end()) return it->second;
        uint32_t off = uint32_t(strtab.size());
        strtab.insert(strtab.end(), s.begin(), s.end());
        strtab.push_back(0);
        str_off[s] = off;
        return off;
    };

    std::vector<uint8_t> tt_blob;
    push_le32(tt_blob, uint32_t(nodes.size()));
    std::vector<uint8_t> node_bytes;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const NodeSpec& n = nodes[i];
        push_le16(node_bytes, 1);  // version
        node_bytes.push_back(n.level);
        node_bytes.push_back(uint8_t(n.type_flags));
        push_le32(node_bytes, intern(n.type));
        push_le32(node_bytes, intern(n.name));
        push_le32(node_bytes, uint32_t(n.byte_size));
        push_le32(node_bytes, uint32_t(i));
        push_le32(node_bytes, n.meta_flag);
        push_le64(node_bytes, 0);  // ref_type_hash
    }
    push_le32(tt_blob, uint32_t(strtab.size()));
    tt_blob.insert(tt_blob.end(), node_bytes.begin(), node_bytes.end());
    tt_blob.insert(tt_blob.end(), strtab.begin(), strtab.end());

    // Serialize InputManager payload.
    std::vector<uint8_t> payload;
    push_le32(payload, uint32_t(axes.size()));
    for (const AxisSpec& a : axes) {
        push_unity_string(payload, a.name);
        push_unity_string(payload, "");
        push_unity_string(payload, "");
        push_unity_string(payload, a.neg);
        push_unity_string(payload, a.pos);
        push_unity_string(payload, a.alt_neg);
        push_unity_string(payload, a.alt_pos);
        push_f32(payload, a.gravity);
        push_f32(payload, a.dead);
        push_f32(payload, a.sensitivity);
        payload.push_back(a.snap ? 1 : 0);
        payload.push_back(a.invert ? 1 : 0);
        align4(payload);
        push_le32(payload, uint32_t(a.type));
        push_le32(payload, uint32_t(a.axis));
        push_le32(payload, uint32_t(a.joy_num));
    }

    // Build format-22 metadata.
    std::vector<uint8_t> meta;
    const char* ver = "6000.0.60f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 19);  // target_platform
    meta.push_back(1);    // enable_type_tree = true
    push_le32(meta, 1);   // type_count = 1
    push_le32(meta, 13);  // class_id = InputManager
    meta.push_back(0);    // is_stripped
    push_le16(meta, 0xFFFF);
    for (int i = 0; i < 16; ++i) meta.push_back(0);  // old_type_hash
    meta.insert(meta.end(), tt_blob.begin(), tt_blob.end());
    push_le32(meta, 0);  // type_dependencies count

    // Objects: 1 InputManager at offset 0.
    push_le32(meta, 1);  // object_count
    align4(meta);
    push_le64(meta, 1);                      // path_id
    push_le64(meta, 0);                      // byte_start
    push_le32(meta, uint32_t(payload.size()));
    push_le32(meta, 0);  // type_index

    push_le32(meta, 0);  // scripts
    push_le32(meta, 0);  // externals
    push_le32(meta, 0);  // ref_types
    meta.push_back(0);   // user_info

    const uint64_t data_offset = ((48 + meta.size()) + 15ull) & ~15ull;
    const uint64_t file_size = data_offset + payload.size();
    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);  // LE metadata
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    push_be32(out, uint32_t(meta.size()));
    push_be64(out, file_size);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    while (out.size() < data_offset) out.push_back(0);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

bool write_file(const std::string& path, const void* data, size_t size) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(static_cast<const char*>(data), std::streamsize(size));
    return f.good();
}

bool write_text(const std::string& path, const std::string& s) {
    return write_file(path, s.data(), s.size());
}

// ---- Test 1: KeyCode name lookup & RADICAL_INPUT_SCRIPT playback ----

void test_keycode_names() {
    expect_eq(input::keycode_from_enum_name("Return"), 13, "enum name Return -> 13");
    expect_eq(input::keycode_from_enum_name("return"), 13, "enum name is case-insensitive");
    expect_eq(input::keycode_from_enum_name("LeftCommand"), 310, "LeftCommand alias -> 310");
    expect_eq(input::keycode_from_enum_name("LeftApple"), 310, "LeftApple alias -> 310");
    expect_eq(input::keycode_from_enum_name("Mouse0"), input::key::Mouse0, "Mouse0 enum name");
    expect_eq(input::keycode_from_enum_name("Joystick1Button0"), input::key::Joystick1Button0,
              "Joystick1Button0 enum name");
    expect_eq(input::keycode_from_enum_name("NotAKey"), input::key::None, "unknown enum name -> None");

    expect_eq(input::keycode_from_key_name("left shift"), 304, "key name 'left shift' -> 304");
    expect_eq(input::keycode_from_key_name("[1]"), 257, "key name '[1]' -> Keypad1");
    expect_eq(input::keycode_from_key_name("joystick 1 button 0"), input::key::Joystick1Button0,
              "key name 'joystick 1 button 0'");
    expect_eq(input::keycode_from_key_name("mouse 0"), input::key::Mouse0, "key name 'mouse 0'");
    expect_eq(input::keycode_from_key_name("LEFT SUPER"), 311, "key name 'LEFT SUPER' case-insensitive alias -> 311");
    expect_eq(input::keycode_from_key_name("Right Super"), 312, "key name 'Right Super' -> 312");
    expect_eq(input::keycode_from_key_name("JOYSTICK 8 BUTTON 19"), input::key::Joystick1Button0 + 7 * 20 + 19,
              "key name 'JOYSTICK 8 BUTTON 19' uppercase");
    expect_eq(input::keycode_from_key_name(std::string(80, 'x')), input::key::None,
              "over-long unknown key name (>64B spill) -> None");
    expect_eq(input::keycode_from_enum_name("RightCommand"), 309, "RightCommand alias -> 309");
    expect_eq(input::keycode_from_enum_name("RIGHTAPPLE"), 309, "RIGHTAPPLE alias -> 309");
    expect_eq(input::keycode_name(13), std::string("Return"), "keycode_name(13) == 'Return'");

    // Canonical "joystick <n> analog <a>" validation: rejects leading zeros, signs, and out-of-range ids.
    bool found = false;
    input::get_axis("joystick 1 analog 0", true, &found);
    expect(found, "joystick 1 analog 0 is recognized");
    input::get_axis("joystick 16 analog 27", true, &found);
    expect(found, "joystick 16 analog 27 is recognized");
    for (const char* bad : {"joystick 01 analog 0", "joystick 1 analog 00", "joystick +1 analog 0",
                            "joystick 0 analog 0", "joystick 17 analog 0", "joystick 1 analog 28",
                            "joystick 1 analog 0 ", "joystick 1 analog"}) {
        found = true;
        input::get_axis(bad, true, &found);
        expect(!found, std::string("rejects malformed joystick axis name: ") + bad);
    }
}

void check_input_bindings(std::string_view name, float smooth, float raw, std::u16string_view text) {
    using test::test_icall;
    using Direct = float (*)(Il2CppString*);
    using Injected = float (*)(managed::ManagedSpanWrapper*);
    using Unmanaged = float (*)(const uint8_t*, int32_t);
    auto axis = test_icall<Direct>("UnityEngine.Input::GetAxis(System.String)");
    auto axis_raw = test_icall<Direct>("UnityEngine.Input::GetAxisRaw(System.String)");
    auto input_string = test_icall<Il2CppString* (*)()>("UnityEngine.Input::get_inputString()");
    auto span_axis = test_icall<Injected>(
        "UnityEngine.Internal.InputUnsafeUtility::GetAxis_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto span_raw = test_icall<Injected>(
        "UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto bytes_axis = test_icall<Unmanaged>(
        "UnityEngine.Internal.InputUnsafeUtility::GetAxis__Unmanaged(System.Byte*,System.Int32)");
    auto bytes_raw = test_icall<Unmanaged>(
        "UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw__Unmanaged(System.Byte*,System.Int32)");
    if (!axis || !axis_raw || !input_string || !span_axis || !span_raw || !bytes_axis || !bytes_raw) return;

    Il2CppString key{managed::utf8_to_utf16(name)};
    managed::ManagedSpanWrapper span{key.text.data(), int32_t(key.text.size())};
    expect_near(axis(&key), smooth, 1e-5f, "direct GetAxis reads smoothed value");
    expect_near(axis_raw(&key), raw, 1e-5f, "direct GetAxisRaw reads instant value");
    expect_near(span_axis(&span), smooth, 1e-5f, "Unity 6 span GetAxis");
    expect_near(span_raw(&span), raw, 1e-5f, "Unity 6 span GetAxisRaw");
    const auto* bytes = reinterpret_cast<const uint8_t*>(name.data());
    expect_near(bytes_axis(bytes, int32_t(name.size())), smooth, 1e-5f, "Unity 6 byte GetAxis");
    expect_near(bytes_raw(bytes, int32_t(name.size())), raw, 1e-5f, "Unity 6 byte GetAxisRaw");
    Il2CppString* result = input_string();
    expect(result && result->text == text, "direct inputString returns this frame's text, including empty");
}

void check_named_key(const char16_t* name, int code) {
    using Direct = bool (*)(Il2CppString*);
    auto held = test::test_icall<Direct>("UnityEngine.Input::GetKeyString(System.String)");
    auto down = test::test_icall<Direct>("UnityEngine.Input::GetKeyDownString(System.String)");
    auto up = test::test_icall<Direct>("UnityEngine.Input::GetKeyUpString(System.String)");
    if (!held || !down || !up) return;

    Il2CppString key{name};
    expect_eq(held(&key), input::get_key(code), "direct GetKeyString matches held state");
    expect_eq(down(&key), input::get_key_down(code), "direct GetKeyDownString matches press edge");
    expect_eq(up(&key), input::get_key_up(code), "direct GetKeyUpString matches release edge");
}

void test_input_script_playback(const std::string& script_path) {
    il2cpp::il2cpp_string_length = [](Il2CppString* s) { return int32_t(s->text.size()); };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) { return reinterpret_cast<Il2CppChar*>(s->text.data()); };
    il2cpp::il2cpp_string_new_utf16 = [](const Il2CppChar* chars, int32_t len) {
        static Il2CppString result;
        result.text.assign(chars, chars + len);
        return &result;
    };
    radical::test::set_env("RADICAL_INPUT_SCRIPT", script_path.c_str());
    input::init();
    expect(!input::script_failed(), "valid input script parses without error");
    expect(input::script_active(), "input script is active after init");

    // Startup `frame -1 connect joystick1 "Test Pad"` must be visible BEFORE frame 0!
    const auto names0 = input::joystick_names();
    expect(names0.size() == 1 && names0[0] == "Test Pad",
           "frame -1 connect publishes joystick name before frame 0");

    const int kSpace = input::keycode_from_enum_name("Space");
    const int kReturn = input::keycode_from_enum_name("Return");
    const int kJoy1Btn3 = input::key::Joystick1Button0 + 3;
    const int kAnyJoyBtn3 = input::key::JoystickButton0 + 3;

    // Frame 0: Space and A down, with quoted text including a UTF-16 surrogate pair.
    input::begin_frame(0, 0.05f);
    expect_eq(input::get_axis("MouseX", true), 0.0f, "first mouse position has no delta");
    expect(input::get_key(kSpace) && input::get_key_down(kSpace) && !input::get_key_up(kSpace),
           "script frame 0: Space down");
    expect(input::input_string() == u"hi #1\U0001F600", "script frame 0: quoted text preserves spaces and '#'");
    check_input_bindings("Horizontal", -0.15f, -1.0f, u"hi #1\U0001F600");
    check_named_key(u"space", kSpace);
    check_named_key(u"return", kReturn);

    // Frame 1: up Space, tap Return 2 (down on frame 1, up on frame 3)
    input::begin_frame(1, 0.05f);
    expect(!input::get_key(kSpace) && !input::get_key_down(kSpace) && input::get_key_up(kSpace),
           "script frame 1: Space up");
    expect(input::input_string().empty(), "script frame 1: input_string clears next frame");
    check_input_bindings("Horizontal", 0, 0, u"");
    expect(input::get_key(kReturn) && input::get_key_down(kReturn) && !input::get_key_up(kReturn),
           "script frame 1: tap Return goes down");
    check_named_key(u"space", kSpace);
    check_named_key(u"return", kReturn);

    // Frame 2: Return still held; mouse 120 340, mousedown 0, scroll -2 1, axis joystick1 0 0.75, button joystick1 3 down
    input::begin_frame(2, 0.05f);
    expect(input::get_key(kReturn) && !input::get_key_down(kReturn) && !input::get_key_up(kReturn),
           "script frame 2: tap Return held on middle frame");
    check_named_key(u"return", kReturn);
    float mx = 0, my = 0, sx = 0, sy = 0;
    input::get_mouse_position(mx, my);
    input::mouse_scroll_delta(sx, sy);
    expect_near(mx, 120.0f, 1e-5f, "script frame 2: mouse x");
    expect_near(my, 340.0f, 1e-5f, "script frame 2: mouse y");
    expect_eq(input::get_axis("MouseX", true), 55.0f, "script uses absolute position deltas");
    expect(input::get_mouse_button(0) && input::get_mouse_button_down(0), "script frame 2: mousedown 0");
    expect_near(sx, 1.0f, 1e-5f, "script frame 2: scroll dx");
    expect_near(sy, -2.0f, 1e-5f, "script frame 2: scroll dy");
    expect_near(input::get_axis("JoyX", false), 0.75f, 1e-5f, "script frame 2: joystick1 axis 0 -> JoyX");
    check_input_bindings("JoyX", 0.75f, 0.75f, u"");
    expect(input::get_key(kJoy1Btn3) && input::get_key_down(kJoy1Btn3) && input::get_key(kAnyJoyBtn3),
           "script frame 2: joystick1 button 3 down (both specific and any-joystick KeyCodes)");

    // Frame 3: tap Return ends (frame 1 + 2), mouseup 0
    input::begin_frame(3, 0.05f);
    expect(!input::get_key(kReturn) && input::get_key_up(kReturn), "script frame 3: tap Return released after 2 frames");
    check_named_key(u"return", kReturn);
    expect(!input::get_mouse_button(0) && input::get_mouse_button_up(0), "script frame 3: mouseup 0");
    input::mouse_scroll_delta(sx, sy);
    expect_near(sx, 0.0f, 1e-5f, "scroll dx resets next frame");
    expect_near(sy, 0.0f, 1e-5f, "scroll dy resets next frame");

    // Frame 4: `end` releases all held buttons/axes and disconnects script-named joystick.
    input::begin_frame(4, 0.05f);
    expect(!input::script_active(), "script frame 4: `end` deactivates script");
    check_named_key(u"return", kReturn);
    expect(!input::get_key(kJoy1Btn3) && input::get_key_up(kJoy1Btn3),
           "script `end` releases held joystick buttons");
    expect_near(input::get_axis("JoyX", false), 0.0f, 1e-5f, "script `end` zeroes joystick axes");
    expect(input::joystick_names().empty(), "script `end` disconnects script-named joysticks");

    // Clear edges with one idle frame.
    input::begin_frame(5, 0.05f);
    check_input_bindings("Horizontal", 0, 0, u"");
    radical::test::set_env("RADICAL_INPUT_SCRIPT", "");
    il2cpp::il2cpp_string_length = nullptr;
    il2cpp::il2cpp_string_chars = nullptr;
    il2cpp::il2cpp_string_new_utf16 = nullptr;
}

// ---- Test 1b: Joystick name publishing on connect/disconnect/rename & stability across frames ----

void test_joystick_names_publishing() {
    int frame = 6;
    expect(input::joystick_names().empty(), "joystick_names starts empty after script teardown");

    // Connect updates joystick_names() immediately, before begin_frame().
    input::joystick_connect(1, "Pad One");
    auto names = input::joystick_names();
    expect(names.size() == 1 && names[0] == "Pad One",
           "joystick_connect(1) publishes name immediately without waiting for begin_frame");

    // begin_frame() preserves published names across frames.
    input::begin_frame(frame++, 0.016f);
    input::begin_frame(frame++, 0.016f);
    names = input::joystick_names();
    expect(names.size() == 1 && names[0] == "Pad One",
           "begin_frame preserves joystick_names across frames");

    // Connecting slot 3 leaves an empty gap at slot 2 and publishes immediately.
    input::joystick_connect(3, "Pad Three");
    names = input::joystick_names();
    expect(names.size() == 3 && names[0] == "Pad One" && names[1].empty() && names[2] == "Pad Three",
           "joystick_connect(3) publishes gap-preserved names immediately");
    input::begin_frame(frame++, 0.016f);
    names = input::joystick_names();
    expect(names.size() == 3 && names[0] == "Pad One" && names[1].empty() && names[2] == "Pad Three",
           "begin_frame preserves gap-padded joystick_names");

    // No-op reconnect with identical name and release_all/reset_input_axes leave names intact.
    input::joystick_connect(1, "Pad One");
    input::release_all();
    input::reset_input_axes();
    names = input::joystick_names();
    expect(names.size() == 3 && names[0] == "Pad One" && names[2] == "Pad Three",
           "release_all and reset_input_axes preserve connected joystick_names");

    // Renaming updates immediately without requiring begin_frame().
    input::joystick_connect(1, "Pad One Renamed");
    names = input::joystick_names();
    expect(names.size() == 3 && names[0] == "Pad One Renamed" && names[2] == "Pad Three",
           "joystick_connect rename updates joystick_names immediately");

    // Disconnecting trailing slot trims trailing empty entries immediately.
    input::joystick_connect(3, "");
    names = input::joystick_names();
    expect(names.size() == 1 && names[0] == "Pad One Renamed",
           "disconnecting trailing joystick trims trailing gaps immediately");
    input::begin_frame(frame++, 0.016f);
    names = input::joystick_names();
    expect(names.size() == 1 && names[0] == "Pad One Renamed",
           "begin_frame preserves trimmed joystick_names");

    // Disconnecting remaining joystick clears list immediately and stays empty across frames.
    input::joystick_connect(1, "");
    expect(input::joystick_names().empty(), "disconnecting last joystick clears joystick_names immediately");
    input::begin_frame(frame++, 0.016f);
    expect(input::joystick_names().empty(), "begin_frame keeps joystick_names empty after full disconnect");
}

// ---- Test 2: Axis gravity, sensitivity, deadzone, snap, invert, mouse delta, GetButton ----

void test_axes_and_smoothing() {
    int frame = 10;
    const int kD = input::keycode_from_enum_name("D");
    const int kA = input::keycode_from_enum_name("A");
    const int kRight = input::keycode_from_enum_name("RightArrow");
    const int kW = input::keycode_from_enum_name("W");
    const int kS = input::keycode_from_enum_name("S");
    const int kE = input::keycode_from_enum_name("E");

    bool found = false;
    expect_near(input::get_axis("NoSuchAxis", false, &found), 0.0f, 1e-6f, "unknown axis returns 0");
    expect(!found, "unknown axis sets found=false");

    // Sensitivity ramp: Horizontal has sensitivity=3, gravity=3, snap=true. With dt=0.1, step=0.3.
    input::key_event(kD, true);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false, &found), 0.3f, 1e-5f, "sensitivity ramp step 1 -> 0.3");
    expect(found, "Horizontal sets found=true");
    expect_near(input::get_axis("Horizontal", true), 1.0f, 1e-5f, "GetAxisRaw immediately returns 1.0");
    expect(input::get_button("Horizontal", 0) && input::get_button("Horizontal", 1),
           "GetButton / GetButtonDown true on positive key press");

    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.6f, 1e-5f, "sensitivity ramp step 2 -> 0.6");
    expect(input::get_button("Horizontal", 0) && !input::get_button("Horizontal", 1),
           "GetButtonDown clears next frame while GetButton stays true");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.9f, 1e-5f, "sensitivity ramp step 3 -> 0.9");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 1.0f, 1e-5f, "sensitivity ramp clamps at 1.0");

    // Gravity decay on release: 1.0 -> 0.7 -> 0.4 -> 0.1 -> 0.0.
    input::key_event(kD, false);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.7f, 1e-5f, "gravity decay step 1 -> 0.7");
    expect_near(input::get_axis("Horizontal", true), 0.0f, 1e-5f, "GetAxisRaw immediately 0 on release");
    expect(!input::get_button("Horizontal", 0) && input::get_button("Horizontal", 2),
           "GetButtonUp true on release frame");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.4f, 1e-5f, "gravity decay step 2 -> 0.4");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.1f, 1e-5f, "gravity decay step 3 -> 0.1");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.0f, 1e-5f, "gravity decay settles at 0.0");

    // Snap=true: ramp up via altPositiveButton (RightArrow) to 0.9, then reverse to A.
    // Note (Radical behaviour, runtime/input/input.cpp:190-192): snap resets to 0 and ramps toward target in the same frame.
    input::key_event(kRight, true);
    for (int i = 0; i < 3; ++i) input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), 0.9f, 1e-5f, "altPositiveButton ramps Horizontal to 0.9");
    input::key_event(kRight, false);
    input::key_event(kA, true);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", false), -0.3f, 1e-5f,
                "snap=true resets positive axis to 0 before ramping negative to -0.3 (Radical same-frame ramp)");
    expect_near(input::get_axis("Horizontal", true), -1.0f, 1e-5f, "GetAxisRaw is -1.0 on negative key");

    // Holding both positive and negative cancels target to 0 (gravity decays toward 0).
    input::key_event(kD, true);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("Horizontal", true), 0.0f, 1e-5f, "holding pos+neg gives raw 0");
    expect_near(input::get_axis("Horizontal", false), 0.0f, 1e-5f, "pos+neg decays -0.3 -> 0.0 via gravity");
    input::key_event(kD, false);
    input::key_event(kA, false);
    input::begin_frame(frame++, 0.1f);

    // Snap=false: SmoothNoSnap (sensitivity=4, gravity=2, snap=false). Ramp W 2 frames -> 0.8, reverse to S -> 0.4 -> 0.0 -> -0.4.
    input::key_event(kW, true);
    input::begin_frame(frame++, 0.1f);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("SmoothNoSnap", false), 0.8f, 1e-5f, "SmoothNoSnap ramps to 0.8");
    input::key_event(kW, false);
    input::key_event(kS, true);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("SmoothNoSnap", false), 0.4f, 1e-5f,
                "snap=false moves smoothly from 0.8 toward -1 -> 0.4 without snapping");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("SmoothNoSnap", false), 0.0f, 1e-5f, "snap=false crosses 0.0");
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("SmoothNoSnap", false), -0.4f, 1e-5f, "snap=false continues to -0.4");
    input::key_event(kS, false);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("SmoothNoSnap", false), -0.2f, 1e-5f, "gravity=2 decays -0.4 -> -0.2");

    // Invert=true with sensitivity=0, gravity=0.
    // Note (Radical behaviour, runtime/input/input.cpp:192-194): sensitivity <= 0 and gravity <= 0 jump immediately
    // to target / 0 (rather than stalling at 0).
    input::key_event(kE, true);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("InvertedInstant", false), -1.0f, 1e-5f,
                "invert=true + sensitivity=0 gives -1 (Radical instant-jump)");
    expect_near(input::get_axis("InvertedInstant", true), -1.0f, 1e-5f, "invert=true also inverts GetAxisRaw");
    input::key_event(kE, false);
    input::begin_frame(frame++, 0.1f);
    expect_near(input::get_axis("InvertedInstant", false), 0.0f, 1e-5f,
                "gravity=0 resets immediately to 0 (Radical instant-reset)");

    // Joystick deadzone (JoyX: dead=0.2f, joyNum=1, axis=0): inside deadzone gives 0; outside gives a non-zero
    // value with the right sign (Unity does not specify whether values past dead are rescaled).
    input::joystick_axis(1, 0, 0.19f);
    input::begin_frame(frame++, 0.05f);
    expect_near(input::get_axis("JoyX", false), 0.0f, 1e-5f, "joystick value +0.19 inside deadzone 0.2 -> 0");
    input::joystick_axis(1, 0, -0.19f);
    input::begin_frame(frame++, 0.05f);
    expect_near(input::get_axis("JoyX", false), 0.0f, 1e-5f, "joystick value -0.19 inside deadzone 0.2 -> 0");
    input::joystick_axis(1, 0, 0.25f);
    input::begin_frame(frame++, 0.05f);
    const float joy_pos = input::get_axis("JoyX", false);
    expect(joy_pos > 0.0f && joy_pos <= 1.0f, "joystick value +0.25 outside deadzone gives positive non-zero value");
    input::joystick_axis(1, 0, -0.8f);
    input::begin_frame(frame++, 0.05f);
    const float joy_neg = input::get_axis("JoyX", false);
    expect(joy_neg < 0.0f && joy_neg >= -1.0f, "joystick value -0.8 outside deadzone gives negative non-zero value");
    input::joystick_axis(1, 0, 0.0f);

    // Mouse movement delta axis (MouseX: type=1, axis=0, sensitivity=0.5).
    input::mouse_move(100.0f, 50.0f);
    input::begin_frame(frame++, 0.05f);
    input::mouse_move(120.0f, 50.0f);
    input::begin_frame(frame++, 0.05f);
    expect_near(input::get_axis("MouseX", false), 10.0f, 1e-5f, "MouseX delta (+20 * 0.5) == 10.0");
    input::begin_frame(frame++, 0.05f);
    expect_near(input::get_axis("MouseX", false), 0.0f, 1e-5f, "MouseX returns 0 when mouse is stationary");

    // reset_input_axes clears smoothed axis and held keys.
    input::key_event(kD, true);
    input::begin_frame(frame++, 0.1f);
    input::reset_input_axes();
    expect_near(input::get_axis("Horizontal", false), 0.0f, 1e-6f, "reset_input_axes zeroes smoothed axis");
    expect(!input::get_key(kD), "reset_input_axes clears held key");
}

// Synthetic device events only. No foreground window or system cursor is needed.
void test_locked_mouse() {
    int frame = 60;
    auto latch = [&] { input::begin_frame(frame++, 0.016f); };
    auto position = [](float x, float y) {
        float mx, my;
        input::get_mouse_position(mx, my);
        expect_eq(mx, x, "mouse position x");
        expect_eq(my, y, "mouse position y");
    };

    input::set_mouse_lock(true, 480, 272);
    latch();
    position(480, 272);
    expect_eq(input::get_axis("MouseX", false), 0.0f, "locking does not turn the center jump into movement");
    for (int i = 0; i < 32; ++i) {
        input::mouse_relative(600, -10);
        input::mouse_move(959, 0);  // legacy movement or button position
        input::mouse_relative(-100, 4);
        input::set_mouse_lock(true, 480, 272);  // polling an unchanged lock preserves pending motion
        latch();
        position(480, 272);
        expect_eq(input::get_axis("MouseX", false), 250.0f, "movement past the edge continues every frame");
        expect_eq(input::get_axis("MouseX", true), 250.0f, "raw reads the same accumulated counts");
        expect_eq(input::get_axis("MouseY", true), 12.0f, "vertical sensitivity and inversion apply once");
    }
    input::set_mouse_lock(true, 640.5f, 360.5f);
    input::mouse_scroll(0, -2);
    input::key_event(input::key::Mouse0, true);
    latch();
    position(640.5f, 360.5f);
    expect_eq(input::get_axis("MouseX", true), 0.0f, "resize and idle produce no residual motion");
    expect_eq(input::get_axis("Wheel", false), -2.0f, "locked wheel still works");
    expect(input::get_mouse_button_down(0), "locked button still works");
    input::mouse_relative(20, 20);
    input::release_all();
    input::mouse_relative(30, 30);
    latch();
    expect(input::get_mouse_button_up(0), "focus loss releases mouse buttons");
    expect_eq(input::get_axis("MouseX", true), 0.0f, "focus loss clears pending and ignores inactive motion");
    input::set_mouse_lock(true, 480, 272);
    input::mouse_relative(-8, 0);
    latch();
    position(480, 272);
    expect_eq(input::get_axis("MouseX", true), -4.0f, "only new motion after focus regain");
    input::mouse_relative(10, 20);
    input::reset_input_axes();
    latch();
    expect_eq(input::get_axis("MouseX", true), 0.0f, "reset drops pending counts");
    input::mouse_relative(10, 20);
    input::set_mouse_lock(false);
    latch();
    expect_eq(input::get_axis("MouseX", true), 0.0f, "unlock drops outstanding motion");
    input::mouse_move(20, 30);
    latch();
    position(20, 30);
    expect_eq(input::get_axis("MouseX", true), 0.0f, "delayed absolute sample after unlock establishes baseline");
    input::mouse_relative(100, 100);
    input::mouse_move(28, 36);
    latch();
    position(28, 36);
    expect_eq(input::get_axis("MouseX", true), 4.0f, "absolute deltas resume after unlock");
}

// ---- Test 3: GetKey / GetKeyDown / GetKeyUp frame transitions & sub-frame edges ----

void test_key_frame_transitions() {
    int frame = 100;
    const int kZ = input::keycode_from_enum_name("Z");

    // Idle baseline
    input::begin_frame(frame++, 0.016f);
    expect(!input::get_key(kZ) && !input::get_key_down(kZ) && !input::get_key_up(kZ), "idle key: all false");
    expect(!input::any_key() && !input::any_key_down(), "idle: any_key and any_key_down false");

    // Frame N: pressed
    input::key_event(kZ, true);
    input::begin_frame(frame++, 0.016f);
    expect(input::get_key(kZ) && input::get_key_down(kZ) && !input::get_key_up(kZ),
           "press frame: GetKey=true, GetKeyDown=true, GetKeyUp=false");
    expect(input::any_key() && input::any_key_down(), "press frame: any_key and any_key_down true");

    // Frame N+1: held
    input::begin_frame(frame++, 0.016f);
    expect(input::get_key(kZ) && !input::get_key_down(kZ) && !input::get_key_up(kZ),
           "held frame: GetKey=true, GetKeyDown=false, GetKeyUp=false");
    expect(input::any_key() && !input::any_key_down(), "held frame: any_key=true, any_key_down=false");

    // Frame N+2: released
    input::key_event(kZ, false);
    input::begin_frame(frame++, 0.016f);
    expect(!input::get_key(kZ) && !input::get_key_down(kZ) && input::get_key_up(kZ),
           "release frame: GetKey=false, GetKeyDown=false, GetKeyUp=true");

    // Frame N+3: idle again
    input::begin_frame(frame++, 0.016f);
    expect(!input::get_key(kZ) && !input::get_key_down(kZ) && !input::get_key_up(kZ),
           "post-release frame: GetKeyUp cleared to false");

    // Sub-frame tap (press + release between two latches): Down=true, Up=true, Held=false!
    input::key_event(kZ, true);
    input::key_event(kZ, false);
    input::begin_frame(frame++, 0.016f);
    expect(!input::get_key(kZ) && input::get_key_down(kZ) && input::get_key_up(kZ),
           "sub-frame press+release: GetKey=false, GetKeyDown=true, GetKeyUp=true");

    // Sub-frame release + re-press while held: Down=true, Up=true, Held=true!
    input::key_event(kZ, true);
    input::begin_frame(frame++, 0.016f);
    input::key_event(kZ, false);
    input::key_event(kZ, true);
    input::begin_frame(frame++, 0.016f);
    expect(input::get_key(kZ) && input::get_key_down(kZ) && input::get_key_up(kZ),
           "sub-frame release+repress: GetKey=true, GetKeyDown=true, GetKeyUp=true");
    input::key_event(kZ, false);
    input::begin_frame(frame++, 0.016f);
}

// ---- Test 4: Touch-to-mouse simulation & multi-touch ----

void test_touch_to_mouse() {
    int frame = 200;
    input::set_touch_supported(true);
    input::set_simulate_mouse_with_touches(true);
    input::set_multi_touch_enabled(true);
    input::begin_frame(frame++, 0.016f);

    float mx = 0, my = 0;
    input::Touch t{};

    // First finger down at (100, 200) -> Began, fingerId 0, drives Mouse0 + position.
    input::touch_contact(10, true, 100.0f, 200.0f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::touch_count(), 1, "touch down: touch_count == 1");
    expect(input::get_touch(0, t), "get_touch(0) succeeds");
    expect_eq(t.finger_id, 0, "first touch gets fingerId 0");
    expect(t.phase == input::TouchPhase::Began, "first frame phase is Began");
    expect_near(t.x, 100.0f, 1e-5f, "touch Began x");
    expect_near(t.y, 200.0f, 1e-5f, "touch Began y");
    expect_near(t.dx, 0.0f, 1e-5f, "touch Began dx == 0");
    expect_near(t.dy, 0.0f, 1e-5f, "touch Began dy == 0");
    input::get_mouse_position(mx, my);
    expect(input::get_mouse_button(0) && input::get_mouse_button_down(0),
           "touch-to-mouse: Mouse0 down on Began");
    expect_near(mx, 100.0f, 1e-5f, "touch-to-mouse: mouse x follows first finger");
    expect_near(my, 200.0f, 1e-5f, "touch-to-mouse: mouse y follows first finger");

    // Move first finger to (130, 240) -> Moved, dx=30, dy=40, raw=(100,200), Mouse0 held.
    input::touch_contact(10, true, 130.0f, 240.0f);
    input::begin_frame(frame++, 0.016f);
    expect(input::get_touch(0, t), "get_touch(0) on move");
    expect(t.phase == input::TouchPhase::Moved, "moved touch phase is Moved");
    expect_near(t.dx, 30.0f, 1e-5f, "touch Moved dx");
    expect_near(t.dy, 40.0f, 1e-5f, "touch Moved dy");
    expect_near(t.raw_x, 100.0f, 1e-5f, "touch raw_x preserves start x");
    expect_near(t.raw_y, 200.0f, 1e-5f, "touch raw_y preserves start y");
    input::get_mouse_position(mx, my);
    expect(input::get_mouse_button(0) && !input::get_mouse_button_down(0),
           "touch-to-mouse: Mouse0 held on Moved");
    expect_near(mx, 130.0f, 1e-5f, "touch-to-mouse: mouse x updated on Moved");
    expect_near(my, 240.0f, 1e-5f, "touch-to-mouse: mouse y updated on Moved");

    // Stationary frame
    input::begin_frame(frame++, 0.016f);
    expect(input::get_touch(0, t) && t.phase == input::TouchPhase::Stationary, "unmoved touch is Stationary");
    expect_near(t.dx, 0.0f, 1e-5f, "Stationary dx == 0");

    // Second finger down at (400, 500): gets fingerId 1, must NOT hijack mouse position!
    input::touch_contact(20, true, 400.0f, 500.0f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::touch_count(), 2, "second finger down: touch_count == 2");
    input::Touch t1{};
    expect(input::get_touch(1, t1) && t1.finger_id == 1 && t1.phase == input::TouchPhase::Began,
           "second finger gets fingerId 1 and Began");
    input::get_mouse_position(mx, my);
    expect_near(mx, 130.0f, 1e-5f, "second finger does not hijack mouse x");
    expect_near(my, 240.0f, 1e-5f, "second finger does not hijack mouse y");

    // Lift first finger at (135, 245) -> Ended, clean Mouse0 up; second finger does NOT hijack Mouse0.
    input::touch_contact(10, false, 135.0f, 245.0f);
    input::begin_frame(frame++, 0.016f);
    expect(input::get_touch(0, t) && t.phase == input::TouchPhase::Ended, "lifted first finger reports Ended");
    expect(!input::get_mouse_button(0) && input::get_mouse_button_up(0),
           "lifting first finger triggers clean Mouse0 up");
    input::get_mouse_position(mx, my);
    expect_near(mx, 135.0f, 1e-5f, "mouse x updates to lift position");
    expect_near(my, 245.0f, 1e-5f, "mouse y updates to lift position");

    // Next frame: lifted finger removed; remaining finger keeps fingerId 1; Mouse0 stays false.
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::touch_count(), 1, "lifted finger removed on following frame");
    expect(input::get_touch(0, t) && t.finger_id == 1, "surviving finger retains fingerId 1");
    expect(!input::get_mouse_button(0) && !input::get_mouse_button_down(0),
           "surviving second finger does not take over Mouse0");

    // Focus loss (release_all) cancels active finger.
    input::release_all();
    input::begin_frame(frame++, 0.016f);
    expect(input::touch_count() == 1 && input::get_touch(0, t) && t.phase == input::TouchPhase::Canceled,
           "release_all reports active touch as Canceled");
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::touch_count(), 0, "canceled touch cleared next frame");

    // simulate_mouse_with_touches = false: finger does NOT touch Mouse0 or mouse position.
    input::set_simulate_mouse_with_touches(false);
    input::mouse_move(10.0f, 20.0f);
    input::begin_frame(frame++, 0.016f);
    input::touch_contact(30, true, 500.0f, 600.0f);
    input::begin_frame(frame++, 0.016f);
    expect(!input::get_mouse_button(0) && !input::get_mouse_button_down(0),
           "simulate_mouse_with_touches=false does not press Mouse0");
    input::get_mouse_position(mx, my);
    expect_near(mx, 10.0f, 1e-5f, "simulate_mouse_with_touches=false leaves mouse x unchanged");
    expect_near(my, 20.0f, 1e-5f, "simulate_mouse_with_touches=false leaves mouse y unchanged");

    // multi_touch_enabled = false: second simultaneous finger is hidden from touch_count/get_touch.
    input::set_multi_touch_enabled(false);
    input::touch_contact(31, true, 700.0f, 800.0f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::touch_count(), 1, "multi_touch_enabled=false reports only the first finger");
    input::touch_contact(30, false, 500.0f, 600.0f);
    input::touch_contact(31, false, 700.0f, 800.0f);
    input::begin_frame(frame++, 0.016f);
    input::begin_frame(frame++, 0.016f);
    input::set_multi_touch_enabled(true);
    input::set_simulate_mouse_with_touches(true);
}

// ---- Test 5: PS Vita rear touch panel (back touch) lifecycle, isolation, clamping & icalls ----

void test_back_touch() {
    int frame = 300;
    using BackTouchSupportedFn = bool (*)();
    using BackTouchCountFn = int32_t (*)();
    using GetBackTouchFn = bool (*)(int32_t, int32_t*, float*, float*, int32_t*);

    auto ic_supported = radical::test::test_icall<BackTouchSupportedFn>("Radical.Input::BackTouchSupported()");
    auto ic_count = radical::test::test_icall<BackTouchCountFn>("Radical.Input::BackTouchCount()");
    auto ic_get = radical::test::test_icall<GetBackTouchFn>(
        "Radical.Input::GetBackTouch(System.Int32,System.Int32&,System.Single&,System.Single&,System.Int32&)");

    // Default on PC (without a backtouch script): unsupported, 0 contacts.
    expect(!input::back_touch_supported(), "PC default: back_touch_supported() is false");
    expect(ic_supported && !ic_supported(), "Radical.Input::BackTouchSupported() is false by default on PC");
    expect_eq(input::back_touch_count(), 0, "initial back_touch_count == 0");
    expect(ic_count && ic_count() == 0, "Radical.Input::BackTouchCount() == 0 initially");

    // Out-of-range get_back_touch & icall zeroing / null tolerance.
    input::Touch t{};
    expect(!input::get_back_touch(-1, t), "get_back_touch(-1) returns false");
    expect(!input::get_back_touch(0, t), "get_back_touch(0) returns false when empty");
    if (ic_get) {
        int32_t fid = -99, phase = -99;
        float bx = 9.0f, by = 9.0f;
        expect(!ic_get(0, &fid, &bx, &by, &phase), "GetBackTouch(0) returns false when empty");
        expect_eq(fid, 0, "out-of-range GetBackTouch zeroes finger_id");
        expect_near(bx, 0.0f, 1e-6f, "out-of-range GetBackTouch zeroes x");
        expect_near(by, 0.0f, 1e-6f, "out-of-range GetBackTouch zeroes y");
        expect_eq(phase, 0, "out-of-range GetBackTouch zeroes phase");
        expect(!ic_get(-1, nullptr, nullptr, nullptr, nullptr),
               "out-of-range GetBackTouch handles all-null out pointers");
    }

    input::set_back_touch_supported(true);
    expect(input::back_touch_supported(), "set_back_touch_supported(true) enables back touch");
    expect(ic_supported && ic_supported(), "Radical.Input::BackTouchSupported() reflects true");

    // Baseline mouse + front touch state to verify strict isolation.
    input::set_simulate_mouse_with_touches(true);
    input::set_multi_touch_enabled(false);  // front multi-touch off must NOT restrict rear multi-touch
    input::mouse_move(42.0f, 84.0f);
    input::begin_frame(frame++, 0.016f);

    // Negative source is ignored.
    input::back_touch_contact(-1, true, 0.5f, 0.5f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 0, "negative back_touch source is ignored");

    // First contact down at (0.2, 0.8) -> Began, fingerId 0; mouse and front touches untouched.
    input::back_touch_contact(100, true, 0.2f, 0.8f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 1, "back touch down: count == 1");
    expect_eq(input::touch_count(), 0, "back touch never enters front touch_count()");
    float mx = 0, my = 0;
    input::get_mouse_position(mx, my);
    expect(!input::get_mouse_button(0) && !input::get_mouse_button_down(0),
           "back touch never presses Mouse0 even with simulate_mouse_with_touches=true");
    expect_near(mx, 42.0f, 1e-5f, "back touch leaves mouse x unchanged");
    expect_near(my, 84.0f, 1e-5f, "back touch leaves mouse y unchanged");
    expect(input::get_back_touch(0, t), "get_back_touch(0) succeeds on Began");
    expect_eq(t.finger_id, 0, "first back touch gets finger_id 0");
    expect(t.phase == input::TouchPhase::Began, "first frame back touch phase is Began");
    expect_near(t.x, 0.2f, 1e-5f, "back touch Began x");
    expect_near(t.y, 0.8f, 1e-5f, "back touch Began y");
    expect_near(t.dx, 0.0f, 1e-5f, "back touch Began dx == 0");
    expect_near(t.dy, 0.0f, 1e-5f, "back touch Began dy == 0");
    if (ic_get && ic_count) {
        expect_eq(ic_count(), 1, "Radical.Input::BackTouchCount() == 1");
        int32_t fid = -1, phase = -1;
        float bx = -1.0f, by = -1.0f;
        expect(ic_get(0, &fid, &bx, &by, &phase), "Radical.Input::GetBackTouch(0) returns true");
        expect_eq(fid, 0, "icall finger_id == 0");
        expect_near(bx, 0.2f, 1e-5f, "icall x == 0.2");
        expect_near(by, 0.8f, 1e-5f, "icall y == 0.8");
        expect_eq(phase, int32_t(input::TouchPhase::Began), "icall phase == Began");
        // Partial and all-null out pointers on a valid index must succeed cleanly.
        float only_x = -1.0f;
        expect(ic_get(0, nullptr, &only_x, nullptr, nullptr), "GetBackTouch allows null out pointers");
        expect_near(only_x, 0.2f, 1e-5f, "GetBackTouch writes non-null out pointer");
    }

    // Stationary frame (no contact update).
    input::begin_frame(frame++, 0.016f);
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Stationary, "unmoved back touch is Stationary");
    expect_near(t.dx, 0.0f, 1e-5f, "back touch Stationary dx == 0");
    expect_near(t.dy, 0.0f, 1e-5f, "back touch Stationary dy == 0");

    // Moved frame with dx/dy + second finger down simultaneously (even while front multi_touch=false)
    // + a front touch down simultaneously (to verify independent finger_ids and surface isolation).
    input::back_touch_contact(100, true, 0.35f, 0.60f);
    input::back_touch_contact(200, true, 0.85f, 0.15f);
    input::touch_contact(500, true, 300.0f, 200.0f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 2, "rear multi-touch reports 2 fingers even when front multi_touch is false");
    expect_eq(input::touch_count(), 1, "front touch reports only its 1 finger");
    expect(input::get_back_touch(0, t), "get_back_touch(0) on Moved");
    expect(t.phase == input::TouchPhase::Moved, "moved back touch phase is Moved");
    expect_near(t.dx, 0.15f, 1e-5f, "back touch Moved dx");
    expect_near(t.dy, -0.20f, 1e-5f, "back touch Moved dy");
    expect_near(t.raw_x, 0.2f, 1e-5f, "back touch raw_x preserves start x");
    expect_near(t.raw_y, 0.8f, 1e-5f, "back touch raw_y preserves start y");
    input::Touch t1{};
    expect(input::get_back_touch(1, t1) && t1.finger_id == 1 && t1.phase == input::TouchPhase::Began,
           "second back finger gets finger_id 1 and Began");
    input::Touch front{};
    expect(input::get_touch(0, front) && front.finger_id == 0,
           "front finger keeps independent finger_id 0 alongside rear fingers");
    input::touch_contact(500, false, 300.0f, 200.0f);

    // Lift first rear finger -> Ended; next frame removed; new third contact reuses lowest free finger_id (0).
    input::back_touch_contact(100, false, 0.35f, 0.60f);
    input::begin_frame(frame++, 0.016f);
    expect(input::get_back_touch(0, t) && t.finger_id == 0 && t.phase == input::TouchPhase::Ended,
           "lifted first back finger reports Ended");
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 1, "lifted back finger removed on next frame");
    expect(input::get_back_touch(0, t) && t.finger_id == 1, "surviving back finger keeps finger_id 1");

    input::back_touch_contact(300, true, 0.5f, 0.5f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 2, "third back finger added alongside surviving finger");
    expect(input::get_back_touch(1, t1) && t1.finger_id == 0 && t1.phase == input::TouchPhase::Began,
           "new back finger reuses lowest free finger_id 0");

    // Focus loss (release_all) cancels all active rear touches.
    input::release_all();
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 2, "release_all reports both active back touches as Canceled");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Canceled, "back touch 0 Canceled");
    expect(input::get_back_touch(1, t1) && t1.phase == input::TouchPhase::Canceled, "back touch 1 Canceled");
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 0, "canceled back touches cleared next frame");

    // Clamping / bounds: out-of-range and non-finite coordinates clamp into [0, 1].
    input::back_touch_contact(400, true, -0.5f, 1.75f);
    input::back_touch_contact(401, true, std::nanf(""), std::numeric_limits<float>::infinity());
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 2, "clamped back contacts latched");
    expect(input::get_back_touch(0, t), "get_back_touch(0) clamped");
    expect_near(t.x, 0.0f, 1e-6f, "negative x clamped to 0.0");
    expect_near(t.y, 1.0f, 1e-6f, "y > 1 clamped to 1.0");
    expect(input::get_back_touch(1, t1), "get_back_touch(1) non-finite");
    expect_near(t1.x, 0.0f, 1e-6f, "NaN x sanitized to 0.0");
    expect_near(t1.y, 0.0f, 1e-6f, "+inf y sanitized to 0.0");

    // Sub-frame press + lift on a fresh contact reports Ended once.
    input::back_touch_contact(400, false, 0.0f, 1.0f);
    input::back_touch_contact(401, false, 0.0f, 0.0f);
    input::begin_frame(frame++, 0.016f);
    input::begin_frame(frame++, 0.016f);
    input::back_touch_contact(402, true, 0.4f, 0.6f);
    input::back_touch_contact(402, false, 0.45f, 0.65f);
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 1, "sub-frame back touch tap latched");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Ended,
           "sub-frame back touch press+release reports Ended");
    expect_near(t.x, 0.45f, 1e-5f, "sub-frame back touch keeps release x");
    expect_near(t.y, 0.65f, 1e-5f, "sub-frame back touch keeps release y");
    input::begin_frame(frame++, 0.016f);
    expect_eq(input::back_touch_count(), 0, "sub-frame back touch cleared next frame");

    input::set_multi_touch_enabled(true);
    input::set_back_touch_supported(false);
}

// ---- Test 6: `backtouch` input script playback (in a pristine subprocess) ----

int run_backtouch_script_check(const char* script_path) {
    radical::test::set_env("RADICAL_INPUT_SCRIPT", script_path);
    input::init();
    expect(!input::script_failed() && input::script_active(), "backtouch script parses cleanly");
    expect(input::back_touch_supported(), "script with `backtouch` enables BackTouchSupported before frame 0");

    input::Touch t{}, t1{};

    // Frame 0: backtouch 0 down 0.25 0.75
    input::begin_frame(0, 0.016f);
    expect_eq(input::back_touch_count(), 1, "script frame 0: 1 back touch");
    expect_eq(input::touch_count(), 0, "script frame 0: front touch unaffected");
    expect(!input::get_mouse_button(0), "script frame 0: mouse button unaffected");
    expect(input::get_back_touch(0, t) && t.finger_id == 0 && t.phase == input::TouchPhase::Began,
           "script frame 0: contact 0 Began");
    expect_near(t.x, 0.25f, 1e-5f, "script frame 0: x == 0.25");
    expect_near(t.y, 0.75f, 1e-5f, "script frame 0: y == 0.75");

    // Frame 1: backtouch 0 move 0.35 0.65, backtouch 1 down 0.8 0.2
    input::begin_frame(1, 0.016f);
    expect_eq(input::back_touch_count(), 2, "script frame 1: 2 back touches");
    expect(input::get_back_touch(0, t) && t.finger_id == 0 && t.phase == input::TouchPhase::Moved,
           "script frame 1: contact 0 Moved");
    expect_near(t.dx, 0.10f, 1e-5f, "script frame 1: contact 0 dx");
    expect_near(t.dy, -0.10f, 1e-5f, "script frame 1: contact 0 dy");
    expect(input::get_back_touch(1, t1) && t1.finger_id == 1 && t1.phase == input::TouchPhase::Began,
           "script frame 1: contact 1 Began");

    // Frame 2: backtouch 0 up (omits x y -> keeps last position 0.35, 0.65); contact 1 Stationary.
    input::begin_frame(2, 0.016f);
    expect_eq(input::back_touch_count(), 2, "script frame 2: Ended + Stationary");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Ended, "script frame 2: contact 0 Ended");
    expect_near(t.x, 0.35f, 1e-5f, "script frame 2: contact 0 up preserves x");
    expect_near(t.y, 0.65f, 1e-5f, "script frame 2: contact 0 up preserves y");
    expect(input::get_back_touch(1, t1) && t1.phase == input::TouchPhase::Stationary,
           "script frame 2: contact 1 Stationary");

    // Frame 3: backtouch 1 up 0.85 0.25 (explicit release coordinates)
    input::begin_frame(3, 0.016f);
    expect_eq(input::back_touch_count(), 1, "script frame 3: only contact 1 remaining");
    expect(input::get_back_touch(0, t) && t.finger_id == 1 && t.phase == input::TouchPhase::Ended,
           "script frame 3: contact 1 Ended");
    expect_near(t.x, 0.85f, 1e-5f, "script frame 3: contact 1 explicit up x");
    expect_near(t.y, 0.25f, 1e-5f, "script frame 3: contact 1 explicit up y");
    expect_near(t.dx, 0.05f, 1e-5f, "script frame 3: contact 1 release dx");
    expect_near(t.dy, 0.05f, 1e-5f, "script frame 3: contact 1 release dy");

    // Frame 4: backtouch 2 down 0.5 0.5 -> reuses finger_id 0
    input::begin_frame(4, 0.016f);
    expect_eq(input::back_touch_count(), 1, "script frame 4: contact 2 down");
    expect(input::get_back_touch(0, t) && t.finger_id == 0 && t.phase == input::TouchPhase::Began,
           "script frame 4: contact 2 reuses finger_id 0");

    // Frame 5: focus 0 cancels active back touch
    input::begin_frame(5, 0.016f);
    expect_eq(input::back_touch_count(), 1, "script frame 5: focus 0 latches Canceled");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Canceled,
           "script frame 5: focus 0 cancels back touch");

    // Frame 6: focus 1 + backtouch 3 down 0.1 0.9
    input::begin_frame(6, 0.016f);
    expect_eq(input::back_touch_count(), 1, "script frame 6: contact 3 down");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Began, "script frame 6: contact 3 Began");

    // Frame 7: `end` cancels active back touch and restores BackTouchSupported to false on PC
    input::begin_frame(7, 0.016f);
    expect(!input::script_active(), "script frame 7: end deactivates script");
    expect(!input::back_touch_supported(), "script frame 7: end restores BackTouchSupported to false on PC");
    expect_eq(input::back_touch_count(), 1, "script frame 7: active back touch latched as Canceled on end");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Canceled,
           "script frame 7: contact 3 Canceled on end");

    input::begin_frame(8, 0.016f);
    expect_eq(input::back_touch_count(), 0, "script frame 8: back touch cleared after end");
    return radical::test::g_failures ? 1 : 0;
}

// ---- Test 6b: Same-frame focus 0 / end ordering with queued Win32 keyboard messages ----

int run_focus_order_script_check(const char* script_path) {
    radical::test::set_env("RADICAL_INPUT_SCRIPT", script_path);
    input::init();
    expect(!input::script_failed() && input::script_active(), "focus-order script parses cleanly");
    auto focused = test::test_icall<bool (*)()>("UnityEngine.Application::get_isFocused()");
    if (!focused) return 1;

    // Open the hidden D3D11 window on Windows so `down <Key>` posts real WM_KEYDOWN messages via
    // PostMessageW (hidden_window.cpp forces RADICAL_WINDOW=hidden).
    gfx::Device* dev = gfx::device();
#ifdef _WIN32
    if (dev) {
        expect(gfx::native_window() != nullptr, "hidden Win32 window created to exercise PostMessageW ordering");
        dev->pump_events();
    }
#else
    (void)dev;
#endif

    const int kSpace = input::keycode_from_enum_name("Space");
    const int kA = input::keycode_from_enum_name("A");
    const int kReturn = input::keycode_from_enum_name("Return");
    input::Touch t{};
    expect(focused(), "hidden window starts focused");
    screen::set_cursor_lock_state(1);

    // Frame 0: `down Space`, `backtouch 0 down 0.5 0.5`, then `focus 0` on the same frame.
    // Queued WM_KEYDOWN(Space) must be delivered BEFORE `focus 0` calls release_all(), so Space
    // reads Down+Up with GetKey false (never leaked as held!) and backtouch 0 reads Canceled.
    input::begin_frame(0, 0.016f);
    expect(!focused(), "frame 0: focus 0 clears Application.isFocused");
    expect(!input::get_key(kSpace) && input::get_key_down(kSpace) && input::get_key_up(kSpace),
           "same-frame down Space + focus 0: Space flushed and released (not leaked as held)");
    expect_eq(input::back_touch_count(), 1, "same-frame backtouch + focus 0: contact latched as Canceled");
    expect(input::get_back_touch(0, t) && t.phase == input::TouchPhase::Canceled,
           "same-frame backtouch + focus 0: phase is Canceled");

    // Frame 1: `focus 1` then `down A` -> A is held and previous canceled backtouch is cleared.
    input::begin_frame(1, 0.016f);
    expect(focused(), "frame 1: focus 1 restores Application.isFocused");
    float mx, my;
    input::get_mouse_position(mx, my);
    expect(mx == 45 && my == 67, "hidden replay keeps scripted coordinates despite the requested lock");
    expect(!input::get_key(kSpace), "frame 1: Space stays released");
    expect(input::get_key(kA) && input::get_key_down(kA) && !input::get_key_up(kA),
           "frame 1: focus 1 + down A holds A");
    expect_eq(input::back_touch_count(), 0, "frame 1: canceled backtouch cleared");

    // Frame 2: `down Return` then `end` on the same frame -> both A and queued Return are released.
    input::begin_frame(2, 0.016f);
    expect(!input::script_active(), "frame 2: end deactivates script");
    expect(!input::get_key(kA) && input::get_key_up(kA), "frame 2: end releases held A");
    expect(!input::get_key(kReturn) && input::get_key_down(kReturn) && input::get_key_up(kReturn),
           "same-frame down Return + end: Return flushed and released (not leaked as held)");

    // Frame 3: idle -> nothing remains held.
    input::begin_frame(3, 0.016f);
    input::get_mouse_position(mx, my);
    expect(mx == 45 && my == 67, "hidden window never acquires the lock after script end");
    expect(!input::get_key(kSpace) && !input::get_key(kA) && !input::get_key(kReturn),
           "frame 3: all keys remain released after end");

#ifdef _WIN32
    // WM_CHAR surrogate reset: a non-low-surrogate arriving after a stray high surrogate must clear the
    // pending high surrogate so a later stray low surrogate is not fused with it.
    if (HWND hwnd = static_cast<HWND>(gfx::native_window())) {
        SendMessageW(hwnd, WM_CHAR, 0xD83Du, 0);  // stray high surrogate
        SendMessageW(hwnd, WM_CHAR, WPARAM('A'), 0);
        SendMessageW(hwnd, WM_CHAR, 0xDE00u, 0);  // unpaired low surrogate (must NOT combine with 0xD83D)
        SendMessageW(hwnd, WM_CHAR, 0xD83Du, 0);  // valid pair -> U+1F600
        SendMessageW(hwnd, WM_CHAR, 0xDE00u, 0);
        input::begin_frame(4, 0.016f);
        const std::u16string expected{u'A', char16_t(0xDE00), char16_t(0xD83D), char16_t(0xDE00)};
        expect(input::input_string() == expected,
               "WM_CHAR non-low-surrogate clears stray high surrogate without breaking valid pairs");

        // Multi-button capture tracking and WM_CAPTURECHANGED release:
        // releasing one button keeps another held; self WM_CAPTURECHANGED preserves buttons;
        // external capture loss releases all captured buttons so none stay stuck in g_live.
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10));
        SendMessageW(hwnd, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, MAKELPARAM(10, 10));
        input::begin_frame(5, 0.016f);
        expect(input::get_mouse_button(0) && input::get_mouse_button(1),
               "WM_LBUTTONDOWN + WM_RBUTTONDOWN holds both buttons");

        SendMessageW(hwnd, WM_LBUTTONUP, MK_RBUTTON, MAKELPARAM(10, 10));
        input::begin_frame(6, 0.016f);
        expect(!input::get_mouse_button(0) && input::get_mouse_button_up(0) && input::get_mouse_button(1),
               "releasing button 0 while button 1 is held keeps button 1 held");

        // WM_CAPTURECHANGED naming this hwnd itself must not drop held buttons.
        SendMessageW(hwnd, WM_CAPTURECHANGED, 0, reinterpret_cast<LPARAM>(hwnd));
        input::begin_frame(7, 0.016f);
        expect(input::get_mouse_button(1) && !input::get_mouse_button_up(1),
               "WM_CAPTURECHANGED to self preserves captured mouse button");

        // Press button 2 alongside button 1, then lose capture externally (lParam == 0).
        SendMessageW(hwnd, WM_MBUTTONDOWN, MK_RBUTTON | MK_MBUTTON, MAKELPARAM(10, 10));
        input::begin_frame(8, 0.016f);
        expect(input::get_mouse_button(1) && input::get_mouse_button(2),
               "buttons 1 and 2 both held before external capture loss");

        SendMessageW(hwnd, WM_CAPTURECHANGED, 0, 0);
        input::begin_frame(9, 0.016f);
        expect(!input::get_mouse_button(1) && input::get_mouse_button_up(1) &&
                   !input::get_mouse_button(2) && input::get_mouse_button_up(2),
               "external WM_CAPTURECHANGED releases all captured mouse buttons without focus loss");

        input::begin_frame(10, 0.016f);
        expect(!input::get_mouse_button(0) && !input::get_mouse_button(1) && !input::get_mouse_button(2),
               "all mouse buttons remain idle after capture-loss release");
    }
#endif

    return radical::test::g_failures ? 1 : 0;
}

// ---- Test 7: Malformed input scripts rejected (each checked in a pristine subprocess) ----

intptr_t spawn_wait(const char* exe, const char* const* argv) {
#ifdef _WIN32
    return _spawnv(_P_WAIT, exe, argv);
#else
    pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        ::execv(exe, const_cast<char* const*>(argv));
        ::_exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? intptr_t(WEXITSTATUS(status)) : -1;
#endif
}

void test_malformed_scripts(const char* self_exe, const radical::test::TempDir& tmp) {
    struct BadCase {
        const char* label;
        const char* content;
    };
    const BadCase cases[] = {
        {"unterminated quote", "frame 0 text \"unclosed\n"},
        {"unknown verb", "frame 0 jump Space\n"},
        {"unknown KeyCode", "frame 0 down NotARealKey\n"},
        {"non-connect at frame -1", "frame -1 down Space\n"},
        {"axis value out of range", "frame 0 axis joystick1 0 1.5\n"},
        {"tap frames < 1", "frame 0 tap Space 0\n"},
        {"event after end", "frame 1 end\nframe 2 down Space\n"},
        {"backtouch negative id", "frame 0 backtouch -1 down 0.5 0.5\n"},
        {"backtouch id too large", "frame 0 backtouch 1024 down 0.5 0.5\n"},
        {"backtouch unknown action", "frame 0 backtouch 0 tap 0.5 0.5\n"},
        {"backtouch down missing coords", "frame 0 backtouch 0 down\n"},
        {"backtouch coord > 1", "frame 0 backtouch 0 down 1.5 0.5\n"},
        {"backtouch coord < 0", "frame 0 backtouch 0 move 0.5 -0.1\n"},
        {"backtouch up partial coord", "frame 0 backtouch 0 up 0.5\n"},
        {"backtouch up coord out of range", "frame 0 backtouch 0 up 0.5 1.1\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        std::string p = (tmp.path() / ("bad_" + std::to_string(i) + ".txt")).string();
        expect(write_text(p, cases[i].content), "wrote malformed script fixture");
        const char* argv[4] = {self_exe, "--check-bad-script", p.c_str(), nullptr};
        intptr_t rc = spawn_wait(self_exe, argv);
        expect_eq(rc, intptr_t(0), (std::string("malformed script rejected: ") + cases[i].label).c_str());
    }
    // Missing file path also fails cleanly.
    std::string missing = (tmp.path() / "does_not_exist.txt").string();
    const char* argv[4] = {self_exe, "--check-bad-script", missing.c_str(), nullptr};
    intptr_t rc = spawn_wait(self_exe, argv);
    expect_eq(rc, intptr_t(0), "missing input script file sets script_failed()");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--check-bad-script") == 0) {
        radical::test::set_env("RADICAL_INPUT_SCRIPT", argv[2]);
        input::script_init();
        return (input::script_failed() && !input::script_active()) ? 0 : 1;
    }
    if (argc == 3 && std::strcmp(argv[1], "--check-backtouch-script") == 0) {
        return run_backtouch_script_check(argv[2]);
    }
    if (argc == 3 && std::strcmp(argv[1], "--check-focus-order-script") == 0) {
        return run_focus_order_script_check(argv[2]);
    }

    radical::test::TempDir tmp("input_test");
    const std::vector<AxisSpec> axes = {
        {"Horizontal", "a", "d", "left", "right", 3.0f, 0.001f, 3.0f, true, false, 0, 0, 0},
        {"SmoothNoSnap", "s", "w", "", "", 2.0f, 0.001f, 4.0f, false, false, 0, 0, 0},
        {"InvertedInstant", "q", "e", "", "", 0.0f, 0.0f, 0.0f, false, true, 0, 0, 0},
        {"JoyX", "", "", "", "", 0.0f, 0.2f, 1.0f, false, false, 2, 0, 1},
        {"MouseX", "", "", "", "", 0.0f, 0.0f, 0.5f, false, false, 1, 0, 0},
        {"MouseY", "", "", "", "", 0.0f, 0.0f, 2.0f, false, true, 1, 1, 0},
        {"Wheel", "", "", "", "", 0.0f, 0.0f, 1.0f, false, false, 1, 2, 0},
    };
    const std::vector<uint8_t> ggm = build_ggm_with_input_manager(axes);
    expect(write_file((tmp.path() / "globalgamemanagers").string(), ggm.data(), ggm.size()),
           "wrote synthetic globalgamemanagers with InputManager");
    expect(assets::open(tmp.string(), ""), "assets::open loads synthetic InputManager");

    const std::string script_path = (tmp.path() / "replay.txt").string();
    const std::string script =
        "# comment line\n"
        "\n"
        "frame -1 connect joystick1 \"Test Pad\"\n"
        "frame 0 down Space\n"
        "frame 0 tap A 1\n"
        "frame 0 mouse 10 20\n"
        "frame 0 text \"hi #1\xF0\x9F\x98\x80\"\n"
        "frame 1 up Space\n"
        "frame 1 tap Return 2\n"
        "frame 2 mouse 120 340\n"
        "frame 2 mousedown 0\n"
        "frame 2 scroll -2 1\n"
        "frame 2 axis joystick1 0 0.75\n"
        "frame 2 button joystick1 3 down\n"
        "frame 3 mouseup 0\n"
        "frame 4 end\n";
    expect(write_text(script_path, script), "wrote valid replay input script");

    test_keycode_names();
    test_input_script_playback(script_path);
    test_joystick_names_publishing();
    test_axes_and_smoothing();
    test_locked_mouse();
    test_key_frame_transitions();
    test_touch_to_mouse();
    test_back_touch();

    // Direct Unity 2020 Input icalls: anyKey, anyKeyDown, ResetInputAxes, GetButton*, mousePresent,
    // compositionString, touchSupported, multiTouchEnabled, simulateMouseWithTouches.
    {
        using test::test_icall;
        auto any_key = test_icall<bool (*)()>("UnityEngine.Input::get_anyKey()");
        auto any_key_down = test_icall<bool (*)()>("UnityEngine.Input::get_anyKeyDown()");
        auto reset_axes = test_icall<void (*)()>("UnityEngine.Input::ResetInputAxes()");
        auto mouse_present = test_icall<bool (*)()>("UnityEngine.Input::get_mousePresent()");
        auto comp_str = test_icall<Il2CppString* (*)()>("UnityEngine.Input::get_compositionString()");
        auto get_btn = test_icall<bool (*)(Il2CppString*)>("UnityEngine.Input::GetButton(System.String)");
        auto get_btn_down = test_icall<bool (*)(Il2CppString*)>("UnityEngine.Input::GetButtonDown(System.String)");
        auto get_btn_up = test_icall<bool (*)(Il2CppString*)>("UnityEngine.Input::GetButtonUp(System.String)");
        auto touch_sup = test_icall<bool (*)()>("UnityEngine.Input::get_touchSupported()");
        auto get_mt = test_icall<bool (*)()>("UnityEngine.Input::get_multiTouchEnabled()");
        auto set_mt = test_icall<void (*)(bool)>("UnityEngine.Input::set_multiTouchEnabled(System.Boolean)");
        auto get_sim = test_icall<bool (*)()>("UnityEngine.Input::get_simulateMouseWithTouches()");
        auto set_sim = test_icall<void (*)(bool)>("UnityEngine.Input::set_simulateMouseWithTouches(System.Boolean)");
        if (any_key && any_key_down && reset_axes && mouse_present && comp_str && get_btn && get_btn_down &&
            get_btn_up && touch_sup && get_mt && set_mt && get_sim && set_sim) {
            auto prev_len = il2cpp::il2cpp_string_length;
            auto prev_chars = il2cpp::il2cpp_string_chars;
            auto prev_new = il2cpp::il2cpp_string_new;
            il2cpp::il2cpp_string_length = [](Il2CppString* s) { return int32_t(s->text.size()); };
            il2cpp::il2cpp_string_chars = [](Il2CppString* s) {
                return reinterpret_cast<Il2CppChar*>(s->text.data());
            };
            il2cpp::il2cpp_string_new = [](const char* s) {
                static Il2CppString result;
                result.text = managed::utf8_to_utf16(s ? s : "");
                return &result;
            };
            input::release_all();
            input::begin_frame(100, 0.05f);
            expect(!any_key() && !any_key_down(), "get_anyKey / get_anyKeyDown false when idle");
            input::key_event(input::keycode_from_enum_name("D"), true);
            input::begin_frame(101, 0.05f);
            Il2CppString horiz{u"Horizontal"};
            expect(any_key() && any_key_down(), "get_anyKey / get_anyKeyDown true on key press");
            expect(get_btn(&horiz) && get_btn_down(&horiz) && !get_btn_up(&horiz),
                   "direct GetButton / GetButtonDown match axis button press");
            expect(std::fabs(input::get_axis("Horizontal", false)) > 0.01f, "Horizontal axis moved before reset");
            input::key_event(input::keycode_from_enum_name("D"), false);
            input::begin_frame(102, 0.05f);
            expect(!get_btn(&horiz) && !get_btn_down(&horiz) && get_btn_up(&horiz),
                   "direct GetButtonUp matches axis button release");
            input::key_event(input::keycode_from_enum_name("D"), true);
            input::begin_frame(103, 0.05f);
            reset_axes();
            expect_eq(input::get_axis("Horizontal", false), 0.0f, "ResetInputAxes zeros smoothed axis");
            expect(!any_key() && !any_key_down(), "ResetInputAxes clears anyKey / anyKeyDown");

            input::mouse_present(false);
            expect(!mouse_present(), "get_mousePresent reflects false");
            input::mouse_present(true);
            expect(mouse_present(), "get_mousePresent reflects true");
            Il2CppString* cs = comp_str();
            expect(cs && cs->text.empty(), "get_compositionString returns empty string");
            input::set_touch_supported(true);
            expect(touch_sup(), "get_touchSupported reflects true");
            set_mt(false);
            expect(!get_mt(), "multiTouchEnabled round-trip false");
            set_mt(true);
            expect(get_mt(), "multiTouchEnabled round-trip true");
            set_sim(false);
            expect(!get_sim(), "simulateMouseWithTouches round-trip false");
            set_sim(true);
            expect(get_sim(), "simulateMouseWithTouches round-trip true");
            il2cpp::il2cpp_string_length = prev_len;
            il2cpp::il2cpp_string_chars = prev_chars;
            il2cpp::il2cpp_string_new = prev_new;
        }
    }

    const std::string backtouch_script_path = (tmp.path() / "backtouch.txt").string();
    const std::string backtouch_script =
        "frame 0 backtouch 0 down 0.25 0.75\n"
        "frame 1 backtouch 0 move 0.35 0.65\n"
        "frame 1 backtouch 1 down 0.8 0.2\n"
        "frame 2 backtouch 0 up\n"
        "frame 3 backtouch 1 up 0.85 0.25\n"
        "frame 4 backtouch 2 down 0.5 0.5\n"
        "frame 5 focus 0\n"
        "frame 6 focus 1\n"
        "frame 6 backtouch 3 down 0.1 0.9\n"
        "frame 7 end\n";
    expect(write_text(backtouch_script_path, backtouch_script), "wrote backtouch replay input script");
    const char* bt_argv[4] = {argv[0], "--check-backtouch-script", backtouch_script_path.c_str(), nullptr};
    expect_eq(spawn_wait(argv[0], bt_argv), intptr_t(0), "backtouch input script playback subprocess");

    const std::string focus_order_script_path = (tmp.path() / "focus_order.txt").string();
    const std::string focus_order_script =
        "frame 0 down Space\n"
        "frame 0 backtouch 0 down 0.5 0.5\n"
        "frame 0 focus 0\n"
        "frame 1 focus 1\n"
        "frame 1 mouse 45 67\n"
        "frame 1 down A\n"
        "frame 2 down Return\n"
        "frame 2 end\n";
    expect(write_text(focus_order_script_path, focus_order_script), "wrote focus-order replay input script");
    const char* fo_argv[4] = {argv[0], "--check-focus-order-script", focus_order_script_path.c_str(), nullptr};
    expect_eq(spawn_wait(argv[0], fo_argv), intptr_t(0), "same-frame focus 0 / end Win32 ordering subprocess");

    test_malformed_scripts(argv[0], tmp);

    return radical::test::summary("input");
}
