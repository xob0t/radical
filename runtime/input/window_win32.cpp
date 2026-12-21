// The PC's devices: the window's keyboard, mouse, focus and size messages (through the D3D11
// window's message hook), and XInput pads as Unity's legacy joysticks (xinput_win32.cpp).
//
// Keys map from virtual-key codes to Unity's KeyCode as Unity's Windows player does: left and
// right Shift, Control and Alt by scan code and the extended bit, numpad keys with Num Lock off
// as Keypad0..9 and KeypadPeriod, the extended Return as KeypadEnter.
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "gfx/device.h"
#include "input/devices.h"
#include "input/input.h"
#include "player/player.h"
#include "player/screen.h"

namespace radical::input {

void xinput_init();
void xinput_poll(int frame);

namespace {

int keycode_from_vk(WPARAM vk, LPARAM lp) {
    const bool ext = (lp >> 24) & 1;
    const UINT scan = (lp >> 16) & 0xFF;
    if (vk >= '0' && vk <= '9') return int(vk);
    if (vk >= 'A' && vk <= 'Z') return int(vk - 'A' + 'a');
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return 256 + int(vk - VK_NUMPAD0);
    if (vk >= VK_F1 && vk <= VK_F15) return 282 + int(vk - VK_F1);
    if (vk >= VK_F16 && vk <= VK_F24) return 670 + int(vk - VK_F16);
    if (!ext) {
        // The numpad's keys with Num Lock off.
        switch (vk) {
            case VK_INSERT: return 256;
            case VK_END: return 257;
            case VK_DOWN: return 258;
            case VK_NEXT: return 259;
            case VK_LEFT: return 260;
            case VK_CLEAR: return 261;
            case VK_RIGHT: return 262;
            case VK_HOME: return 263;
            case VK_UP: return 264;
            case VK_PRIOR: return 265;
            case VK_DELETE: return 266;
        }
    }
    switch (vk) {
        case VK_BACK: return 8;
        case VK_TAB: return 9;
        case VK_CLEAR: return 12;
        case VK_RETURN: return ext ? 271 : 13;
        case VK_PAUSE: return 19;
        case VK_ESCAPE: return 27;
        case VK_SPACE: return 32;
        case VK_DELETE: return 127;
        case VK_DECIMAL: return 266;
        case VK_DIVIDE: return 267;
        case VK_MULTIPLY: return 268;
        case VK_SUBTRACT: return 269;
        case VK_ADD: return 270;
        case VK_UP: return 273;
        case VK_DOWN: return 274;
        case VK_RIGHT: return 275;
        case VK_LEFT: return 276;
        case VK_INSERT: return 277;
        case VK_HOME: return 278;
        case VK_END: return 279;
        case VK_PRIOR: return 280;
        case VK_NEXT: return 281;
        case VK_NUMLOCK: return 300;
        case VK_CAPITAL: return 301;
        case VK_SCROLL: return 302;
        case VK_SHIFT: return scan == 0x36 ? 303 : 304;
        case VK_RSHIFT: return 303;
        case VK_LSHIFT: return 304;
        case VK_CONTROL: return ext ? 305 : 306;
        case VK_RCONTROL: return 305;
        case VK_LCONTROL: return 306;
        case VK_MENU: return ext ? 307 : 308;
        case VK_RMENU: return 307;
        case VK_LMENU: return 308;
        case VK_LWIN: return 311;
        case VK_RWIN: return 312;
        case VK_HELP: return 315;
        case VK_SNAPSHOT: return 316;
        case VK_APPS: return 319;
        case VK_OEM_1: return ';';
        case VK_OEM_PLUS: return '=';
        case VK_OEM_COMMA: return ',';
        case VK_OEM_MINUS: return '-';
        case VK_OEM_PERIOD: return '.';
        case VK_OEM_2: return '/';
        case VK_OEM_3: return '`';
        case VK_OEM_4: return '[';
        case VK_OEM_5: return '\\';
        case VK_OEM_6: return ']';
        case VK_OEM_7: return '\'';
    }
    return key::None;
}

bool g_clipped = false;
uint8_t g_captured_buttons = 0;
bool g_locked = false;

bool interactive(HWND hwnd) {
    return hwnd && screen::real_focus_matters() && !script_active() && screen::focused() &&
           GetFocus() == hwnd && GetForegroundWindow() == hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd);
}

bool register_mouse(HWND hwnd) {
    // Generic Desktop / Mouse. Foreground delivery only, retaining legacy buttons and wheel.
    RAWINPUTDEVICE mouse{0x01, 0x02, hwnd ? 0ul : RIDEV_REMOVE, hwnd};
    if (RegisterRawInputDevices(&mouse, 1, sizeof mouse)) return true;
    RWARN_ONCE("input", "RegisterRawInputDevices(mouse) failed: %lu", GetLastError());
    return false;
}

void release_cursor(HWND hwnd) {
    if (g_locked) {
        g_locked = false;
        register_mouse(nullptr);
        set_mouse_lock(false);
        if (interactive(hwnd) && screen::cursor_visible()) SetCursor(LoadCursor(nullptr, IDC_ARROW));
    }
    if (g_clipped) {
        ClipCursor(nullptr);
        g_clipped = false;
    }
}

void update_cursor(HWND hwnd) {
    const int mode = screen::cursor_lock_state();
    RECT r;
    if (!mode || !interactive(hwnd) || !GetClientRect(hwnd, &r) || IsRectEmpty(&r)) {
        release_cursor(hwnd);
        return;
    }
    MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
    if (mode == 1) {  // Locked: raw counts keep coming even at the edge of the desktop.
        if (!g_locked) {
            if (!register_mouse(hwnd)) {
                release_cursor(hwnd);
                return;
            }
            g_locked = true;
            SetCursor(nullptr);
        }
        set_mouse_lock(true, player::state.screen_width * 0.5f, player::state.screen_height * 0.5f);
        r.left += (r.right - r.left) / 2;
        r.top += (r.bottom - r.top) / 2;
        r.right = r.left + 1;
        r.bottom = r.top + 1;
    } else if (g_locked) {
        release_cursor(hwnd);  // Locked -> Confined: restore the whole client area.
    }
    if (ClipCursor(&r)) g_clipped = true;
    else release_cursor(hwnd);
}

void lose_focus(HWND hwnd) {
    release_cursor(hwnd);
    const bool had_capture = g_captured_buttons != 0;
    g_captured_buttons = 0;
    if (had_capture && GetCapture() == hwnd) ReleaseCapture();
    release_all();
}

void mouse_at(HWND hwnd, LPARAM lp) {
    // Ignore legacy motion (including the clip itself) while locked or waiting for focus.
    if (g_locked || screen::cursor_lock_state() == 1) return;
    RECT c;
    GetClientRect(hwnd, &c);
    int cw = std::max<int>(1, c.right - c.left), ch = std::max<int>(1, c.bottom - c.top);
    // Client pixels to Screen pixels (they differ while a resize is pending), y from the bottom.
    float sx = float(player::state.screen_width) / cw, sy = float(player::state.screen_height) / ch;
    float x = float(GET_X_LPARAM(lp)) * sx;
    float y = float(ch - GET_Y_LPARAM(lp)) * sy;
    mouse_move(x, y);
}

void mouse_button(HWND hwnd, int button, bool down) {
    key_event(key::Mouse0 + button, down);
    if (button < 0 || button >= 8) return;
    const uint8_t bit = uint8_t(1u << button);
    const uint8_t prev = g_captured_buttons;
    if (down) {
        g_captured_buttons |= bit;
        if (!prev) SetCapture(hwnd);
    } else {
        g_captured_buttons &= uint8_t(~bit);
        if (prev && !g_captured_buttons && GetCapture() == hwnd) ReleaseCapture();
    }
}

bool hook(void* window, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    HWND hwnd = static_cast<HWND>(window);
    *result = 0;
    switch (msg) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
            if (down && wp == VK_F4 && (lp & (1 << 29))) return false;  // Alt+F4 closes, as usual
            int code = keycode_from_vk(wp, lp);
            if (code) key_event(code, down);
            // Print Screen only sends key-up: give it a press too.
            if (!down && wp == VK_SNAPSHOT) key_event(code, true), key_event(code, false);
            // Shift up while the other Shift is held comes as one message: release both when neither is down.
            if (!down && wp == VK_SHIFT) {
                if (!(GetKeyState(VK_LSHIFT) & 0x8000)) key_event(304, false);
                if (!(GetKeyState(VK_RSHIFT) & 0x8000)) key_event(303, false);
            }
            return true;  // no menu loop for Alt/F10, no beep
        }
        case WM_CHAR: {
            char32_t c = char32_t(wp);
            if (c == '\r') c = '\n';
            static char16_t high = 0;
            if (c >= 0xD800 && c < 0xDC00) {
                high = char16_t(c);
            } else if (c >= 0xDC00 && c < 0xE000 && high) {
                text_input(0x10000 + ((char32_t(high) - 0xD800) << 10) + (c - 0xDC00));
                high = 0;
            } else {
                high = 0;
                text_input(c);
            }
            return true;
        }
        case WM_SYSCHAR:
            return true;
        case WM_INPUT:
            if (g_locked && GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT && interactive(hwnd) &&
                screen::cursor_lock_state() == 1) {
                RAWINPUT raw{};
                UINT size = sizeof raw;
                UINT bytes = GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof raw.header);
                if (bytes != UINT(-1) && bytes >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) &&
                    raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                    mouse_relative(float(raw.data.mouse.lLastX), -float(raw.data.mouse.lLastY));
                }
            }
            return false;  // DefWindowProc must clean up foreground raw input.
        case WM_MOUSEMOVE:
            mouse_at(hwnd, lp);
            return true;
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            mouse_at(hwnd, lp);
            mouse_button(hwnd, 0, msg == WM_LBUTTONDOWN);
            return true;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            mouse_at(hwnd, lp);
            mouse_button(hwnd, 1, msg == WM_RBUTTONDOWN);
            return true;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
            mouse_at(hwnd, lp);
            mouse_button(hwnd, 2, msg == WM_MBUTTONDOWN);
            return true;
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
            mouse_button(hwnd, GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4, msg == WM_XBUTTONDOWN);
            *result = TRUE;
            return true;
        case WM_MOUSEWHEEL:
            mouse_scroll(0, float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA);
            return true;
        case WM_MOUSEHWHEEL:
            mouse_scroll(float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA, 0);
            return true;
        case WM_ACTIVATEAPP:
            screen::window_activated(wp != 0);
            if (!wp) lose_focus(hwnd);
            return false;
        case WM_KILLFOCUS:
            lose_focus(hwnd);
            return false;
        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(lp) != hwnd) {
                const uint8_t held = g_captured_buttons;
                g_captured_buttons = 0;
                for (int b = 0; b < 8; ++b)
                    if (held & (1u << b)) key_event(key::Mouse0 + b, false);
            }
            return false;
        case WM_CLOSE:
        case WM_DESTROY:
            release_cursor(hwnd);
            return false;
        case WM_SIZE:
            if (wp == SIZE_MINIMIZED) release_cursor(hwnd);
            else screen::window_resized(LOWORD(lp), HIWORD(lp));
            return false;
        case WM_SETCURSOR: {
            const bool hide = screen::cursor_lock_state() == 1 ? g_locked : !screen::cursor_visible();
            if (LOWORD(lp) == HTCLIENT && hide) {
                SetCursor(nullptr);
                *result = TRUE;
                return true;
            }
            return false;
        }
    }
    return false;
}

// KeyCode -> the (virtual key, scan code, extended) whose message keycode_from_vk maps back to
// it. Built by running every virtual key through keycode_from_vk, so the two can't disagree.
struct VkKey {
    WPARAM vk = 0;
    UINT scan = 0;
    bool ext = false;
};

LPARAM key_lparam(UINT scan, bool ext, bool down) {
    LPARAM lp = 1 | LPARAM(scan & 0xFF) << 16 | (ext ? LPARAM(1) << 24 : 0);
    if (!down) lp |= LPARAM(1) << 30 | LPARAM(1) << 31;  // previous state down, transition up
    return lp;
}

const VkKey* vk_for_keycode(int code) {
    static std::vector<VkKey> table;
    if (table.empty()) {
        table.resize(key::Last + 1);
        for (UINT vk = 1; vk < 255; vk++) {
            UINT base = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            for (UINT scan : {base, vk == VK_SHIFT ? 0x36u : base}) {
                for (bool ext : {false, true}) {
                    int c = keycode_from_vk(vk, key_lparam(scan, ext, true));
                    if (c > 0 && c <= key::Last && !table[size_t(c)].vk) table[size_t(c)] = {vk, scan, ext};
                }
            }
        }
    }
    if (code <= 0 || code > key::Last || !table[size_t(code)].vk) return nullptr;
    return &table[size_t(code)];
}

}  // namespace

bool post_key_message(int keycode, bool down) {
    HWND hwnd = static_cast<HWND>(gfx::native_window());
    const VkKey* k = hwnd ? vk_for_keycode(keycode) : nullptr;
    if (!k) return false;
    return PostMessageW(hwnd, down ? WM_KEYDOWN : WM_KEYUP, k->vk, key_lparam(k->scan, k->ext, down)) != 0;
}

bool post_close_message() {
    HWND hwnd = static_cast<HWND>(gfx::native_window());
    return hwnd && PostMessageW(hwnd, WM_CLOSE, 0, 0) != 0;
}

void platform_flush_messages() {
    if (gfx::Device* dev = gfx::existing_device()) dev->pump_events();
}

void platform_init() {
    gfx::set_window_hook(hook);
    mouse_present(GetSystemMetrics(SM_MOUSEPRESENT) != 0);
    xinput_init();
}

// The window's keyboard and mouse never stopped; XInput pads are read from now on where they would
// have been without a script (not with a hidden window, unless RADICAL_XINPUT=1).
void platform_script_ended() { xinput_init(); }

void platform_poll(int frame) {
    if (gfx::Device* dev = gfx::existing_device()) {
        // The renderer pumps again before drawing and sees WM_CLOSE through the device.
        if (dev->pump_events()) update_cursor(static_cast<HWND>(gfx::native_window()));
    }
    xinput_poll(frame);
}

}  // namespace radical::input
