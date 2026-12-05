// Camera.allowHDR (loaded from m_HDR, read and written by scripts) and the target an HDR camera with image effects
// draws into: half float on the PC's device (hidden window, tests/common/hidden_window.cpp), 8-bit without HDR; and
// reading such a target back (ReadPixels from an effect's source) as RGBA8, clamped as Unity reads ARGBHalf; and a
// depth-only HDR effect camera stacked on an earlier camera, whose source (the screen drawn so far) is half float too.
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>

#include "core/object.h"
#include "gfx/device.h"
#include "render/formats.h"
#include "render/objects.h"
#include "player/player.h"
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

        // Over 1, half-way, below 0, a quarter: read back clamped to 0..1 and rounded to 8 bits.
        render::RenderTexture* rt = render::get_temporary(16, 8, render::fmt::R16G16B16A16_SFloat, render::fmt::None, 1, 1, 0, 2, 1);
        bool made = rt && rt->gpu();
        expect(made, "a half-float target");
        if (made) {
            dev->set_render_target(rt->color.get(), nullptr);
            dev->set_viewport(gfx::Viewport{0, 0, 16, 8});
            const float c[4] = {2.0f, 0.5f, -1.0f, 0.25f};
            dev->clear(true, c, false, 0, false, 0);
            dev->set_render_target(nullptr, nullptr);
            std::vector<uint8_t> px;
            bool read = render::read_back(rt, 3, 2, 4, 4, px);
            expect(read && px.size() == 4 * 4 * 4, "a half-float target reads back (ReadPixels from an HDR effect source)");
            if (read && px.size() >= 4)
                expect(px[0] == 255 && px[1] == 128 && px[2] == 0 && px[3] == 64, "each channel clamped to 0..1, x255 + 0.5");
            render::release_temporary(rt);
        }

        // A main camera (clears, no effects) then a depth-only camera with one effect, as Amplify Color's cameras.
        auto make_camera = [](float depth, int clear) {
            auto* go = new GameObject();
            go->add_component(new Transform());
            go->active = true;
            auto* c = new Camera();
            go->add_component(c);
            c->depth = depth;
            c->clear_flags = clear;
            return c;
        };
        Camera* main_cam = make_camera(-1, 2);
        Camera* fx_cam = make_camera(10, 3);
        int32_t source_format = -1;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == fx_cam ? 1 : 0; };
        hooks.image_effect = [&](Camera*, int, render::RenderTexture* in, render::RenderTexture*) {
            source_format = in ? in->color_format : -1;
        };
        render::render_frame({main_cam, fx_cam}, hooks, "camera_hdr_test");
        expect(source_format == render::fmt::R16G16B16A16_SFloat,
               "a depth-only HDR effect camera stacked on another gets a half-float source (the screen so far)");
        fx_cam->allow_hdr = false;
        source_format = -1;
        render::render_frame({main_cam, fx_cam}, hooks, "camera_hdr_test");
        expect(source_format == render::fmt::R8G8B8A8_UNorm, "without HDR, an 8-bit one");
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
