#include <switch.h>
#include <fstream>

#include "assets/settings.h"
#include "input/input.h"
#include "test_assert.h"
#include "test_env.h"

namespace radical::assets {
bool is_open() { return false; }
const Settings& settings() { static Settings empty; return empty; }
}
namespace radical::screen {
void script_focus(bool) {}
}

int main(int argc, char** argv) {
    using namespace radical::input;
    using radical::test::set_env;
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool hidden = mode == "hidden";
    const bool scripted = hidden || mode == "script";
    set_env("RADICAL_WINDOW", hidden ? "hidden" : "normal");
    set_env("RADICAL_INPUT_SCRIPT", "");
    radical::test::TempDir temp;
    if (scripted) {
        const auto path = temp.path() / "pad.txt";
        std::ofstream(path) << "frame 0 button joystick1 0 down\nframe 0 axis joystick1 2 -1\nframe 1 end\n";
        set_env("RADICAL_INPUT_SCRIPT", path.string().c_str());
    }
    init();
    if (scripted) {
        begin_frame(0, 0.016f);
        TEST_CHECK(!configured && !polls, "no HID during replay");
        TEST_CHECK(get_key_down(key::Joystick1Button0) && get_axis("joystick 1 analog 2", true) == -1,
                   "script owns the button and axis");
        begin_frame(1, 0.016f);
        TEST_CHECK(get_key_up(key::Joystick1Button0) && get_axis("joystick 1 analog 2", true) == 0,
                   "end releases scripted pad");
        if (hidden) {
            TEST_CHECK(!configured && !polls && joystick_names().empty(), "hidden stays off after end");
            return radical::test::summary("switch hidden");
        }
    }
    TEST_CHECK(configured == 4 && polls >= 4 && joystick_name(1) == "Controller (Xbox One For Windows)",
               "publish the connected pad before Awake or on script handoff");
    for (auto* pad : pads_by_id) TEST_CHECK(pad, "pad slot configured");
    if (radical::test::g_failures) return 1;
    auto& pad = *pads_by_id[0];
    pads_by_id[3]->connected = true;
    pads_by_id[3]->buttons = HidNpadButton_Plus;
    pad.sticks[0] = {-JOYSTICK_MAX, JOYSTICK_MAX};
    pad.sticks[1] = {JOYSTICK_MAX, -JOYSTICK_MAX};
    const int masks[] = {HidNpadButton_B, HidNpadButton_A, HidNpadButton_Y, HidNpadButton_X, HidNpadButton_L,
                         HidNpadButton_R, HidNpadButton_Minus, HidNpadButton_Plus, HidNpadButton_StickL, HidNpadButton_StickR};
    for (int i = 0; i < 10; ++i) {
        pad.buttons = masks[i] | HidNpadButton_ZL | HidNpadButton_Left | HidNpadButton_Up;
        begin_frame(i + 2, 0.016f);
        TEST_CHECK(get_key_down(key::Joystick1Button0 + i), "Xbox button %d", i);
    }
    TEST_CHECK(joystick_name(1) == "Controller (Xbox One For Windows)" && joystick_name(4) == joystick_name(1) &&
               get_key(key::Joystick1Button0 + 3 * kJoystickButtons + 7), "independent fourth controller");
    const int axes[] = {-1, -1, 1, 1, 1, -1, 1, 0, 1, 0};
    for (int i = 0; i < 10; ++i)
        TEST_EQ(get_axis("joystick 1 analog " + std::to_string(i), true), axes[i], "XInput axis");
    pad.buttons = HidNpadButton_ZR | HidNpadButton_B;
    begin_frame(12, 0.016f);
    TEST_CHECK(get_axis("joystick 1 analog 2", true) == -1 && get_axis("joystick 1 analog 9", true) == 1, "ZR");
    pad.connected = false;
    begin_frame(13, 0.016f);
    TEST_CHECK(joystick_name(1).empty() && get_key_up(key::Joystick1Button0) && get_axis("joystick 1 analog 9", true) == 0,
               "disconnect releases buttons and axes");
    return radical::test::summary("switch input");
}
