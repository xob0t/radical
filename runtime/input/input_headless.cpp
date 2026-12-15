// Headless input backend (Linux before SDL2/SDL3): no hardware keyboard/mouse/pad devices;
// RADICAL_INPUT_SCRIPT drives all input directly through input/script.cpp.
#include "input/devices.h"
#include "input/input.h"

namespace radical::input {

void platform_init() {
    mouse_present(true);
}

void platform_poll(int) {}

void platform_script_ended() {}

bool post_key_message(int, bool) { return false; }

bool post_close_message() { return false; }

void platform_flush_messages() {}

}  // namespace radical::input
