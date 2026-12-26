// Null gfx::Device for non-GPU Linux builds (built when DXVK-native is not configured).
// Allows the engine and non-GPU unit tests to compile and run without Vulkan or DXVK installed;
// device() returns nullptr so callers that require a real GPU cleanly observe no device.
#include "gfx/device.h"

#include <string>

#include "core/log.h"

namespace radical::gfx {

namespace {

int g_width = 1280;
int g_height = 720;
std::string g_title = "Radical";

}  // namespace

Device* device() {
#ifdef __SWITCH__
    RERROR_ONCE("gfx", "null graphics backend: set RADICAL_SWITCH_DXVK_DIR at configure time for graphics");
#else
    RERROR_ONCE("gfx", "null graphics backend: no GPU device (configure with -DRADICAL_DXVK_NATIVE_DIR for DXVK-native)");
#endif
    return nullptr;
}

void set_window_size(int width, int height) {
    g_width = width;
    g_height = height;
}

void set_window_title(const char* title) { g_title = title ? title : "Radical"; }

Device* existing_device() { return nullptr; }

void* native_window() { return nullptr; }

void set_window_hook(WindowHook) {}

const char* window_mode() { return "hidden"; }

}  // namespace radical::gfx
