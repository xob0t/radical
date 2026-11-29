// The Vita's input devices: the built-in pad through sceCtrl and the front touch panel through
// sceTouch, in Unity's PSP2 layout (the one InControl's PS Vita profile and the T2D port read):
//
//   joystick 1 "PS Vita", always attached
//   buttons  0 Cross, 1 Circle, 2 Square, 3 Triangle, 4 L, 5 R, 6 Select, 7 Start,
//            8 D-pad up, 9 right, 10 down, 11 left
//   axes     0, 1 left stick (x right, y down); 3, 4 right stick; 5, 6 the D-pad (x right, y up)
//
// The front panel is the mouse, as Unity simulates it from touches: the first finger moves it
// (960x544 pixels, origin bottom-left) and holds Mouse0.
#include <psp2/ctrl.h>
#include <psp2/touch.h>

#include <cmath>

#include "core/log.h"
#include "input/devices.h"
#include "input/input.h"

namespace radical::input {

namespace {

bool g_ready = false;
SceTouchPanelInfo g_panel{};
bool g_touching = false;

// A stick byte (0..255, 128 centre) to -1..1 with a small dead zone the hardware needs.
float stick(uint8_t v) {
    float f = (float(v) - 127.5f) / 127.5f;
    if (std::fabs(f) < 0.08f) return 0.0f;
    return f < -1 ? -1.0f : f > 1 ? 1.0f : f;
}

}  // namespace

void platform_init() {
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchGetPanelInfo(SCE_TOUCH_PORT_FRONT, &g_panel);
    joystick_connect(1, "PS Vita");
    mouse_present(true);
    g_ready = true;
    RLOG("input", "PS Vita pad as joystick 1; front touch panel %dx%d as the mouse", int(g_panel.maxAaX - g_panel.minAaX),
         int(g_panel.maxAaY - g_panel.minAaY));
}

void platform_poll(int) {
    if (!g_ready) return;
    SceCtrlData pad{};
    if (sceCtrlPeekBufferPositive(0, &pad, 1) >= 0) {
        static const std::pair<unsigned, int> buttons[] = {
            {SCE_CTRL_CROSS, 0}, {SCE_CTRL_CIRCLE, 1}, {SCE_CTRL_SQUARE, 2}, {SCE_CTRL_TRIANGLE, 3},
            {SCE_CTRL_LTRIGGER, 4}, {SCE_CTRL_RTRIGGER, 5}, {SCE_CTRL_SELECT, 6}, {SCE_CTRL_START, 7},
            {SCE_CTRL_UP, 8}, {SCE_CTRL_RIGHT, 9}, {SCE_CTRL_DOWN, 10}, {SCE_CTRL_LEFT, 11},
        };
        for (auto& b : buttons) joystick_button(1, b.second, (pad.buttons & b.first) != 0);
        joystick_axis(1, 0, stick(pad.lx));
        joystick_axis(1, 1, stick(pad.ly));
        joystick_axis(1, 3, stick(pad.rx));
        joystick_axis(1, 4, stick(pad.ry));
        joystick_axis(1, 5, float((pad.buttons & SCE_CTRL_RIGHT) != 0) - float((pad.buttons & SCE_CTRL_LEFT) != 0));
        joystick_axis(1, 6, float((pad.buttons & SCE_CTRL_UP) != 0) - float((pad.buttons & SCE_CTRL_DOWN) != 0));
    }
    SceTouchData touch{};
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0) {
        bool down = touch.reportNum > 0;
        if (down) {
            float w = float(g_panel.maxAaX - g_panel.minAaX), h = float(g_panel.maxAaY - g_panel.minAaY);
            if (w <= 0 || h <= 0) {
                w = 1920;
                h = 1088;
            }
            float x = (float(touch.report[0].x) - float(g_panel.minAaX)) / w * 960.0f;
            float y = (float(touch.report[0].y) - float(g_panel.minAaY)) / h * 544.0f;
            mouse_move(x, 544.0f - y);
        }
        if (down != g_touching) key_event(key::Mouse0, down);
        g_touching = down;
    }
}

bool post_key_message(int, bool) { return false; }
bool post_close_message() { return false; }

}  // namespace radical::input
