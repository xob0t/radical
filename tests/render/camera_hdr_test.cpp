// Camera.allowHDR (loaded from m_HDR, read and written by scripts) and the target an HDR camera with image effects
// draws into: half float on the PC's device (hidden window, tests/common/hidden_window.cpp), 8-bit without HDR.
#include <cstdint>
#include <cstdio>

#include "core/object.h"
#include "gfx/device.h"
#include "render/formats.h"
#include "render/renderer.h"
#include "scripting/icalls.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

}  // namespace

int main() {
    auto get_hdr = icall<bool (*)(intptr_t)>("UnityEngine.Camera::get_allowHDR_Injected(System.IntPtr)");
    auto set_hdr = icall<void (*)(intptr_t, bool)>("UnityEngine.Camera::set_allowHDR_Injected(System.IntPtr,System.Boolean)");
    if (!get_hdr || !set_hdr) return 1;
    auto* cam = new Camera();
    expect(get_hdr(intptr_t(cam)), "a new camera allows HDR, as Unity's default");
    set_hdr(intptr_t(cam), false);
    expect(!cam->allow_hdr && !get_hdr(intptr_t(cam)), "Camera.allowHDR = false");
    expect(render::camera_effect_format(cam) == render::fmt::R8G8B8A8_UNorm, "without HDR: an 8-bit target");
    set_hdr(intptr_t(cam), true);

    gfx::Device* dev = gfx::device();
    if (!dev) {
        std::printf("SKIP no device: the HDR target\n");
    } else {
        expect(dev->hdr_targets(), "the PC device has HDR targets");
        expect(render::camera_effect_format(cam) == render::fmt::R16G16B16A16_SFloat,
               "an HDR camera with image effects draws into a half-float target");
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
