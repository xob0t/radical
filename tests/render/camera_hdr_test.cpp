// Camera.allowHDR (loaded from m_HDR, read and written by scripts) and the target an HDR camera with image effects
// draws into: half float on the PC's device (hidden window, tests/common/hidden_window.cpp), 8-bit without HDR; and
// reading such a target back (ReadPixels from an effect's source) as RGBA8, clamped as Unity reads ARGBHalf; and a
// depth-only HDR effect camera stacked on an earlier camera, whose source (the screen drawn so far) is half float too.
// With the graphics tier's R11G11B10 mode: the packed float format instead, read back with alpha 1 and rounded as
// it stores (214/255 lands on 213, as Unity's light mask does), and a camera with a target texture and no effects
// draws its scene into such a temporary (copied into the target with Hidden/BlitCopy, whose programs need a game's
// data, so the copy itself isn't checked here), while an LDR camera draws straight into the target. A screen camera
// without effects that covers the screen and clears (colour, or depth only) goes through such a temporary too.
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/objects.h"
#include "player/player.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "test_runner.h"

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

RADICAL_TEST_MAIN() {
    // Hidden/BlitCopy by name only (no programs: its copies draw nothing here), so the renderer takes the paths that
    // copy with it.
    auto* blit_copy = new render::Shader();
    blit_copy->name = "Hidden/BlitCopy";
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
            go->set_active_self(true);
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
        fx_cam->allow_hdr = true;

        // The tier's R11G11B10 mode (GraphicsSettings; the settings are the defaults here, no game is open).
        auto& tier = const_cast<assets::Settings&>(assets::settings());
        tier.tier_hdr_mode = 2;
        expect(render::camera_effect_format(cam) == render::fmt::B10G11R11_UFloatPack32,
               "R11G11B10 tier: an HDR camera with image effects draws into the packed float format");
        source_format = -1;
        render::render_frame({main_cam, fx_cam}, hooks, "camera_hdr_test");
        expect(source_format == render::fmt::B10G11R11_UFloatPack32, "R11G11B10 tier: the stacked camera's source too");

        render::RenderTexture* packed = render::get_temporary(8, 8, render::fmt::B10G11R11_UFloatPack32, render::fmt::None, 1, 1, 0, 2, 1);
        bool made_packed = packed && packed->gpu() && packed->color && packed->color->desc.format == gfx::Format::RG11B10F;
        expect(made_packed, "a packed float target");
        if (made_packed) {
            dev->set_render_target(packed->color.get(), nullptr);
            dev->set_viewport(gfx::Viewport{0, 0, 8, 8});
            const float c[4] = {2.0f, 0.25f, 0.0f, 0.0f};
            dev->clear(true, c, false, 0, false, 0);
            dev->set_render_target(nullptr, nullptr);
            std::vector<uint8_t> px;
            bool read = render::read_back(packed, 0, 0, 2, 2, px);
            expect(read && px.size() >= 4 && px[0] == 255 && px[1] == 64 && px[2] == 0 && px[3] == 255,
                   "a packed float target reads back clamped, alpha 1");
            render::release_temporary(packed);
        }

        // A camera drawing into an R8 texture without effects (a light mask): an HDR one draws into the packed
        // temporary, an LDR one into the texture.
        auto* mask = new render::RenderTexture();
        mask->width = 4;
        mask->height = 4;
        mask->color_format = render::fmt::R8_UNorm;
        mask->depth_format = render::fmt::None;
        bool mask_made = mask->create();
        expect(mask_made, "an R8 target texture");
        if (mask_made) {
            Camera* mask_cam = make_camera(-5, 2);
            mask_cam->target_texture = mask;
            mask_cam->background = {214.0f / 255.0f, 0, 0, 1};
            render::CameraHooks seen;
            int32_t drawn_into = -1;
            int value = -1;
            bool into_mask = false;
            seen.render_object = [&](Camera*) {
                render::RenderTexture* t = render::active_target();
                drawn_into = t ? t->color_format : -1;
                into_mask = t == mask;
                std::vector<uint8_t> px;
                value = t && render::read_back(t, 1, 1, 1, 1, px) && !px.empty() ? int(px[0]) : -1;
            };
            render::render_frame({mask_cam}, seen, "camera_hdr_test");
            expect(drawn_into == render::fmt::B10G11R11_UFloatPack32,
                   "R11G11B10 tier: an HDR camera with an R8 target draws its scene into the packed temporary");
            expect(value == 213, "its clear of 214/255 is stored as 213/255");
            mask_cam->allow_hdr = false;
            render::render_frame({mask_cam}, seen, "camera_hdr_test");
            expect(into_mask && value == 214, "an LDR camera draws 214 into the target");
            mask_cam->allow_hdr = true;
            tier.tier_hdr_mode = 1;
            render::render_frame({mask_cam}, seen, "camera_hdr_test");
            expect(drawn_into == render::fmt::R16G16B16A16_SFloat && value == 214, "FP16 tier: half float, 214");
            tier.tier_use_hdr = false;
            render::render_frame({mask_cam}, seen, "camera_hdr_test");
            expect(into_mask, "tier HDR off: straight into the target");
            tier.tier_use_hdr = true;
            tier.tier_hdr_mode = 2;
            mask->color_format = render::fmt::R16G16B16A16_SFloat;
            mask->create();
            render::render_frame({mask_cam}, seen, "camera_hdr_test");
            expect(into_mask, "R11G11B10 tier, a float target texture: straight into it");
            tier.tier_hdr_mode = 1;
            mask_cam->target_texture = nullptr;
            mask_cam->enabled = false;
        }

        // A screen camera without effects (a UI camera stacked over the frame): an HDR one draws into an HDR
        // temporary, the screen copied in when it clears depth only; an LDR one straight onto the screen.
        tier.tier_hdr_mode = 2;
        Camera* ui = make_camera(30, 3);
        render::CameraHooks seen;
        int32_t drawn_into = -2;
        seen.render_object = [&](Camera* c) {
            if (c != ui) return;
            render::RenderTexture* t = render::active_target();
            drawn_into = t ? t->color_format : -1;
        };
        render::render_frame({ui}, seen, "camera_hdr_test");
        expect(drawn_into == render::fmt::B10G11R11_UFloatPack32,
               "R11G11B10 tier: a depth-only screen camera without effects draws into the packed temporary");
        ui->clear_flags = 2;
        render::render_frame({ui}, seen, "camera_hdr_test");
        expect(drawn_into == render::fmt::B10G11R11_UFloatPack32, "and one that clears colour");
        ui->clear_flags = 4;
        render::render_frame({ui}, seen, "camera_hdr_test");
        expect(drawn_into == -1, "one that clears nothing: straight onto the screen");
        ui->clear_flags = 3;
        ui->rect = {0, 0, 0.5f, 1};
        render::render_frame({ui}, seen, "camera_hdr_test");
        expect(drawn_into == -1, "one covering part of the screen: straight onto the screen");
        ui->rect = {0, 0, 1, 1};
        ui->allow_hdr = false;
        render::render_frame({ui}, seen, "camera_hdr_test");
        expect(drawn_into == -1, "an LDR one: straight onto the screen");
        ui->allow_hdr = true;

        // Stacked over an effect camera (Amplify's, depth only), the effect's result stays in the packed buffer the
        // UI camera then draws into, instead of going to the screen and being copied back.
        Camera* fx = make_camera(20, 3);
        int32_t effect_out = -2;
        render::CameraHooks stack;
        stack.image_effect_count = [&](Camera* c) { return c == fx ? 1 : 0; };
        stack.image_effect = [&](Camera*, int, render::RenderTexture*, render::RenderTexture* out) {
            effect_out = out ? out->color_format : -1;
        };
        stack.render_object = seen.render_object;
        render::render_frame({fx, ui}, stack, "camera_hdr_test");
        expect(effect_out == render::fmt::B10G11R11_UFloatPack32 && drawn_into == render::fmt::B10G11R11_UFloatPack32,
               "R11G11B10 tier: an effect camera's result stays in the packed buffer a stacked HDR camera draws into");
        ui->allow_hdr = false;
        render::render_frame({fx, ui}, stack, "camera_hdr_test");
        expect(effect_out == -1 && drawn_into == -1, "under an LDR camera, the effect writes the screen");
        tier.tier_hdr_mode = 1;
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
