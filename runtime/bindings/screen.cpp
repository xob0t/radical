// UnityEngine.Screen and UnityEngine.Cursor, over player/screen.
#include "bindings/marshal.h"
#include "core/log.h"
#include "player/player.h"
#include "player/screen.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::BlittableArrayWrapper;
using player::state;

namespace {

struct RefreshRate {
    uint32_t numerator, denominator;
};
struct Resolution {
    int32_t width, height;
    RefreshRate refresh;
};
struct ResolutionLegacy {
    int32_t width, height, refresh_rate;
};
static_assert(sizeof(Resolution) == 16, "UnityEngine.Resolution");
static_assert(sizeof(ResolutionLegacy) == 12, "Unity 2020 UnityEngine.Resolution");

Resolution to_unity(const screen::Resolution& r) { return {r.width, r.height, {r.numerator, r.denominator}}; }

ResolutionLegacy to_unity_legacy(const screen::Resolution& r) {
    const uint32_t hz = r.denominator ? (r.numerator + r.denominator / 2) / r.denominator : r.numerator;
    return {r.width, r.height, int32_t(hz)};
}

bool resolution_is_modern(Il2CppClass* k, bool default_modern) {
    if (!k || !il2cpp::il2cpp_class_value_size) return default_modern;
    const int32_t sz = il2cpp::il2cpp_class_value_size(k, nullptr);
    if (sz == int32_t(sizeof(Resolution))) return true;
    if (sz == int32_t(sizeof(ResolutionLegacy))) return false;
    return default_modern;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Screen::get_width()", int32_t, screen_get_width, ()) { return state.screen_width; }

RADICAL_ICALL("UnityEngine.Screen::get_height()", int32_t, screen_get_height, ()) { return state.screen_height; }

RADICAL_ICALL("UnityEngine.Screen::get_dpi()", float, screen_get_dpi, ()) { return 96.0f; }

namespace {
int32_t g_screen_orientation = 3;  // ScreenOrientation.LandscapeLeft
}  // namespace

RADICAL_ICALL("UnityEngine.Screen::GetScreenOrientation()", int32_t, screen_get_orientation, ()) {
    return g_screen_orientation;
}

RADICAL_ICALL("UnityEngine.Screen::RequestOrientation(UnityEngine.ScreenOrientation)", void, screen_request_orientation,
              (int32_t orient)) {
    if (orient >= 1 && orient <= 4) g_screen_orientation = orient;
}

RADICAL_ICALL("UnityEngine.Screen::get_fullScreen()", bool, screen_get_full_screen, ()) { return screen::full_screen(); }

RADICAL_ICALL("UnityEngine.Screen::set_fullScreen(System.Boolean)", void, screen_set_full_screen, (bool value)) {
    screen::set_full_screen(value);
}

RADICAL_ICALL("UnityEngine.Screen::get_fullScreenMode()", int32_t, screen_get_full_screen_mode, ()) {
    return screen::full_screen_mode();
}

RADICAL_ICALL("UnityEngine.Screen::set_fullScreenMode(UnityEngine.FullScreenMode)", void, screen_set_full_screen_mode,
              (int32_t mode)) {
    screen::set_full_screen_mode(mode);
}

RADICAL_ICALL("UnityEngine.Screen::get_currentResolution_Injected(UnityEngine.Resolution&)", void,
              screen_get_current_resolution, (void* ret)) {
    if (!ret) return;
    Il2CppClass* k = managed::find_class("UnityEngine", "Resolution");
    if (resolution_is_modern(k, true)) {
        const Resolution v = to_unity(screen::current_resolution());
        std::memcpy(ret, &v, sizeof v);
    } else {
        const ResolutionLegacy v = to_unity_legacy(screen::current_resolution());
        std::memcpy(ret, &v, sizeof v);
    }
}

RADICAL_ICALL("UnityEngine.Screen::SetResolution_Injected(System.Int32,System.Int32,UnityEngine.FullScreenMode,UnityEngine.RefreshRate&)",
              void, screen_set_resolution, (int32_t width, int32_t height, int32_t mode, const RefreshRate* rate)) {
    screen::set_resolution(width, height, mode, rate ? rate->numerator : 0, rate ? rate->denominator : 1);
}

RADICAL_ICALL("UnityEngine.Screen::SetResolution(System.Int32,System.Int32,UnityEngine.FullScreenMode,System.Int32)",
              void, screen_set_resolution_direct,
              (int32_t width, int32_t height, int32_t mode, int32_t preferred_refresh_rate)) {
    const uint32_t hz = preferred_refresh_rate > 0 ? uint32_t(preferred_refresh_rate) : 0u;
    screen::set_resolution(width, height, mode, hz, 1u);
}

RADICAL_ICALL("UnityEngine.Screen::get_resolutions_Injected(UnityEngine.Bindings.BlittableArrayWrapper&)", void,
              screen_get_resolutions, (BlittableArrayWrapper* ret)) {
    // Copied by the managed side right after the call (Span<Resolution>(data, size).ToArray()).
    static std::vector<Resolution> modes;
    modes.clear();
    for (const screen::Resolution& r : screen::resolutions()) modes.push_back(to_unity(r));
    ret->data = modes.empty() ? nullptr : modes.data();
    ret->size = int32_t(modes.size());
    ret->update_flags =
        modes.empty() ? bindings::BlittableUpdateFlags::kDataIsEmpty : bindings::BlittableUpdateFlags::kDataIsNativePointer;
}

RADICAL_ICALL("UnityEngine.Screen::get_resolutions()", Il2CppArray*, screen_get_resolutions_direct, ()) {
    Il2CppClass* k = managed::find_class("UnityEngine", "Resolution");
    if (!k) return nullptr;
    const auto& src = screen::resolutions();
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, src.size());
    if (!arr || src.empty()) return arr;
    if (resolution_is_modern(k, false)) {
        auto* dst = static_cast<Resolution*>(managed::array_data(arr));
        for (size_t i = 0; i < src.size(); i++) dst[i] = to_unity(src[i]);
    } else {
        auto* dst = static_cast<ResolutionLegacy*>(managed::array_data(arr));
        for (size_t i = 0; i < src.size(); i++) dst[i] = to_unity_legacy(src[i]);
    }
    return arr;
}

// --- Cursor ------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Cursor::set_visible(System.Boolean)", void, cursor_set_visible, (bool value)) {
    screen::set_cursor_visible(value);
}

RADICAL_ICALL("UnityEngine.Cursor::get_visible()", bool, cursor_get_visible, ()) { return screen::cursor_visible(); }

RADICAL_ICALL("UnityEngine.Cursor::get_lockState()", int32_t, cursor_get_lock_state, ()) {
    return screen::cursor_lock_state();
}

RADICAL_ICALL("UnityEngine.Cursor::set_lockState(UnityEngine.CursorLockMode)", void, cursor_set_lock_state, (int32_t mode)) {
    screen::set_cursor_lock_state(mode);
}

// --- Display -----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Display::GetRenderingExtImpl(System.IntPtr,System.Int32&,System.Int32&)", void,
              display_get_rendering_ext, (intptr_t native_display, int32_t* w, int32_t* h)) {
    if (w) *w = state.screen_width;
    if (h) *h = state.screen_height;
}

RADICAL_ICALL("UnityEngine.Display::GetSystemExtImpl(System.IntPtr,System.Int32&,System.Int32&)", void,
              display_get_system_ext, (intptr_t native_display, int32_t* w, int32_t* h)) {
    if (w) *w = state.screen_width;
    if (h) *h = state.screen_height;
}

// Display.RelativeMouseAt: Radical has one display, which is Unity's "not supported" case: the
// result is Vector3.zero, and uGUI (MultipleDisplayUtilities) then uses the pointer position as is.
RADICAL_ICALL("UnityEngine.Display::RelativeMouseAtImpl(System.Int32,System.Int32,System.Int32&,System.Int32&)", int32_t,
              display_relative_mouse_at, (int32_t x, int32_t y, int32_t* rx, int32_t* ry)) {
    if (rx) *rx = 0;
    if (ry) *ry = 0;
    return 0;
}

RADICAL_ICALL("UnityEngineInternal.DisplayInternal::PrimaryDisplayIndex()", int32_t, display_primary_index, ()) {
    return 0;
}

// --- ScreenCapture ---------------------------------------------------------------------------------

// The back buffer at the end of the frame as a PNG (a relative path is the working directory's). superSize and the
// stereo mode are ignored: the shot is the back buffer's own size.
RADICAL_ICALL("UnityEngine.ScreenCapture::CaptureScreenshot_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,UnityEngine.ScreenCapture/StereoScreenCaptureMode)",
              void, screen_capture_screenshot, (managed::ManagedSpanWrapper* filename, int32_t /*super_size*/, int32_t /*stereo*/)) {
    std::string path = managed::to_utf8(filename);
    if (!path.empty()) render::request_screenshot(path);
}

RADICAL_ICALL("UnityEngine.ScreenCapture::CaptureScreenshot(System.String,System.Int32,UnityEngine.ScreenCapture/StereoScreenCaptureMode)",
              void, screen_capture_screenshot_direct,
              (Il2CppString* filename, int32_t /*super_size*/, int32_t /*stereo*/)) {
    std::string path = managed::to_utf8(filename);
    if (!path.empty()) render::request_screenshot(path);
}

// --- ScalableBufferManager -----------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.ScalableBufferManager::get_widthScaleFactor()", float,
              scalable_buffer_manager_width_scale, ()) {
    return 1.0f;
}

RADICAL_ICALL("UnityEngine.ScalableBufferManager::get_heightScaleFactor()", float,
              scalable_buffer_manager_height_scale, ()) {
    return 1.0f;
}

RADICAL_ICALL("UnityEngine.ScalableBufferManager::ResizeBuffers(System.Single,System.Single)", void,
              scalable_buffer_manager_resize_buffers, (float /*width_scale*/, float /*height_scale*/)) {}

// --- XRSettings (no XR device) -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_enabled()", bool, xr_settings_get_enabled, ()) { return false; }

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_isDeviceActive()", bool, xr_settings_get_is_device_active, ()) {
    return false;
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_eyeTextureWidth()", int32_t, xr_settings_get_eye_width, ()) { return 0; }

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_eyeTextureHeight()", int32_t, xr_settings_get_eye_height, ()) {
    return 0;
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_eyeTextureResolutionScale()", float, xr_settings_get_eye_res_scale, ()) {
    return 1.0f;
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::set_eyeTextureResolutionScale(System.Single)", void,
              xr_settings_set_eye_res_scale, (float /*scale*/)) {}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_renderViewportScaleInternal()", float,
              xr_settings_get_render_viewport_scale, ()) {
    return 1.0f;
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_stereoRenderingMode()", int32_t, xr_settings_get_stereo_mode, ()) {
    return 0;  // StereoRenderingMode.MultiPass
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_loadedDeviceName()", Il2CppString*, xr_settings_get_loaded_device, ()) {
    return il2cpp::il2cpp_string_new("");
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_supportedDevices()", Il2CppArray*, xr_settings_get_supported_devices, ()) {
    return bindings::string_array({});
}

RADICAL_ICALL("UnityEngine.XR.XRSettings::get_eyeTextureDesc_Injected(UnityEngine.RenderTextureDescriptor&)", void,
              xr_settings_get_eye_texture_desc, (void* ret)) {
    if (!ret) return;
    Il2CppClass* k = managed::find_class("UnityEngine", "RenderTextureDescriptor");
    const int32_t sz = (k && il2cpp::il2cpp_class_value_size) ? il2cpp::il2cpp_class_value_size(k, nullptr) : 52;
    if (sz > 0) std::memset(ret, 0, size_t(sz));
}
