// Host-only stand-in for the subset of libnx HID used by input_switch.cpp.
#pragma once
#include <cstdint>

enum {
    HidNpadButton_A = 1, HidNpadButton_B = 2, HidNpadButton_X = 4, HidNpadButton_Y = 8,
    HidNpadButton_StickL = 16, HidNpadButton_StickR = 32, HidNpadButton_L = 64, HidNpadButton_R = 128,
    HidNpadButton_ZL = 256, HidNpadButton_ZR = 512, HidNpadButton_Plus = 1024, HidNpadButton_Minus = 2048,
    HidNpadButton_Left = 4096, HidNpadButton_Up = 8192, HidNpadButton_Right = 16384, HidNpadButton_Down = 32768,
    HidNpadStyleSet_NpadFullCtrl = 7, HidNpadIdType_No1 = 0, JOYSTICK_MAX = 32767
};
struct Stick { int x, y; };
struct PadState {
    bool connected;
    uint64_t buttons;
    Stick sticks[2];
};
inline PadState* pads_by_id[4]{};
inline int configured, polls;
inline void padConfigureInput(int players, int) { configured = players; }
inline void padInitializeDefault(PadState* pad) {
    pads_by_id[0] = pad;
    pad->connected = true;
}
inline void padInitializeWithMask(PadState* pad, uint64_t mask) {
    for (int i = 0; i < 4; i++)
        if (mask == (1u << i)) pads_by_id[i] = pad;
}
inline void padUpdate(PadState*) { ++polls; }
inline bool padIsConnected(const PadState* pad) { return pad->connected; }
inline uint64_t padGetButtons(const PadState* pad) { return pad->buttons; }
inline Stick padGetStickPos(const PadState* pad, int i) { return pad->sticks[i]; }
