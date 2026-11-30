// The Vita's input devices: the built-in pad through sceCtrl and the front touch panel through
// sceTouch, in Unity's PSP2 layout (the one InControl's PS Vita profile and the T2D port read):
//
//   joystick 1 "PS Vita", always attached
//   buttons  0 Cross, 1 Circle, 2 Square, 3 Triangle, 4 L, 5 R, 6 Select, 7 Start,
//            8 D-pad up, 9 right, 10 down, 11 left
//   axes     0, 1 left stick (x right, y down); 3, 4 right stick; 5, 6 the D-pad (x right, y up)
//
// The front panel is Unity's touch screen (960x544 pixels, origin bottom-left): each contact,
// by its SceTouchReport id, is a finger in Input.touches. The mouse is simulated from touches as
// Unity does (input.h: touch_contact).
#include <psp2/ctrl.h>
#include <psp2/touch.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "core/log.h"
#include "input/devices.h"
#include "input/input.h"

namespace radical::input {

namespace {

bool g_ready = false;
SceTouchPanelInfo g_panel{};
struct Contact {
    int id;
    float x, y;
};
std::vector<Contact> g_contacts;  // the panel's contacts at the previous poll

// A stick byte (0..255, 128 centre) to -1..1 with a small dead zone the hardware needs.
float stick(uint8_t v) {
    float f = (float(v) - 127.5f) / 127.5f;
    if (std::fabs(f) < 0.08f) return 0.0f;
    return f < -1 ? -1.0f : f > 1 ? 1.0f : f;
}

}  // namespace

void start_devices() {
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchGetPanelInfo(SCE_TOUCH_PORT_FRONT, &g_panel);
    g_ready = true;
    RLOG("input", "PS Vita pad as joystick 1; front touch panel %dx%d as the touch screen (mouse simulated)",
         int(g_panel.maxAaX - g_panel.minAaX), int(g_panel.maxAaY - g_panel.minAaY));
}

void platform_init() {
    joystick_connect(1, "PS Vita");
    mouse_present(true);
    set_touch_supported(true);
    if (script_active()) {
        // An input script drives input (input/script.cpp): the pad and the touch panel stay off until its `end`, as
        // the PC's pads do, or each poll would put the real pad's state over the script's buttons and axes. Joystick 1
        // keeps its name and the layout (the script uses it as it is), so the game sees the PS Vita's pad, which the
        // script plays.
        RLOG("input", "PS Vita pad as joystick 1, driven by the input script (the pad and the touch panel are off until "
                      "the script's end)");
        return;
    }
    start_devices();
}

void platform_script_ended() {
    joystick_connect(1, "PS Vita");  // if the script named joystick 1 otherwise, `end` disconnected it
    if (!g_ready) start_devices();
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
        float w = float(g_panel.maxAaX - g_panel.minAaX), h = float(g_panel.maxAaY - g_panel.minAaY);
        if (w <= 0 || h <= 0) {
            w = 1920;
            h = 1088;
        }
        std::vector<Contact> now;
        const unsigned n = std::min<unsigned>(touch.reportNum, SCE_TOUCH_MAX_REPORT);
        for (unsigned i = 0; i < n; i++) {
            const SceTouchReport& r = touch.report[i];
            float x = (float(r.x) - float(g_panel.minAaX)) / w * 960.0f;
            float y = 544.0f - (float(r.y) - float(g_panel.minAaY)) / h * 544.0f;
            now.push_back({int(r.id), x, y});
        }
        // Lifted contacts first, then the ones down (new, or moved).
        for (const Contact& c : g_contacts) {
            bool still = false;
            for (const Contact& k : now) still = still || k.id == c.id;
            if (!still) touch_contact(c.id, false, c.x, c.y);
        }
        for (const Contact& c : now) touch_contact(c.id, true, c.x, c.y);
        g_contacts = std::move(now);
    }
}

bool post_key_message(int, bool) { return false; }
bool post_close_message() { return false; }

}  // namespace radical::input
