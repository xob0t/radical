// UnityEngine.Input (InputLegacyModule): the icalls this binary has, over runtime/input.
//
// Unity 6 passes names two ways: `_Injected(ManagedSpanWrapper&)` with UTF-16 strings, and
// `__Unmanaged(byte*, int)` with UTF-8 bytes. Unity throws ArgumentException for an unknown key
// or axis name; here it is logged once per name and reads as not pressed / 0.
#include <cstring>
#include <set>
#include <string>

#include "core/log.h"
#include "input/input.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

struct Vector2 {
    float x, y;
};
struct Vector3 {
    float x, y, z;
};

std::string utf8(const uint8_t* bytes, int32_t len) {
    return bytes && len > 0 ? std::string(reinterpret_cast<const char*>(bytes), size_t(len)) : std::string();
}

void warn_once(const char* what, const std::string& name) {
    static std::set<std::string> seen;
    if (seen.insert(std::string(what) + name).second)
        RWARN("input", "%s '%s' is unknown (Unity throws ArgumentException): reads as 0", what, name.c_str());
}

bool key_by_name(const std::string& name, int which) {
    int code = input::keycode_from_key_name(name);
    if (!code) {
        warn_once("key name", name);
        return false;
    }
    return which == 0 ? input::get_key(code) : which == 1 ? input::get_key_down(code) : input::get_key_up(code);
}

float axis(const std::string& name, bool raw) {
    bool found = false;
    float v = input::get_axis(name, raw, &found);
    if (!found) warn_once("Input axis", name);
    return v;
}

bool button(const std::string& name, int which) {
    bool found = false;
    bool v = input::get_button(name, which, &found);
    if (!found) warn_once("Input button", name);
    return v;
}

Il2CppClass* string_class() {
    static Il2CppClass* k = managed::find_class("System", "String");
    return k;
}

}  // namespace

// --- keys --------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Input::GetKeyInt(UnityEngine.KeyCode)", bool, input_get_key_int, (int32_t key)) {
    return input::get_key(key);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_key_string, (ManagedSpanWrapper* name)) {
    return key_by_name(managed::to_utf8(name), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyString__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_key_string_u8, (const uint8_t* name, int32_t len)) {
    return key_by_name(utf8(name, len), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyDownString__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_key_down_string_u8, (const uint8_t* name, int32_t len)) {
    return key_by_name(utf8(name, len), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetKeyUpString__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_key_up_string_u8, (const uint8_t* name, int32_t len)) {
    return key_by_name(utf8(name, len), 2);
}

// --- axes and buttons ----------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxis__Unmanaged(System.Byte*,System.Int32)", float,
              input_get_axis_u8, (const uint8_t* name, int32_t len)) {
    return axis(utf8(name, len), false);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw__Unmanaged(System.Byte*,System.Int32)", float,
              input_get_axis_raw_u8, (const uint8_t* name, int32_t len)) {
    return axis(utf8(name, len), true);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              float, input_get_axis_raw, (ManagedSpanWrapper* name)) {
    return axis(managed::to_utf8(name), true);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButton__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_button_u8, (const uint8_t* name, int32_t len)) {
    return button(utf8(name, len), 0);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonDown__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_button_down_u8, (const uint8_t* name, int32_t len)) {
    return button(utf8(name, len), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonDown_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, input_get_button_down, (ManagedSpanWrapper* name)) {
    return button(managed::to_utf8(name), 1);
}

RADICAL_ICALL("UnityEngine.Internal.InputUnsafeUtility::GetButtonUp__Unmanaged(System.Byte*,System.Int32)", bool,
              input_get_button_up_u8, (const uint8_t* name, int32_t len)) {
    return button(utf8(name, len), 2);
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

RADICAL_ICALL("UnityEngine.Input::GetTouchSupportedInternal()", bool, input_get_touch_supported, ()) { return false; }

RADICAL_ICALL("UnityEngine.Input::get_touchCount()", int32_t, input_get_touch_count, ()) { return 0; }

RADICAL_ICALL("UnityEngine.Input::GetTouch_Injected(System.Int32,UnityEngine.Touch&)", void, input_get_touch,
              (int32_t index, void* ret)) {
    // No touches: Unity throws for any index; the struct (Touch, 68 bytes) is left zeroed.
    std::memset(ret, 0, 68);
}

RADICAL_ICALL("UnityEngine.Input::GetLastPenContactEvent_Injected(UnityEngine.PenData&)", void, input_get_pen,
              (void* ret)) {
    std::memset(ret, 0, 40);  // PenData (position, tilt, status, twist, pressure, contact type, deltaPos): no pen
}

RADICAL_ICALL("UnityEngine.Input::get_compositionString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              input_get_composition_string, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "");
}
