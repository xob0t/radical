// UnityEngine.Input (InputLegacyModule): the icalls this binary has, over runtime/input.
//
// Unity 2020 passes managed strings directly. Unity 6 passes names two ways:
// `_Injected(ManagedSpanWrapper&)` with UTF-16 strings, and
// `__Unmanaged(byte*, int)` with UTF-8 bytes. Unity throws ArgumentException for an unknown key
// or axis name; here it is logged once per name and reads as not pressed / 0.
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <string_view>

#include "bindings/marshal.h"
#include "core/log.h"
#include "input/input.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using bindings::string_class;
using managed::ManagedSpanWrapper;

namespace {

std::string_view utf8_view(const uint8_t* bytes, int32_t len) {
    return bytes && len > 0 ? std::string_view(reinterpret_cast<const char*>(bytes), size_t(len)) : std::string_view();
}

std::string_view utf16_to_view(const uint16_t* u16, int32_t length, char (&buf)[128], std::string& spill) {
    if (!u16 || length <= 0) return std::string_view();
    if (size_t(length) <= sizeof buf) {
        bool ascii = true;
        for (int32_t i = 0; i < length; i++) {
            if (u16[i] >= 0x80u) {
                ascii = false;
                break;
            }
            buf[i] = char(u16[i]);
        }
        if (ascii) return std::string_view(buf, size_t(length));
    }
    ManagedSpanWrapper span{const_cast<uint16_t*>(u16), length};
    spill = managed::to_utf8(&span);
    return spill;
}

std::string_view span_to_view(const ManagedSpanWrapper* s, char (&buf)[128], std::string& spill) {
    if (!s || !s->begin || s->length <= 0) return std::string_view();
    return utf16_to_view(static_cast<const uint16_t*>(s->begin), s->length, buf, spill);
}

std::string_view il2cpp_string_to_view(Il2CppString* s, char (&buf)[128], std::string& spill) {
    if (!s) return std::string_view();
    return utf16_to_view(il2cpp::il2cpp_string_chars(s), il2cpp::il2cpp_string_length(s), buf, spill);
}

void warn_once(const char* what, std::string_view name) {
    std::string n(name);
    const std::string key = std::string(what) + n;
    RWARN_ONCE_KEY("input", key.c_str(), "%s '%s' is unknown (Unity throws ArgumentException): reads as 0", what,
                   n.c_str());
}

bool key_by_name(std::string_view name, int which) {
    int code = input::keycode_from_key_name(name);
    if (!code) {
        warn_once("key name", name);
        return false;
    }
    return which == 0 ? input::get_key(code) : which == 1 ? input::get_key_down(code) : input::get_key_up(code);
}

float axis(std::string_view name, bool raw) {
    bool found = false;
    float v = input::get_axis(name, raw, &found);
    if (!found) warn_once("Input axis", name);
    return v;
}

bool button(std::string_view name, int which) {
    bool found = false;
    bool v = input::get_button(name, which, &found);
    if (!found) warn_once("Input button", name);
    return v;
}

}  // namespace

// --- keys --------------------------------------------------------------------------------

namespace {

// RADICAL_INPUT_TRACE=1: logs the first query of each key and every frame a queried key reads
// true, to see which keys a game reads and what it was told.
void trace_key(const char* api, int code, bool result) {
    static const bool on = [] {
        const char* e = std::getenv("RADICAL_INPUT_TRACE");
        return e && *e && *e != '0';
    }();
    if (!on) return;
    // RADICAL_INPUT_TRACE=<KeyCode number above 1>: also every query of that key.
    static const int every = std::atoi(std::getenv("RADICAL_INPUT_TRACE"));
    if (every > 1 && code == every)
        RLOG("input-trace", "%s %s = %d [%s]", api, input::keycode_name(code).c_str(), int(result),
             icalls::current_phase().c_str());
    static std::string last_true;  // key and frame of the last "true" line, to log once a frame
    std::string key = std::string(api) + " " + input::keycode_name(code);
    const std::string phase = icalls::current_phase();
    RLOG_ONCE_KEY("input-trace", key.c_str(), "first query: %s [%s]", key.c_str(), phase.c_str());
    if (result) {
        std::string tag = key + "@" + phase.substr(0, phase.find(' ', 6));  // "frame N"
        if (tag != last_true) RLOG("input-trace", "%s -> true [%s]", key.c_str(), phase.c_str());
        last_true = tag;
    }
}

}  // namespace

RADICAL_ICALL("UnityEngine.Input::GetKeyInt(UnityEngine.KeyCode)", bool, input_get_key_int, (int32_t key)) {
    bool v = input::get_key(key);
    trace_key("GetKey", key, v);
    return v;
}

RADICAL_ICALL("UnityEngine.Input::GetKeyDownInt(UnityEngine.KeyCode)", bool, input_get_key_down_int, (int32_t key)) {
    bool v = input::get_key_down(key);
    trace_key("GetKeyDown", key, v);
    return v;
}

RADICAL_ICALL("UnityEngine.Input::GetKeyUpInt(UnityEngine.KeyCode)", bool, input_get_key_up_int, (int32_t key)) {
    bool v = input::get_key_up(key);
    trace_key("GetKeyUp", key, v);
    return v;
}

RADICAL_ICALL("UnityEngine.Input::GetKeyString(System.String)", bool, input_get_key_string_direct, (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return key_by_name(il2cpp_string_to_view(name, buf, spill), 0);
}

RADICAL_ICALL("UnityEngine.Input::GetKeyDownString(System.String)", bool, input_get_key_down_string_direct,
              (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return key_by_name(il2cpp_string_to_view(name, buf, spill), 1);
}

RADICAL_ICALL("UnityEngine.Input::GetKeyUpString(System.String)", bool, input_get_key_up_string_direct,
              (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return key_by_name(il2cpp_string_to_view(name, buf, spill), 2);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_key_string, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return key_by_name(span_to_view(name, buf, spill), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyString__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_key_string_u8, (const uint8_t* name, int32_t len)) {
    return key_by_name(utf8_view(name, len), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyDownString__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_key_down_string_u8, (const uint8_t* name, int32_t len)) {
    return key_by_name(utf8_view(name, len), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyUpString__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_key_up_string_u8, (const uint8_t* name, int32_t len)) {
    return key_by_name(utf8_view(name, len), 2);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyDownString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_key_down_string, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return key_by_name(span_to_view(name, buf, spill), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyUpString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_key_up_string, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return key_by_name(span_to_view(name, buf, spill), 2);
}

RADICAL_ICALL("UnityEngine.Input::get_inputString()", Il2CppString*, input_get_string_direct, ()) {
    const auto& text = input::input_string();
    return il2cpp::il2cpp_string_new_utf16(reinterpret_cast<const Il2CppChar*>(text.data()), int32_t(text.size()));
}

RADICAL_ICALL("UnityEngine.Input::get_inputString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              input_get_string_injected, (ManagedSpanWrapper* ret)) {
    const auto& text = input::input_string();
    managed::set_out_string(
        ret, managed::utf16_to_utf8(reinterpret_cast<const Il2CppChar*>(text.data()), int32_t(text.size())));
}

RADICAL_ICALL("UnityEngine.Input::get_anyKey()", bool, input_get_any_key, ()) { return input::any_key(); }

RADICAL_ICALL("UnityEngine.Input::get_anyKeyDown()", bool, input_get_any_key_down, ()) {
    return input::any_key_down();
}

RADICAL_ICALL("UnityEngine.Input::ResetInputAxes()", void, input_reset_input_axes, ()) { input::reset_input_axes(); }

// --- axes and buttons ----------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Input::GetAxis(System.String)", float, input_get_axis_direct, (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return axis(il2cpp_string_to_view(name, buf, spill), false);
}

RADICAL_ICALL("UnityEngine.Input::GetAxisRaw(System.String)", float, input_get_axis_raw_direct, (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return axis(il2cpp_string_to_view(name, buf, spill), true);
}

RADICAL_ICALL("UnityEngine.Input::GetButton(System.String)", bool, input_get_button_direct, (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return button(il2cpp_string_to_view(name, buf, spill), 0);
}

RADICAL_ICALL("UnityEngine.Input::GetButtonDown(System.String)", bool, input_get_button_down_direct,
              (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return button(il2cpp_string_to_view(name, buf, spill), 1);
}

RADICAL_ICALL("UnityEngine.Input::GetButtonUp(System.String)", bool, input_get_button_up_direct, (Il2CppString* name)) {
    char buf[128];
    std::string spill;
    return button(il2cpp_string_to_view(name, buf, spill), 2);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxis__Unmanaged(System.Byte*,System.Int32)", float,
              input_get_axis_u8, (const uint8_t* name, int32_t len)) {
    return axis(utf8_view(name, len), false);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw__Unmanaged(System.Byte*,System.Int32)", float,
              input_get_axis_raw_u8, (const uint8_t* name, int32_t len)) {
    return axis(utf8_view(name, len), true);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              float, input_get_axis_raw, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return axis(span_to_view(name, buf, spill), true);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButton__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_button_u8, (const uint8_t* name, int32_t len)) {
    return button(utf8_view(name, len), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonDown__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_button_down_u8, (const uint8_t* name, int32_t len)) {
    return button(utf8_view(name, len), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonDown_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_button_down, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return button(span_to_view(name, buf, spill), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonUp__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_button_up_u8, (const uint8_t* name, int32_t len)) {
    return button(utf8_view(name, len), 2);
}

// The _Injected forms are what Mono builds call (the __Unmanaged ones IL2CPP's); every name has both.
RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxis_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              float, input_get_axis, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return axis(span_to_view(name, buf, spill), false);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButton_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_button, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return button(span_to_view(name, buf, spill), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonUp_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_button_up, (ManagedSpanWrapper* name)) {
    char buf[128];
    std::string spill;
    return button(span_to_view(name, buf, spill), 2);
}

// --- mouse -------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Input::GetMouseButton(System.Int32)", bool, input_get_mouse_button, (int32_t b)) {
    return input::get_mouse_button(b);
}

RADICAL_ICALL("UnityEngine.Input::GetMouseButtonDown(System.Int32)", bool, input_get_mouse_button_down, (int32_t b)) {
    return input::get_mouse_button_down(b);
}

RADICAL_ICALL("UnityEngine.Input::GetMouseButtonUp(System.Int32)", bool, input_get_mouse_button_up, (int32_t b)) {
    return input::get_mouse_button_up(b);
}

RADICAL_ICALL("UnityEngine.Input::GetMousePresentInternal()", bool, input_get_mouse_present, ()) {
    return input::mouse_present();
}

RADICAL_ICALL("UnityEngine.Input::get_mousePresent()", bool, input_get_mouse_present_direct, ()) {
    return input::mouse_present();
}

RADICAL_ICALL("UnityEngine.Input::get_mousePosition_Injected(UnityEngine.Vector3&)", void, input_get_mouse_position,
              (Vector3* ret)) {
    float x, y;
    input::get_mouse_position(x, y);
    *ret = {x, y, 0};
}

RADICAL_ICALL("UnityEngine.Input::get_mouseScrollDelta_Injected(UnityEngine.Vector2&)", void, input_get_mouse_scroll,
              (Vector2* ret)) {
    float x, y;
    input::mouse_scroll_delta(x, y);
    *ret = {x, y};
}

// --- joysticks, touch, IME -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Input::GetJoystickNames()", Il2CppArray*, input_get_joystick_names, ()) {
    std::vector<std::string> names = input::joystick_names();
    Il2CppArray* a = il2cpp::il2cpp_array_new(string_class(), names.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(a));
    for (size_t i = 0; i < names.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(a), &slots[i],
                           reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new(names[i].c_str())));
    return a;
}

RADICAL_ICALL("UnityEngine.Input::CheckDisabled()", bool, input_check_disabled, ()) {
    return false;  // the legacy Input manager is on (activeInputHandler: old or both)
}

RADICAL_ICALL("UnityEngine.Input::GetTouchSupportedInternal()", bool, input_get_touch_supported, ()) {
    return input::touch_supported();
}

RADICAL_ICALL("UnityEngine.Input::get_touchSupported()", bool, input_get_touch_supported_direct, ()) {
    return input::touch_supported();
}

RADICAL_ICALL("UnityEngine.Input::get_multiTouchEnabled()", bool, input_get_multi_touch_enabled, ()) {
    return input::multi_touch_enabled();
}

RADICAL_ICALL("UnityEngine.Input::set_multiTouchEnabled(System.Boolean)", void, input_set_multi_touch_enabled,
              (bool value)) {
    input::set_multi_touch_enabled(value);
}

RADICAL_ICALL("UnityEngine.Input::get_simulateMouseWithTouches()", bool, input_get_simulate_mouse_with_touches, ()) {
    return input::simulate_mouse_with_touches();
}

RADICAL_ICALL("UnityEngine.Input::set_simulateMouseWithTouches(System.Boolean)", void,
              input_set_simulate_mouse_with_touches, (bool value)) {
    input::set_simulate_mouse_with_touches(value);
}

RADICAL_ICALL("UnityEngine.Input::get_touchCount()", int32_t, input_get_touch_count, ()) { return input::touch_count(); }

RADICAL_ICALL("UnityEngine.Input::GetTouch_Injected(System.Int32,UnityEngine.Touch&)", void, input_get_touch,
              (int32_t index, void* ret)) {
    // UnityEngine.Touch, 68 bytes: m_FingerId, m_Position, m_RawPosition, m_PositionDelta,
    // m_TimeDelta, m_TapCount, m_Phase, m_Type, m_Pressure, m_maximumPossiblePressure,
    // m_Radius, m_RadiusVariance, m_AltitudeAngle, m_AzimuthAngle.
    struct UnityTouch {
        int32_t finger_id;
        Vector2 position, raw_position, delta;
        float time_delta;
        int32_t tap_count, phase, type;
        float pressure, max_pressure, radius, radius_variance, altitude, azimuth;
    };
    static_assert(sizeof(UnityTouch) == 68, "UnityEngine.Touch is 68 bytes");
    UnityTouch u;
    std::memset(&u, 0, sizeof u);
    input::Touch t;
    if (!input::get_touch(index, t)) {
        // Unity throws ArgumentException ("Index out of bounds."); here it reads as zeros.
        RWARN_ONCE("input", "Input.GetTouch(%d) with %d touches: index out of bounds", index, input::touch_count());
        std::memcpy(ret, &u, sizeof u);
        return;
    }
    u.finger_id = t.finger_id;
    u.position = {t.x, t.y};
    u.raw_position = {t.raw_x, t.raw_y};
    u.delta = {t.dx, t.dy};
    u.time_delta = t.dt;
    u.tap_count = t.tap_count;
    u.phase = int32_t(t.phase);
    u.type = 0;  // TouchType.Direct
    u.pressure = 1;  // no pressure sensing: Unity reports 1
    u.max_pressure = 1;
    u.altitude = 1.5707964f;  // perpendicular, as Unity reports for touch screens
    std::memcpy(ret, &u, sizeof u);
}

RADICAL_ICALL("UnityEngine.Input::GetLastPenContactEvent_Injected(UnityEngine.PenData&)", void, input_get_pen,
              (void* ret)) {
    std::memset(ret, 0, 40);  // PenData (position, tilt, status, twist, pressure, contact type, deltaPos): no pen
}

RADICAL_ICALL("UnityEngine.Input::get_compositionString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              input_get_composition_string, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "");
}

RADICAL_ICALL("UnityEngine.Input::get_compositionString()", Il2CppString*, input_get_composition_string_direct, ()) {
    return il2cpp::il2cpp_string_new("");
}

namespace {
int32_t g_ime_composition_mode = 0;  // IMECompositionMode.Auto
Vector2 g_composition_cursor_pos{0.0f, 0.0f};
}  // namespace

RADICAL_ICALL("UnityEngine.Input::get_imeCompositionMode()", int32_t, input_get_ime_composition_mode, ()) {
    return g_ime_composition_mode;
}

RADICAL_ICALL("UnityEngine.Input::set_imeCompositionMode(UnityEngine.IMECompositionMode)", void,
              input_set_ime_composition_mode, (int32_t mode)) {
    g_ime_composition_mode = mode;
}

RADICAL_ICALL("UnityEngine.Input::get_compositionCursorPos_Injected(UnityEngine.Vector2&)", void,
              input_get_composition_cursor_pos, (Vector2* ret)) {
    if (ret) *ret = g_composition_cursor_pos;
}

RADICAL_ICALL("UnityEngine.Input::set_compositionCursorPos_Injected(UnityEngine.Vector2&)", void,
              input_set_composition_cursor_pos, (const Vector2* value)) {
    if (value) g_composition_cursor_pos = *value;
}

RADICAL_ICALL("UnityEngine.Input::get_acceleration_Injected(UnityEngine.Vector3&)", void, input_get_acceleration,
              (Vector3* ret)) {
    if (ret) *ret = {0.0f, 0.0f, 0.0f};
}

RADICAL_ICALL("UnityEngine.Input::get_touchPressureSupported()", bool, input_get_touch_pressure_supported, ()) {
    return false;
}
