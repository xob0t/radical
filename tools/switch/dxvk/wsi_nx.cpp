// DXVK 2.6.1 WSI for libnx. The only window is libnx's default NWindow.
// Its buffer dimensions can change independently of the physical display.
#include "wsi_platform.h"
#include <vulkan/vulkan_vi.h>
#include <cwchar>

extern "C" {
struct NWindow;
NWindow* nwindowGetDefault();
uint32_t nwindowGetDimensions(NWindow*, uint32_t*, uint32_t*);
}

namespace dxvk::wsi {

std::optional<WsiDisplayMetadata> parseColorimetryInfo(const WsiEdidData&) {
    return std::nullopt;  // Horizon provides no EDID for the application surface.
}

class NxDriver final : public WsiDriver {
public:
    std::vector<const char*> getInstanceExtensions() override {
        return {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME};
    }

    HMONITOR getDefaultMonitor() override { return nwindowGetDefault(); }
    HMONITOR enumMonitors(uint32_t index) override { return index ? nullptr : getDefaultMonitor(); }
    HMONITOR enumMonitors(const LUID*[], uint32_t, uint32_t index) override { return enumMonitors(index); }
    bool getDisplayName(HMONITOR, WCHAR (&name)[32]) override {
        std::wcscpy(name, L"\\\\.\\DISPLAY1");
        return true;
    }
    bool getDesktopCoordinates(HMONITOR, RECT* rect) override {
        uint32_t width, height;
        getWindowSize(nwindowGetDefault(), &width, &height);
        *rect = {0, 0, LONG(width), LONG(height)};
        return true;
    }
    bool getDisplayMode(HMONITOR monitor, uint32_t index, WsiMode* mode) override {
        return index == 0 && getCurrentDisplayMode(monitor, mode);
    }
    bool getCurrentDisplayMode(HMONITOR, WsiMode* mode) override {
        *mode = {0, 0, {60, 1}, 32, false};
        getWindowSize(nwindowGetDefault(), &mode->width, &mode->height);
        return true;
    }
    bool getDesktopDisplayMode(HMONITOR monitor, WsiMode* mode) override {
        return getCurrentDisplayMode(monitor, mode);
    }
    WsiEdidData getMonitorEdid(HMONITOR) override { return {}; }

    void getWindowSize(HWND, uint32_t* width, uint32_t* height) override {
        uint32_t w, h;
        if (nwindowGetDimensions(nwindowGetDefault(), &w, &h) != 0 || !w || !h) {
            w = 1280;
            h = 720;
        }
        if (width) *width = w;
        if (height) *height = h;
    }
    void resizeWindow(HWND, DxvkWindowState*, uint32_t, uint32_t) override {}
    bool setWindowMode(HMONITOR, HWND, DxvkWindowState*, const WsiMode&) override { return false; }
    bool enterFullscreenMode(HMONITOR, HWND, DxvkWindowState*, bool) override { return false; }
    bool leaveFullscreenMode(HWND, DxvkWindowState*, bool) override { return true; }
    bool restoreDisplayMode() override { return true; }
    HMONITOR getWindowMonitor(HWND) override { return getDefaultMonitor(); }
    bool isWindow(HWND window) override { return window == nwindowGetDefault(); }
    bool isMinimized(HWND) override { return false; }
    bool isOccluded(HWND) override { return false; }
    void updateFullscreenWindow(HMONITOR, HWND, bool) override {}

    VkResult createSurface(HWND window, PFN_vkGetInstanceProcAddr get_proc, VkInstance instance,
                           VkSurfaceKHR* surface) override {
        auto create = reinterpret_cast<PFN_vkCreateViSurfaceNN>(get_proc(instance, "vkCreateViSurfaceNN"));
        if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
        const VkViSurfaceCreateInfoNN info{VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN, nullptr, 0, window};
        return create(instance, &info, nullptr, surface);
    }
};

WsiBootstrap NxWSI{"NX", [](WsiDriver** driver) {
    *driver = new NxDriver;
    return true;
}};

}  // namespace dxvk::wsi
