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
//
// The rear panel (SCE_TOUCH_PORT_BACK, when available — absent on PSTV) is tracked separately in
// normalized [0, 1] coordinates (origin bottom-left: x=0 left, y=0 bottom) and exposed through
// Radical.Input without simulating the mouse or mixing into Input.touches.
#include <psp2/ctrl.h>
#include <psp2/touch.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/log.h"
#include "input/devices.h"
#include "input/input.h"

namespace radical::input {

namespace {

bool g_ready = false;
bool g_back_ready = false;
SceTouchPanelInfo g_panel{};
SceTouchPanelInfo g_back_panel{};
struct Contact {
    int id;
    float x, y;
};
struct ContactList {
    Contact items[SCE_TOUCH_MAX_REPORT];
    unsigned count = 0;
};
ContactList g_contacts;       // the front panel's contacts at the previous poll
ContactList g_back_contacts;  // the rear panel's contacts at the previous poll

void update_touch_contacts(ContactList& prev, const Contact* now, unsigned now_count,
                           void (*report)(int, bool, float, float)) {
    now_count = std::min<unsigned>(now_count, SCE_TOUCH_MAX_REPORT);
    // Lifted contacts first, then the ones down (new, or moved).
    for (unsigned i = 0; i < prev.count; i++) {
        const Contact& c = prev.items[i];
        bool still = false;
        for (unsigned j = 0; j < now_count; j++) {
            if (now[j].id == c.id) {
                still = true;
                break;
            }
        }
        if (!still) report(c.id, false, c.x, c.y);
    }
    for (unsigned i = 0; i < now_count; i++) {
        report(now[i].id, true, now[i].x, now[i].y);
        prev.items[i] = now[i];
    }
    prev.count = now_count;
}

// A stick byte (0..255, 128 centre) to -1..1 with a small dead zone the hardware needs.
float stick(uint8_t v) {
    float f = (float(v) - 127.5f) / 127.5f;
    if (std::fabs(f) < 0.08f) return 0.0f;
    return f < -1 ? -1.0f : f > 1 ? 1.0f : f;
}

bool valid_panel_bounds(const SceTouchPanelInfo& p) {
    return int(p.maxAaX) > int(p.minAaX) && int(p.maxAaY) > int(p.minAaY);
}

}  // namespace

void start_devices() {
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchGetPanelInfo(SCE_TOUCH_PORT_FRONT, &g_panel);
    g_ready = true;
    RLOG("input", "PS Vita pad as joystick 1; front touch panel %dx%d as the touch screen (mouse simulated)",
         int(g_panel.maxAaX) - int(g_panel.minAaX), int(g_panel.maxAaY) - int(g_panel.minAaY));

    SceTouchPanelInfo back_info{};
    const int info_rc = sceTouchGetPanelInfo(SCE_TOUCH_PORT_BACK, &back_info);
    if (info_rc >= 0 && valid_panel_bounds(back_info)) {
        const int back_rc = sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
        if (back_rc >= 0) {
            g_back_panel = back_info;
            g_back_ready = true;
            set_back_touch_supported(true);
            RLOG("input", "PS Vita back touch panel %dx%d (X %d..%d, Y %d..%d) enabled",
                 int(g_back_panel.maxAaX) - int(g_back_panel.minAaX),
                 int(g_back_panel.maxAaY) - int(g_back_panel.minAaY),
                 int(g_back_panel.minAaX), int(g_back_panel.maxAaX),
                 int(g_back_panel.minAaY), int(g_back_panel.maxAaY));
        } else {
            g_back_ready = false;
            set_back_touch_supported(false);
            RLOG("input", "PS Vita back touch panel sampling failed (0x%08x)", unsigned(back_rc));
        }
    } else {
        g_back_ready = false;
        set_back_touch_supported(false);
        RLOG("input", "PS Vita back touch panel unavailable (panel info rc 0x%08x, X %d..%d, Y %d..%d)",
             unsigned(info_rc), int(back_info.minAaX), int(back_info.maxAaX),
             int(back_info.minAaY), int(back_info.maxAaY));
    }
}

void platform_init() {
    joystick_connect(1, "PS Vita");
    mouse_present(true);
    set_touch_supported(true);
    if (script_active()) {
        // Probe rear panel capability read-only (without starting sampling) so hardware without a
        // rear panel (PSTV) does not falsely report back touch during non-backtouch scripts, while
        // preserving `true` if script_init() already enabled it for a `backtouch` script.
        SceTouchPanelInfo back_info{};
        if (sceTouchGetPanelInfo(SCE_TOUCH_PORT_BACK, &back_info) >= 0 && valid_panel_bounds(back_info))
            set_back_touch_supported(true);
        // An input script drives input (input/script.cpp): the pad and the touch panels stay off until its `end`, as
        // the PC's pads do, or each poll would put the real pad's state over the script's buttons and axes. Joystick 1
        // keeps its name and the layout (the script uses it as it is), so the game sees the PS Vita's pad, which the
        // script plays.
        RLOG("input", "PS Vita pad as joystick 1, driven by the input script (the pad and the touch panels are off until "
                      "the script's end)");
        return;
    }
    start_devices();
}

void platform_script_ended() {
    joystick_connect(1, "PS Vita");  // if the script named joystick 1 otherwise, `end` disconnected it
    if (!g_ready) start_devices();
    else set_back_touch_supported(g_back_ready);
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
        Contact now[SCE_TOUCH_MAX_REPORT];
        const unsigned n = std::min<unsigned>(touch.reportNum, SCE_TOUCH_MAX_REPORT);
        for (unsigned i = 0; i < n; i++) {
            const SceTouchReport& r = touch.report[i];
            const float x = (float(r.x) - float(g_panel.minAaX)) / w * 960.0f;
            const float y = 544.0f - (float(r.y) - float(g_panel.minAaY)) / h * 544.0f;
            now[i] = {int(r.id), x, y};
        }
        update_touch_contacts(g_contacts, now, n, touch_contact);
    }
    if (g_back_ready) {
        SceTouchData back{};
        if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &back, 1) >= 0) {
            const float min_x = float(g_back_panel.minAaX), min_y = float(g_back_panel.minAaY);
            const float w = float(g_back_panel.maxAaX) - min_x;
            const float h = float(g_back_panel.maxAaY) - min_y;
            if (w > 0.0f && h > 0.0f) {
                Contact now[SCE_TOUCH_MAX_REPORT];
                const unsigned n = std::min<unsigned>(back.reportNum, SCE_TOUCH_MAX_REPORT);
                for (unsigned i = 0; i < n; i++) {
                    const SceTouchReport& r = back.report[i];
                    const float x = std::clamp((float(r.x) - min_x) / w, 0.0f, 1.0f);
                    const float y = std::clamp(1.0f - (float(r.y) - min_y) / h, 0.0f, 1.0f);
                    now[i] = {int(r.id), x, y};
                }
                update_touch_contacts(g_back_contacts, now, n, back_touch_contact);
            }
        }
    }
}

bool post_key_message(int, bool) { return false; }
bool post_close_message() { return false; }
void platform_flush_messages() {}

}  // namespace radical::input
