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
static_assert(sizeof(Resolution) == 16, "UnityEngine.Resolution");

Resolution to_unity(const screen::Resolution& r) { return {r.width, r.height, {r.numerator, r.denominator}}; }

}  // namespace

RADICAL_ICALL("UnityEngine.Screen::get_width()", int32_t, screen_get_width, ()) { return state.screen_width; }

RADICAL_ICALL("UnityEngine.Screen::get_height()", int32_t, screen_get_height, ()) { return state.screen_height; }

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
              screen_get_current_resolution, (Resolution* ret)) {
    *ret = to_unity(screen::current_resolution());
}

RADICAL_ICALL("UnityEngine.Screen::SetResolution_Injected(System.Int32,System.Int32,UnityEngine.FullScreenMode,UnityEngine.RefreshRate&)",
              void, screen_set_resolution, (int32_t width, int32_t height, int32_t mode, const RefreshRate* rate)) {
    screen::set_resolution(width, height, mode, rate ? rate->numerator : 0, rate ? rate->denominator : 1);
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
