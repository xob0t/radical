// Switch pads in the Windows player's XInput layout (xinput_win32.cpp). Match face buttons by
// position: Switch B/A/Y/X are Xbox A/B/X/Y. ZL and ZR are digital triggers.
#include <switch.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "input/devices.h"
#include "input/input.h"

namespace radical::input {
namespace {

constexpr int kPads = 4;
PadState pads[kPads]{};
bool connected[kPads]{};
bool ready = false;

void start_pads() {
    if (ready) return;
    const char* window = std::getenv("RADICAL_WINDOW");
    if (window && std::strcmp(window, "hidden") == 0) return;

    padConfigureInput(kPads, HidNpadStyleSet_NpadFullCtrl);
    padInitializeDefault(&pads[0]);  // handheld and player 1 share joystick 1
    for (int i = 1; i < kPads; ++i)
        padInitializeWithMask(&pads[i], 1ULL << (HidNpadIdType_No1 + i));
    ready = true;
}

void apply(int number, const PadState& pad) {
    const auto held = [buttons = padGetButtons(&pad)](uint64_t mask) { return (buttons & mask) != 0; };
    static constexpr uint64_t buttons[] = {
        HidNpadButton_B, HidNpadButton_A, HidNpadButton_Y, HidNpadButton_X, HidNpadButton_L,
        HidNpadButton_R, HidNpadButton_Minus, HidNpadButton_Plus, HidNpadButton_StickL, HidNpadButton_StickR,
    };
    int button = 0;
    for (auto mask : buttons) joystick_button(number, button++, held(mask));

    const auto left = padGetStickPos(&pad, 0), right = padGetStickPos(&pad, 1);
    const auto axis = [](int v) { return std::clamp(float(v) / JOYSTICK_MAX, -1.0f, 1.0f); };
    const float lt = held(HidNpadButton_ZL), rt = held(HidNpadButton_ZR);
    joystick_axis(number, 0, axis(left.x));
    joystick_axis(number, 1, -axis(left.y));
    joystick_axis(number, 2, lt - rt);
    joystick_axis(number, 3, axis(right.x));
    joystick_axis(number, 4, -axis(right.y));
    joystick_axis(number, 5, held(HidNpadButton_Right) - held(HidNpadButton_Left));
    joystick_axis(number, 6, held(HidNpadButton_Up) - held(HidNpadButton_Down));
    joystick_axis(number, 8, lt);
    joystick_axis(number, 9, rt);
}

}  // namespace

void platform_init() {
    if (script_active()) return;
    start_pads();
    platform_poll(0);  // publish connected pads before Awake
}

void platform_script_ended() { start_pads(); }

void platform_poll(int) {
    if (!ready) return;
    for (int i = 0; i < kPads; ++i) {
        padUpdate(&pads[i]);
        const bool present = padIsConnected(&pads[i]);
        if (connected[i] != present) {
            connected[i] = present;
            joystick_connect(i + 1, present ? "Controller (Xbox One For Windows)" : "");
        }
        if (present) apply(i + 1, pads[i]);
    }
}

bool post_key_message(int, bool) { return false; }
bool post_close_message() { return false; }
void platform_flush_messages() {}

}  // namespace radical::input
