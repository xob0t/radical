// XInput pads as Unity's legacy joysticks, in the layout Unity's Windows player gives an XInput
// pad: pad slot i is joystick i + 1, named "Controller (Xbox One For Windows)".
//
//   buttons  0 A, 1 B, 2 X, 3 Y, 4 LB, 5 RB, 6 Back/View, 7 Start/Menu, 8 left stick, 9 right stick
//   axes     0 left X, 1 left Y (down +), 2 triggers (LT +, RT -), 3 right X, 4 right Y (down +),
//            5 d-pad X (right +), 6 d-pad Y (up +), 8 LT (0..1), 9 RT (0..1)
//
// Axis numbers are InputManager's 0-based "axis" (Unity's "X axis" is 0, "3rd axis" is 2).
// Real pads are not read with RADICAL_WINDOW=hidden or while an input script runs (nobody is
// playing then, and the user's own pad must not leak into a test), unless RADICAL_XINPUT=1.
// RADICAL_XINPUT=0 turns them off everywhere.
#include <windows.h>

#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "gfx/device.h"
#include "input/devices.h"
#include "input/input.h"

namespace radical::input {

namespace {

struct Gamepad {
    WORD wButtons;
    BYTE bLeftTrigger, bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
};
struct State {
    DWORD dwPacketNumber;
    Gamepad Gamepad;
};
using GetStateFn = DWORD(WINAPI*)(DWORD, State*);

constexpr WORD kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008;
constexpr WORD kStart = 0x0010, kBack = 0x0020, kLeftThumb = 0x0040, kRightThumb = 0x0080;
constexpr WORD kLeftShoulder = 0x0100, kRightShoulder = 0x0200, kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000;
constexpr int kPads = 4;

GetStateFn g_get_state = nullptr;
bool g_connected[kPads] = {};
DWORD g_packet[kPads] = {};
int g_next_probe[kPads] = {};

float stick(SHORT v) { return v < 0 ? float(v) / 32768.0f : float(v) / 32767.0f; }

void apply(int number, const Gamepad& g) {
    static const std::pair<WORD, int> buttons[] = {{kA, 0}, {kB, 1}, {kX, 2}, {kY, 3}, {kLeftShoulder, 4},
                                                   {kRightShoulder, 5}, {kBack, 6}, {kStart, 7}, {kLeftThumb, 8},
                                                   {kRightThumb, 9}};
    for (auto& b : buttons) joystick_button(number, b.second, (g.wButtons & b.first) != 0);
    float lt = g.bLeftTrigger / 255.0f, rt = g.bRightTrigger / 255.0f;
    joystick_axis(number, 0, stick(g.sThumbLX));
    joystick_axis(number, 1, -stick(g.sThumbLY));
    joystick_axis(number, 2, lt - rt);
    joystick_axis(number, 3, stick(g.sThumbRX));
    joystick_axis(number, 4, -stick(g.sThumbRY));
    joystick_axis(number, 5, float((g.wButtons & kDpadRight) != 0) - float((g.wButtons & kDpadLeft) != 0));
    joystick_axis(number, 6, float((g.wButtons & kDpadUp) != 0) - float((g.wButtons & kDpadDown) != 0));
    joystick_axis(number, 8, lt);
    joystick_axis(number, 9, rt);
}

}  // namespace

void xinput_poll(int frame);

void xinput_init() {
    const char* env = std::getenv("RADICAL_XINPUT");
    bool forced = env && std::strcmp(env, "1") == 0;
    if (env && std::strcmp(env, "0") == 0) {
        RLOG("input", "XInput off (RADICAL_XINPUT=0)");
        return;
    }
    if (!forced && (std::strcmp(gfx::window_mode(), "hidden") == 0 || script_active())) {
        RLOG("input", "XInput pads not read: %s (RADICAL_XINPUT=1 reads them)",
             script_active() ? "an input script drives input" : "the window is hidden");
        return;
    }
    for (const wchar_t* dll : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
        if (HMODULE m = LoadLibraryW(dll)) {
            g_get_state = reinterpret_cast<GetStateFn>(reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState")));
            if (g_get_state) {
                char name[64];
                WideCharToMultiByte(CP_UTF8, 0, dll, -1, name, sizeof name, nullptr, nullptr);
                RLOG("input", "XInput: %s", name);
                break;
            }
        }
    }
    if (!g_get_state) {
        RWARN("input", "no XInput DLL: gamepads are not read");
        return;
    }
    xinput_poll(0);  // the pads there now are named before the game starts (input::init publishes them)
}

void xinput_poll(int frame) {
    if (!g_get_state) return;
    for (int i = 0; i < kPads; i++) {
        // An empty slot costs a device query: look again about once a second.
        if (!g_connected[i] && frame < g_next_probe[i]) continue;
        State s = {};
        bool ok = g_get_state(DWORD(i), &s) == ERROR_SUCCESS;
        if (ok != g_connected[i]) {
            g_connected[i] = ok;
            joystick_connect(i + 1, ok ? "Controller (Xbox One For Windows)" : "");
            g_packet[i] = ~0u;
        }
        if (!ok) {
            g_next_probe[i] = frame + 60;
            continue;
        }
        if (s.dwPacketNumber == g_packet[i]) continue;
        g_packet[i] = s.dwPacketNumber;
        apply(i + 1, s.Gamepad);
    }
}

}  // namespace radical::input
