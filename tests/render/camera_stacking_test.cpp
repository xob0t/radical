// Camera stacking (render_frame's screen_accum path):
// - partial-rect cameras keep their pixel viewport instead of having it overwritten with the full buffer size;
// - partial-rect effects cameras render into a rect-sized temporary with a full-buffer viewport (no double-rect
//   squeezing), extract only their rect from screen_accum/back buffer when not clearing colour, and composite back
//   into screen_accum at their rect when a later screen_accum consumer follows;
// - screen_accum is flushed to the screen before a later camera that clears colour, or before an LDR camera that no
//   later consumer needs;
// - when allocating screen_accum for a first camera that does not clear colour, the back buffer is copied in (or the
//   buffer cleared) so a recycled pooled temporary's stale pixels are never exposed.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "scripting/icalls.h"
#include "test_runner.h"

#ifdef _WIN32
#include <windows.h>
#include <d3dcompiler.h>
#endif

namespace {

using namespace radical;

int g_failures = 0;
std::function<void()> g_after_cameras;

void on_after_cameras(const std::vector<Camera*>&, const render::CameraHooks&) {
    if (g_after_cameras) g_after_cameras();
}

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near_rect(const Rect& a, const Rect& b) {
    return std::fabs(a.x - b.x) < 1.0f && std::fabs(a.y - b.y) < 1.0f &&
           std::fabs(a.width - b.width) < 1.0f && std::fabs(a.height - b.height) < 1.0f;
}

Camera* make_camera(float depth, int clear_flags, bool allow_hdr, Rect rect = {0, 0, 1, 1}) {
    auto* go = new GameObject();
    go->add_component(new Transform());
    go->set_active_self(true);
    auto* c = new Camera();
    go->add_component(c);
    c->depth = depth;
    c->clear_flags = clear_flags;
    c->allow_hdr = allow_hdr;
    c->rect = rect;
    return c;
}

bool close_to(uint8_t a, int b) { return std::abs(int(a) - b) <= 2; }

bool read_rt_pixel(render::RenderTexture* rt, int x, int y, uint8_t out[4]) {
    std::vector<uint8_t> px;
    if (!rt || !render::read_back(rt, x, y, 1, 1, px) || px.size() < 4) return false;
    std::memcpy(out, px.data(), 4);
    return true;
}

bool read_backbuffer_pixel(gfx::Device* dev, int x, int y, uint8_t out[4]) {
    int w = 0, h = 0;
    dev->backbuffer_size(w, h);
    gfx::TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = gfx::Format::RGBA8;
    d.render_target = true;
    auto grab = dev->create_texture(d);
    if (!grab || !dev->copy_backbuffer(grab.get())) return false;
    std::vector<uint8_t> px;
    // Back buffer copy is stored top-down (row 0 = top); convert from Unity bottom-left y.
    int dy = h - 1 - y;
    if (!dev->read_pixels(grab.get(), x, dy, 1, 1, px) || px.size() < 4) return false;
    std::memcpy(out, px.data(), 4);
    return true;
}

// Builds a minimal working Hidden/BlitCopy ShaderData using d3dcompiler_47 on Windows so pixel-level blit tests run.
bool attach_blit_copy_programs(gfx::Device* dev, render::Shader* blit_copy) {
#ifdef _WIN32
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    if (!dc) return false;
    auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(dc, "D3DCompile")));
    if (!compile) return false;
    const char* vs_src =
        "cbuffer UnityPerDraw : register(b0) { float4x4 glstate_matrix_mvp; };"
        "struct In { float3 pos : POSITION; float3 uv : TEXCOORD0; };"
        "struct Out { float4 pos : SV_Position; float2 uv : TEXCOORD0; };"
        "Out main(In i) { Out o; o.pos = mul(glstate_matrix_mvp, float4(i.pos, 1)); o.uv = i.uv.xy; return o; }";
    const char* ps_src =
        "Texture2D _MainTex : register(t0);"
        "SamplerState sampler_MainTex : register(s0);"
        "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {"
        "  return _MainTex.Sample(sampler_MainTex, uv); }";
    ID3DBlob *vsb = nullptr, *psb = nullptr;
    bool built =
        SUCCEEDED(compile(vs_src, std::strlen(vs_src), nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, nullptr)) &&
        SUCCEEDED(compile(ps_src, std::strlen(ps_src), nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, nullptr));
    auto vsp = built ? dev->create_program(gfx::Stage::Vertex, vsb->GetBufferPointer(), vsb->GetBufferSize()) : nullptr;
    auto psp = built ? dev->create_program(gfx::Stage::Fragment, psb->GetBufferPointer(), psb->GetBufferSize()) : nullptr;
    if (vsb) vsb->Release();
    if (psb) psb->Release();
    if (!vsp || !psp) return false;

    auto sd = std::make_shared<render::ShaderData>();
    sd->name = "Hidden/BlitCopy";
    sd->ok = true;
    render::SubShader sub;
    render::ShaderPass pass;
    pass.state.ztest = {8, -1};  // Always
    pass.state.zwrite = {0, -1};
    pass.state.cull = {0, -1};   // Off

    render::ProgramVariant vv;
    vv.program = std::shared_ptr<gfx::Program>(std::move(vsp));
    render::CBLayout cb;
    cb.name = "UnityPerDraw";
    cb.slot = 0;
    cb.size = 64;
    render::CBParam mvp;
    mvp.name = "glstate_matrix_mvp";
    mvp.prop = render::property_id("glstate_matrix_mvp");
    mvp.offset = 0;
    mvp.rows = 4;
    mvp.columns = 4;
    mvp.matrix = true;
    cb.params.push_back(mvp);
    vv.cbs.push_back(cb);
    pass.vs.variants.push_back(std::move(vv));

    render::ProgramVariant pv;
    pv.program = std::shared_ptr<gfx::Program>(std::move(psp));
    render::TexBinding tb;
    tb.name = "_MainTex";
    tb.prop = render::property_id("_MainTex");
    tb.slot = 0;
    tb.sampler_slot = 0;
    tb.dim = 2;
    pv.textures.push_back(tb);
    pass.ps.variants.push_back(std::move(pv));

    sub.passes.push_back(std::move(pass));
    sd->subshaders.push_back(std::move(sub));
    blit_copy->data = std::move(sd);
    return true;
#else
    (void)dev;
    (void)blit_copy;
    return false;
#endif
}

}  // namespace

RADICAL_TEST_MAIN() {
    auto* blit_copy = new render::Shader();
    blit_copy->name = "Hidden/BlitCopy";

    gfx::Device* dev = render::device();
    if (!dev) {
        std::printf("SKIP no device\n");
        return 0;
    }
    const bool has_blit_copy = attach_blit_copy_programs(dev, blit_copy);

    int bb_w = 0, bb_h = 0;
    dev->backbuffer_size(bb_w, bb_h);
    const int half_w = int(std::lround(float(bb_w) * 0.5f));
    const Rect full_vp{0, 0, float(bb_w), float(bb_h)};
    const Rect right_vp{float(bb_w) * 0.5f, 0, float(bb_w) * 0.5f, float(bb_h)};
    const Rect half_full_vp{0, 0, float(half_w), float(bb_h)};

    auto& tier = const_cast<assets::Settings&>(assets::settings());
    tier.tier_use_hdr = true;
    tier.tier_hdr_mode = 2;  // R11G11B10

    // 1. cam0 HDR clear, cam1 HDR depth-only, cam2 LDR depth-only with rect {0.5, 0, 0.5, 1}.
    //    screen_accum must flush before cam2, and cam2 must keep its right-half viewport.
    {
        Camera* cam0 = make_camera(0, 2, true);
        Camera* cam1 = make_camera(1, 3, true);
        Camera* cam2 = make_camera(2, 3, false, {0.5f, 0, 0.5f, 1});
        render::RenderTexture *t0 = nullptr, *t1 = nullptr, *t2 = reinterpret_cast<render::RenderTexture*>(1);
        Rect vp0{}, vp1{}, vp2{};
        render::CameraHooks hooks;
        hooks.render_object = [&](Camera* c) {
            if (c == cam0) { t0 = render::active_target(); vp0 = render::pixel_viewport(); }
            if (c == cam1) { t1 = render::active_target(); vp1 = render::pixel_viewport(); }
            if (c == cam2) { t2 = render::active_target(); vp2 = render::pixel_viewport(); }
        };
        render::render_frame({cam0, cam1, cam2}, hooks, "camera_stacking_test");
        expect(t0 != nullptr && t0 == t1 && t0->color_format == render::fmt::B10G11R11_UFloatPack32,
               "cam0 and cam1 share the HDR screen_accum");
        expect(near_rect(vp0, full_vp) && near_rect(vp1, full_vp), "cam0 and cam1 use full viewport");
        expect(t2 == nullptr, "screen_accum flushes before trailing LDR cam2 (no later consumer)");
        expect(near_rect(vp2, right_vp), "trailing LDR cam2 keeps its {0.5, 0, 0.5, 1} viewport");
    }

    // 2. Partial-rect camera inside screen_accum when a later effect consumer DOES exist.
    {
        Camera* cam0 = make_camera(0, 2, true);
        Camera* cam1 = make_camera(1, 3, false, {0.5f, 0, 0.5f, 1});
        Camera* cam2 = make_camera(2, 3, true);
        render::RenderTexture *t0 = nullptr, *t1 = nullptr;
        Rect vp1{};
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam2 ? 1 : 0; };
        hooks.render_object = [&](Camera* c) {
            if (c == cam0) t0 = render::active_target();
            if (c == cam1) { t1 = render::active_target(); vp1 = render::pixel_viewport(); }
        };
        render::render_frame({cam0, cam1, cam2}, hooks, "camera_stacking_test");
        expect(t0 != nullptr && t1 == t0, "cam1 stays in screen_accum when a later effect camera consumes it");
        expect(near_rect(vp1, right_vp), "partial-rect cam1 keeps its viewport inside screen_accum");
    }

    // 3. Flush screen_accum before a later camera that clears colour (e.g. a partial-rect minimap).
    {
        Camera* cam0 = make_camera(0, 2, true);
        Camera* cam1 = make_camera(1, 3, true);
        Camera* cam2 = make_camera(2, 2, false, {0.5f, 0, 0.5f, 1});
        render::RenderTexture *t0 = nullptr, *t2 = reinterpret_cast<render::RenderTexture*>(1);
        Rect vp2{};
        render::CameraHooks hooks;
        hooks.render_object = [&](Camera* c) {
            if (c == cam0) t0 = render::active_target();
            if (c == cam2) { t2 = render::active_target(); vp2 = render::pixel_viewport(); }
        };
        render::render_frame({cam0, cam1, cam2}, hooks, "camera_stacking_test");
        expect(t0 != nullptr && t2 == nullptr, "screen_accum flushes before a later colour-clearing camera");
        expect(near_rect(vp2, right_vp), "later colour-clearing partial-rect camera keeps its viewport");
    }

    // 4. Stale red pooled RT must not leak when screen_accum is allocated for a first camera that does not clear colour.
    {
        render::RenderTexture* stale = render::get_temporary(
            bb_w, bb_h, render::fmt::B10G11R11_UFloatPack32, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        expect(stale && stale->create(), "allocated pooled RT to poison");
        if (stale && stale->color) {
            dev->set_render_target(stale->color.get(), stale->depth.get());
            dev->set_viewport(gfx::Viewport{0, 0, bb_w, bb_h});
            const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
            dev->clear(true, red, true, 0.0f, true, 0);
            dev->set_render_target(nullptr, nullptr);
            render::release_temporary(stale);
        }
        // Paint back buffer red (simulating a previous frame's back buffer); a non-clearing first camera must NOT
        // copy the previous frame's back buffer into screen_accum (avoids post-process feedback loops).
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport(gfx::Viewport{0, 0, bb_w, bb_h});
        const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        dev->clear(true, red, true, 0.0f, true, 0);

        Camera* cam0 = make_camera(0, 3, false);  // depth-only, does not clear colour
        Camera* cam1 = make_camera(1, 3, true);   // HDR depth-only consumer
        int red_ch = -1;
        render::RenderTexture* seen_accum = nullptr;
        render::CameraHooks hooks;
        hooks.render_object = [&](Camera* c) {
            if (c != cam0) return;
            seen_accum = render::active_target();
            uint8_t px[4];
            if (read_rt_pixel(seen_accum, bb_w / 2, bb_h / 2, px)) red_ch = int(px[0]);
        };
        render::render_frame({cam0, cam1}, hooks, "camera_stacking_test");
        expect(seen_accum != nullptr && seen_accum == stale, "screen_accum recycled the pooled RT");
        expect(red_ch == 0,
               "non-clearing first camera clears recycled screen_accum to zero (no stale RT or previous-frame feedback)");
    }

    // 5. Partial-rect effects camera with freshly allocated src (clears colour): src is rect-sized with full-buffer
    //    viewport, so the final Graphics.Blit(in, null) lands 1:1 in the camera rect without squeezing, leaving the
    //    rest of the back buffer intact.
    {
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport(gfx::Viewport{0, 0, bb_w, bb_h});
        const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        dev->clear(true, blue, true, 0.0f, true, 0);

        Camera* fx_cam = make_camera(0, 2, false, {0.5f, 0, 0.5f, 1});
        fx_cam->background = {0.0f, 1.0f, 0.0f, 1.0f};
        int src_w = 0, src_h = 0, in_w = 0, in_h = 0;
        Rect scene_vp{};
        render::RenderTexture* seen_out = reinterpret_cast<render::RenderTexture*>(1);
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == fx_cam ? 1 : 0; };
        hooks.render_object = [&](Camera* c) {
            if (c != fx_cam) return;
            render::RenderTexture* t = render::active_target();
            if (t) { src_w = t->width; src_h = t->height; }
            scene_vp = render::pixel_viewport();
        };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c != fx_cam) return;
            if (in) { in_w = in->width; in_h = in->height; }
            seen_out = out;
            render::blit(in, out, nullptr, -1);
        };
        bool ok_l = false, ok_rl = false, ok_rr = false;
        uint8_t left[4] = {}, right_l[4] = {}, right_r[4] = {};
        if (has_blit_copy) {
            g_after_cameras = [&]() {
                ok_l = read_backbuffer_pixel(dev, bb_w / 4, bb_h / 2, left);
                ok_rl = read_backbuffer_pixel(dev, bb_w * 5 / 8, bb_h / 2, right_l);
                ok_rr = read_backbuffer_pixel(dev, bb_w * 7 / 8, bb_h / 2, right_r);
            };
            render::RenderProbeHooks ph;
            ph.after_cameras = on_after_cameras;
            render::set_render_probe_hooks(ph);
        }
        render::render_frame({fx_cam}, hooks, "camera_stacking_test");
        render::set_render_probe_hooks({});
        g_after_cameras = nullptr;
        expect(src_w == half_w && src_h == bb_h, "partial-rect effects camera allocates rect-sized src");
        expect(near_rect(scene_vp, half_full_vp), "partial-rect effects camera renders with full src viewport");
        expect(in_w == half_w && in_h == bb_h && seen_out == nullptr,
               "partial-rect effects camera passes rect-sized src and null dst to OnRenderImage");
        if (has_blit_copy) {
            expect(ok_l && close_to(left[0], 0) && close_to(left[1], 0) && close_to(left[2], 255),
                   "partial-rect effects camera leaves left half of back buffer blue");
            expect(ok_rl && ok_rr && close_to(right_l[1], 255) && close_to(right_l[2], 0) &&
                       close_to(right_r[1], 255) && close_to(right_r[2], 0),
                   "partial-rect effects camera fills entire right half green without squeezing");

            // 5b. Non-clearing partial-rect effects camera (fresh src, no screen_accum) after an earlier camera drew
            //     to the back buffer this frame: extracts ONLY its right half (green, NOT the blue left half!),
            //     without exposing a poisoned pooled RT.
            auto* two_tone = new render::Texture2D();
            two_tone->width = 2;
            two_tone->height = 1;
            two_tone->filter = 0;  // Point
            two_tone->wrap_u = two_tone->wrap_v = 1;  // Clamp
            two_tone->pixels = {0, 0, 255, 255, 0, 255, 0, 255};  // left=blue, right=green

            render::RenderTexture* stale_half = render::get_temporary(
                half_w, bb_h, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
            if (stale_half && stale_half->create() && stale_half->color) {
                dev->set_render_target(stale_half->color.get(), stale_half->depth.get());
                dev->set_viewport(gfx::Viewport{0, 0, half_w, bb_h});
                const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                dev->clear(true, red, true, 0.0f, true, 0);
                dev->set_render_target(nullptr, nullptr);
                render::release_temporary(stale_half);
            }
            Camera* bg_cam = make_camera(0, 2, false);
            Camera* fx_nc = make_camera(1, 3, false, {0.5f, 0, 0.5f, 1});
            fx_nc->enabled = false;  // enabled after bg_cam draws directly to back buffer (no screen_accum)
            uint8_t nc_in[4] = {};
            bool got_nc = false;
            render::CameraHooks nc_hooks;
            nc_hooks.image_effect_count = [&](Camera* c) { return c == fx_nc ? 1 : 0; };
            nc_hooks.render_object = [&](Camera* c) {
                if (c == bg_cam) render::blit(two_tone, nullptr, nullptr, -1);
            };
            nc_hooks.post_render = [&](Camera* c) {
                if (c == bg_cam) fx_nc->enabled = true;
            };
            nc_hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
                if (c == fx_nc && in) got_nc = read_rt_pixel(in, in->width / 4, in->height / 2, nc_in);
                render::blit(in, out, nullptr, -1);
            };
            render::render_frame({bg_cam, fx_nc}, nc_hooks, "camera_stacking_test");
            expect(got_nc && close_to(nc_in[0], 0) && close_to(nc_in[1], 255) && close_to(nc_in[2], 0),
                   "non-clearing partial-rect effects camera copies only its back-buffer sub-rect (green, not blue or stale red)");
        }
    }

    // 6. Partial-rect non-clearing effects camera stacked on screen_accum (no later consumer):
    //    screen_accum must be cropped to the camera rect for src (not squeezed full-screen), and flushed so pixels
    //    outside the camera rect survive on the back buffer.
    {
        Camera* cam0 = make_camera(0, 2, false);  // clears full screen_accum to blue
        cam0->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* cam1 = make_camera(1, 3, false, {0.5f, 0, 0.5f, 1});  // partial-rect depth-only effect camera
        int in_w = 0, in_h = 0;
        Rect vp1{};
        render::RenderTexture* out1 = reinterpret_cast<render::RenderTexture*>(1);
        uint8_t in_sample[4] = {};
        bool sampled_in = false;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam1 ? 1 : 0; };
        hooks.render_object = [&](Camera* c) {
            if (c == cam1) vp1 = render::pixel_viewport();
        };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c != cam1) return;
            if (in) {
                in_w = in->width;
                in_h = in->height;
                sampled_in = read_rt_pixel(in, in->width / 4, in->height / 2, in_sample);
            }
            out1 = out;
            render::blit(in, out, nullptr, -1);
        };
        // Paint the back buffer RED first so we verify cam0's BLUE actually flushed to the left half!
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport(gfx::Viewport{0, 0, bb_w, bb_h});
        const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        dev->clear(true, red, true, 0.0f, true, 0);

        bool ok_l = false, ok_rl = false;
        uint8_t left[4] = {}, right_l[4] = {};
        if (has_blit_copy) {
            g_after_cameras = [&]() {
                ok_l = read_backbuffer_pixel(dev, bb_w / 4, bb_h / 2, left);
                ok_rl = read_backbuffer_pixel(dev, bb_w * 5 / 8, bb_h / 2, right_l);
            };
            render::RenderProbeHooks ph;
            ph.after_cameras = on_after_cameras;
            render::set_render_probe_hooks(ph);
        }
        render::render_frame({cam0, cam1}, hooks, "camera_stacking_test");
        render::set_render_probe_hooks({});
        g_after_cameras = nullptr;
        expect(in_w == half_w && in_h == bb_h && out1 == nullptr,
               "stacked partial-rect effect camera gets rect-sized src and null dst");
        expect(near_rect(vp1, half_full_vp), "stacked partial-rect effect camera uses full src viewport");
        if (has_blit_copy) {
            expect(sampled_in && close_to(in_sample[0], 0) && close_to(in_sample[2], 255),
                   "stacked partial-rect effect camera receives screen_accum contents in src");
            expect(ok_l && close_to(left[0], 0) && close_to(left[2], 255),
                   "screen_accum flushes left half to back buffer when partial-rect effect camera consumes right half");
            expect(ok_rl && close_to(right_l[0], 0) && close_to(right_l[2], 255),
                   "right half lands cleanly on back buffer");
        }
    }

    // 7. Partial-rect effects camera followed by a later full-screen screen_accum consumer:
    //    cam0 fills screen_accum BLUE; cam1 (right half, clears src GREEN, 1 effect) composites into screen_accum's
    //    right half without wiping the left half; cam2 (full-screen effect) receives BLUE on left and GREEN on right.
    {
        Camera* cam0 = make_camera(0, 2, false);
        cam0->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* cam1 = make_camera(1, 3, false, {0.5f, 0, 0.5f, 1});
        Camera* cam2 = make_camera(2, 3, false);
        int in1_w = 0, out1_w = 0, in2_w = 0;
        uint8_t c2_left[4] = {}, c2_rl[4] = {}, c2_rr[4] = {};
        bool got_c2 = false;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return (c == cam1 || c == cam2) ? 1 : 0; };
        hooks.render_object = [&](Camera* c) {
            if (c == cam1) {
                // Draw solid green across cam1's rect-sized src buffer.
                render::RenderTexture* s = render::active_target();
                if (s && s->color) {
                    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
                    dev->clear(true, green, false, 0, false, 0);
                }
            }
        };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == cam1) {
                in1_w = in ? in->width : 0;
                out1_w = out ? out->width : 0;
                render::blit(in, out, nullptr, -1);
            } else if (c == cam2) {
                in2_w = in ? in->width : 0;
                if (in) {
                    bool a = read_rt_pixel(in, bb_w / 4, bb_h / 2, c2_left);
                    bool b = read_rt_pixel(in, bb_w * 5 / 8, bb_h / 2, c2_rl);
                    bool d = read_rt_pixel(in, bb_w * 7 / 8, bb_h / 2, c2_rr);
                    got_c2 = a && b && d;
                }
                render::blit(in, out, nullptr, -1);
            }
        };
        render::render_frame({cam0, cam1, cam2}, hooks, "camera_stacking_test");
        expect(in1_w == half_w && out1_w == half_w,
               "partial-rect effect camera before a later consumer uses rect-sized in and out");
        expect(in2_w == bb_w, "later full-screen consumer receives full-screen screen_accum");
        if (has_blit_copy) {
            expect(got_c2 && close_to(c2_left[0], 0) && close_to(c2_left[1], 0) && close_to(c2_left[2], 255),
                   "later consumer sees cam0 blue preserved on left half of screen_accum");
            expect(got_c2 && close_to(c2_rl[1], 255) && close_to(c2_rl[2], 0) &&
                       close_to(c2_rr[1], 255) && close_to(c2_rr[2], 0),
                   "later consumer sees cam1 green across entire right half of screen_accum without squeezing");
        }
    }

    // 8. Verify sub-rect extraction from a two-colour screen_accum:
    //    cam0 fills screen_accum BLUE, cam1 (right half, effect) composites GREEN into right half of screen_accum,
    //    then cam2 (right half, non-clearing, effect, NO later consumer) extracts ONLY right half (GREEN, not BLUE!).
    if (has_blit_copy) {
        Camera* cam0 = make_camera(0, 2, false);
        cam0->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* cam1 = make_camera(1, 3, false, {0.5f, 0, 0.5f, 1});
        Camera* cam2 = make_camera(2, 3, false, {0.5f, 0, 0.5f, 1});
        uint8_t cam2_in_left[4] = {};
        bool got_cam2_in = false;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return (c == cam1 || c == cam2) ? 1 : 0; };
        hooks.render_object = [&](Camera* c) {
            if (c == cam1) {
                const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
                dev->clear(true, green, false, 0, false, 0);
            }
        };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == cam2 && in) got_cam2_in = read_rt_pixel(in, in->width / 4, in->height / 2, cam2_in_left);
            render::blit(in, out, nullptr, -1);
        };
        bool ok_l = false, ok_rl = false, ok_rr = false;
        uint8_t bb_left[4] = {}, bb_rl[4] = {}, bb_rr[4] = {};
        g_after_cameras = [&]() {
            ok_l = read_backbuffer_pixel(dev, bb_w / 4, bb_h / 2, bb_left);
            ok_rl = read_backbuffer_pixel(dev, bb_w * 5 / 8, bb_h / 2, bb_rl);
            ok_rr = read_backbuffer_pixel(dev, bb_w * 7 / 8, bb_h / 2, bb_rr);
        };
        render::RenderProbeHooks ph;
        ph.after_cameras = on_after_cameras;
        render::set_render_probe_hooks(ph);
        render::render_frame({cam0, cam1, cam2}, hooks, "camera_stacking_test");
        render::set_render_probe_hooks({});
        g_after_cameras = nullptr;
        expect(got_cam2_in && close_to(cam2_in_left[0], 0) && close_to(cam2_in_left[1], 255) && close_to(cam2_in_left[2], 0),
               "partial-rect effect camera extracts only its right-half sub-rect (green, not blue left half)");
        expect(ok_l && close_to(bb_left[0], 0) && close_to(bb_left[1], 0) && close_to(bb_left[2], 255),
               "back buffer left half stays blue after two-half partial-rect effect chain");
        expect(ok_rl && ok_rr && close_to(bb_rl[1], 255) && close_to(bb_rl[2], 0) &&
                   close_to(bb_rr[1], 255) && close_to(bb_rr[2], 0),
               "back buffer right half stays green without squeezing");
    }

    // 9. Odd back-buffer sizes and side-by-side fractional rects: snapping clamped normalized edges in camera_pixel_rect
    //    ensures cameras sharing a normalized edge share the exact boundary pixel (and Camera.pixelRect/pixelWidth/
    //    aspect, viewports, temporary target sizes, and sub-rect UVs all agree with no half-texel bleed across the seam).
    {
        dev->resize(127, 65);
        int ow = 0, oh = 0;
        dev->backbuffer_size(ow, oh);
        expect(ow == 127 && oh == 65, "odd back buffer resized to 127x65");

        // 9a. Two side-by-side halves at rect.x = 0.5 on width 127: [0, 64) (w=64) and [64, 127) (w=63).
        Camera* left_cam = make_camera(0, 2, false, {0.0f, 0.0f, 0.5f, 1.0f});
        left_cam->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* right_cam = make_camera(1, 2, false, {0.5f, 0.0f, 0.5f, 1.0f});
        right_cam->background = {0.0f, 1.0f, 0.0f, 1.0f};
        Camera* post_cam = make_camera(2, 3, false);  // full-screen screen_accum consumer

        Rect left_vp{};
        int right_in_w = 0, right_in_h = 0, right_out_w = 0;
        uint8_t seam_l[4] = {}, seam_r[4] = {}, right_edge[4] = {};
        bool got_seam = false;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return (c == right_cam || c == post_cam) ? 1 : 0; };
        hooks.render_object = [&](Camera* c) {
            if (c == left_cam) left_vp = render::pixel_viewport();
        };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == right_cam) {
                right_in_w = in ? in->width : 0;
                right_in_h = in ? in->height : 0;
                right_out_w = out ? out->width : 0;
            } else if (c == post_cam && in) {
                bool a = read_rt_pixel(in, 63, oh / 2, seam_l);
                bool b = read_rt_pixel(in, 64, oh / 2, seam_r);
                bool d = read_rt_pixel(in, 126, oh / 2, right_edge);
                got_seam = a && b && d;
            }
            render::blit(in, out, nullptr, -1);
        };
        render::render_frame({left_cam, right_cam, post_cam}, hooks, "camera_stacking_test");
        expect(int(left_vp.x) == 0 && int(left_vp.width) == 64 && int(left_vp.height) == 65,
               "odd width 127: left half snaps to [0, 64)");
        expect(right_in_w == 63 && right_in_h == 65 && right_out_w == 63,
               "odd width 127: right half effect src/out snaps to width 63 ([64, 127), no overflow)");
        if (has_blit_copy) {
            expect(got_seam && close_to(seam_l[0], 0) && close_to(seam_l[1], 0) && close_to(seam_l[2], 255),
                   "odd width 127: pixel 63 at seam is pure blue");
            expect(got_seam && close_to(seam_r[0], 0) && close_to(seam_r[1], 255) && close_to(seam_r[2], 0),
                   "odd width 127: pixel 64 at seam is pure green (no gap or bleed)");
            expect(got_seam && close_to(right_edge[1], 255) && close_to(right_edge[2], 0),
                   "odd width 127: rightmost pixel 126 is green");
        }

        // 9b. Non-clearing right-half effect camera extracting [64, 127) from 127x65 screen_accum:
        //     its leftmost texel (x=0) must sample pure green pixel 64 without half-texel blue bleed from pixel 63.
        if (has_blit_copy) {
            Camera* bg_l = make_camera(0, 2, false, {0.0f, 0.0f, 0.5f, 1.0f});
            bg_l->background = {0.0f, 0.0f, 1.0f, 1.0f};
            Camera* bg_r = make_camera(1, 2, false, {0.5f, 0.0f, 0.5f, 1.0f});
            bg_r->background = {0.0f, 1.0f, 0.0f, 1.0f};
            Camera* fx_r = make_camera(2, 3, false, {0.5f, 0.0f, 0.5f, 1.0f});
            uint8_t first_texel[4] = {};
            bool got_first = false;
            int fx_w = 0;
            render::CameraHooks h2;
            h2.image_effect_count = [&](Camera* c) { return c == fx_r ? 1 : 0; };
            h2.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
                if (c == fx_r && in) {
                    fx_w = in->width;
                    got_first = read_rt_pixel(in, 0, in->height / 2, first_texel);
                }
                render::blit(in, out, nullptr, -1);
            };
            render::render_frame({bg_l, bg_r, fx_r}, h2, "camera_stacking_test");
            expect(fx_w == 63, "odd width 127: non-clearing right-half extract gets width 63");
            expect(got_first && close_to(first_texel[0], 0) && close_to(first_texel[1], 255) &&
                       close_to(first_texel[2], 0),
                   "odd width 127: extracted sub-rect texel 0 is pure green (no half-texel bleed from pixel 63)");
        }

        // 9c. Three side-by-side fractional thirds sharing normalized edges 0.334 and 0.668 on width 100:
        //     [0, 33), [33, 67), [67, 100) — exact shared boundaries with no gap or overlap.
        dev->resize(100, 64);
        Camera* t0 = make_camera(0, 2, false, {0.0f, 0.0f, 0.334f, 1.0f});
        Camera* t1 = make_camera(1, 2, false, {0.334f, 0.0f, 0.334f, 1.0f});
        Camera* t2 = make_camera(2, 2, false, {0.668f, 0.0f, 0.332f, 1.0f});
        Rect vp_t0{}, vp_t1{}, vp_t2{};
        render::CameraHooks h3;
        h3.render_object = [&](Camera* c) {
            if (c == t0) vp_t0 = render::pixel_viewport();
            else if (c == t1) vp_t1 = render::pixel_viewport();
            else if (c == t2) vp_t2 = render::pixel_viewport();
        };
        render::render_frame({t0, t1, t2}, h3, "camera_stacking_test");
        expect(int(vp_t0.x) == 0 && int(vp_t0.width) == 33 && int(vp_t1.x) == 33 && int(vp_t1.width) == 34 &&
                   int(vp_t2.x) == 67 && int(vp_t2.width) == 33,
               "three fractional thirds sharing normalized edges tile [0,33), [33,67), [67,100)");

        // 9d. Non-zero left origin {0.05, 0, 0.45, 1} beside {0.5, 0, 0.5, 1} on odd width 127:
        //     snapping from (x0*w, (x0+w)*w) directly yields [6, 64) and [64, 127) (whereas reconstructing
        //     x0*w + (x1-x0)*w yields 6.35 + 57.15 = 63.4999962 -> 63, leaving a 1-px gap at column 63).
        //     Also verifies Camera.pixelWidth/pixelHeight/scaledPixelWidth/scaledPixelHeight/pixelRect/aspect match.
        dev->resize(127, 65);
        Camera* nz_left = make_camera(0, 2, false, {0.05f, 0.0f, 0.45f, 1.0f});
        nz_left->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* nz_right = make_camera(1, 2, false, {0.5f, 0.0f, 0.5f, 1.0f});
        nz_right->background = {0.0f, 1.0f, 0.0f, 1.0f};
        Camera* nz_post = make_camera(2, 3, false);

        const Rect pr_l = render::camera_pixel_rect(nz_left);
        const Rect pr_r = render::camera_pixel_rect(nz_right);
        expect(pr_l.x == 6.0f && pr_l.y == 0.0f && pr_l.width == 58.0f && pr_l.height == 65.0f,
               "odd width 127: camera_pixel_rect({0.05, 0, 0.45, 1}) snaps to [6, 64) (width 58)");
        expect(pr_r.x == 64.0f && pr_r.y == 0.0f && pr_r.width == 63.0f && pr_r.height == 65.0f,
               "odd width 127: camera_pixel_rect({0.5, 0, 0.5, 1}) snaps to [64, 127) (width 63)");
        expect(std::fabs(render::camera_aspect(nz_left) - 58.0f / 65.0f) < 1e-6f,
               "odd width 127: camera_aspect uses snapped rect width/height (58/65)");

        using GetIntFn = int32_t (*)(intptr_t);
        using GetFloatFn = float (*)(intptr_t);
        using GetRectFn = void (*)(intptr_t, Rect*);
        auto* fn_pw = reinterpret_cast<GetIntFn>(icalls::registered_for_test("UnityEngine.Camera::get_pixelWidth_Injected(System.IntPtr)"));
        auto* fn_ph = reinterpret_cast<GetIntFn>(icalls::registered_for_test("UnityEngine.Camera::get_pixelHeight_Injected(System.IntPtr)"));
        auto* fn_spw = reinterpret_cast<GetIntFn>(icalls::registered_for_test("UnityEngine.Camera::get_scaledPixelWidth_Injected(System.IntPtr)"));
        auto* fn_sph = reinterpret_cast<GetIntFn>(icalls::registered_for_test("UnityEngine.Camera::get_scaledPixelHeight_Injected(System.IntPtr)"));
        auto* fn_pr = reinterpret_cast<GetRectFn>(icalls::registered_for_test("UnityEngine.Camera::get_pixelRect_Injected(System.IntPtr,UnityEngine.Rect&)"));
        auto* fn_asp = reinterpret_cast<GetFloatFn>(icalls::registered_for_test("UnityEngine.Camera::get_aspect_Injected(System.IntPtr)"));
        expect(fn_pw && fn_ph && fn_spw && fn_sph && fn_pr && fn_asp, "Camera pixel geometry icalls registered");
        if (fn_pw && fn_ph && fn_spw && fn_sph && fn_pr && fn_asp) {
            const intptr_t lp = reinterpret_cast<intptr_t>(nz_left);
            const intptr_t rp = reinterpret_cast<intptr_t>(nz_right);
            Rect icall_pr{};
            fn_pr(lp, &icall_pr);
            expect(fn_pw(lp) == 58 && fn_ph(lp) == 65 && fn_spw(lp) == 58 && fn_sph(lp) == 65 &&
                       icall_pr.x == 6.0f && icall_pr.y == 0.0f && icall_pr.width == 58.0f && icall_pr.height == 65.0f &&
                       std::fabs(fn_asp(lp) - 58.0f / 65.0f) < 1e-6f,
                   "Camera pixelWidth/pixelHeight/scaledPixel*/pixelRect/aspect icalls match snapped [6, 64)");
            expect(fn_pw(rp) == 63 && fn_spw(rp) == 63,
                   "Camera pixelWidth/scaledPixelWidth icalls match snapped [64, 127)");
        }

        uint8_t nz_col63[4] = {}, nz_col64[4] = {};
        bool got_nz_seam = false;
        render::CameraHooks h4;
        h4.image_effect_count = [&](Camera* c) { return c == nz_post ? 1 : 0; };
        h4.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == nz_post && in) {
                bool a = read_rt_pixel(in, 63, oh / 2, nz_col63);
                bool b = read_rt_pixel(in, 64, oh / 2, nz_col64);
                got_nz_seam = a && b;
            }
            render::blit(in, out, nullptr, -1);
        };
        render::render_frame({nz_left, nz_right, nz_post}, h4, "camera_stacking_test");
        if (has_blit_copy) {
            expect(got_nz_seam && close_to(nz_col63[0], 0) && close_to(nz_col63[1], 0) && close_to(nz_col63[2], 255),
                   "odd width 127 non-zero origin: column 63 is pure blue (no 1-px gap at seam)");
            expect(got_nz_seam && close_to(nz_col64[0], 0) && close_to(nz_col64[1], 255) && close_to(nz_col64[2], 0),
                   "odd width 127 non-zero origin: column 64 is pure green");
        }
    }

    // 10. Screen-edge and partially off-screen camera rects: clamped edges snap cleanly to [0, bw] x [0, bh].
    {
        dev->resize(127, 65);
        // Top-right corner extending past 1.0: clamped to [0.75, 1.0] x [0.75, 1.0] -> [95, 127) x [49, 65) (32x16).
        Camera* base = make_camera(0, 2, false);
        base->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* tr_edge = make_camera(1, 2, false, {0.75f, 0.75f, 0.5f, 0.5f});
        tr_edge->background = {0.0f, 1.0f, 0.0f, 1.0f};
        // Bottom-left corner starting at negative x/y: clamped to [0, 0.25] x [0, 0.25] -> [0, 32) x [0, 16) (32x16).
        Camera* bl_edge = make_camera(2, 2, false, {-0.25f, -0.25f, 0.5f, 0.5f});
        bl_edge->background = {1.0f, 0.0f, 0.0f, 1.0f};
        Camera* consumer = make_camera(3, 3, false);

        int tr_w = 0, tr_h = 0, bl_w = 0, bl_h = 0;
        uint8_t p_tr_in[4] = {}, p_tr_out[4] = {}, p_bl_in[4] = {}, p_bl_out[4] = {};
        bool got_edges = false;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return (c == tr_edge || c == bl_edge || c == consumer) ? 1 : 0; };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == tr_edge && in) {
                tr_w = in->width;
                tr_h = in->height;
            } else if (c == bl_edge && in) {
                bl_w = in->width;
                bl_h = in->height;
            } else if (c == consumer && in) {
                bool a = read_rt_pixel(in, 95, 49, p_tr_in);
                bool b = read_rt_pixel(in, 94, 49, p_tr_out);
                bool d = read_rt_pixel(in, 0, 0, p_bl_in);
                bool e = read_rt_pixel(in, 32, 0, p_bl_out);
                got_edges = a && b && d && e;
            }
            render::blit(in, out, nullptr, -1);
        };
        render::render_frame({base, tr_edge, bl_edge, consumer}, hooks, "camera_stacking_test");
        expect(tr_w == 32 && tr_h == 16, "screen-edge top-right rect clamped & snapped to 32x16");
        expect(bl_w == 32 && bl_h == 16, "screen-edge negative-origin bottom-left rect clamped & snapped to 32x16");
        if (has_blit_copy) {
            expect(got_edges && close_to(p_tr_in[1], 255) && close_to(p_tr_in[2], 0),
                   "top-right edge rect composites green at (95, 49)");
            expect(got_edges && close_to(p_tr_out[1], 0) && close_to(p_tr_out[2], 255),
                   "pixel (94, 49) just outside top-right edge rect stays blue");
            expect(got_edges && close_to(p_bl_in[0], 255) && close_to(p_bl_in[2], 0),
                   "bottom-left edge rect composites red at (0, 0)");
            expect(got_edges && close_to(p_bl_out[0], 0) && close_to(p_bl_out[2], 255),
                   "pixel (32, 0) just outside bottom-left edge rect stays blue");
        }
    }

    // 11. No-copy device (Device::grabs() == false, e.g. GXM): init_temp_from_screen clears recycled temporaries
    //     to transparent black instead of exposing stale pixels, and standalone HDR cameras fall back cleanly.
    {
        dev->resize(bb_w, bb_h);
        gfx::g_grabs_disabled_for_test = true;
        expect(!dev->grabs(), "g_grabs_disabled_for_test=true makes dev->grabs() report false");

        // 11a. Non-clearing partial-rect effect camera after direct back-buffer draw: recycled temporary must be zeroed.
        render::RenderTexture* stale_half = render::get_temporary(
            half_w, bb_h, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        if (stale_half && stale_half->create() && stale_half->color) {
            dev->set_render_target(stale_half->color.get(), stale_half->depth.get());
            dev->set_viewport(gfx::Viewport{0, 0, half_w, bb_h});
            const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
            dev->clear(true, red, true, 0.0f, true, 0);
            dev->set_render_target(nullptr, nullptr);
            render::release_temporary(stale_half);
        }
        Camera* bg = make_camera(0, 2, false);
        bg->background = {0.0f, 0.0f, 1.0f, 1.0f};
        Camera* fx = make_camera(1, 3, false, {0.5f, 0, 0.5f, 1});
        fx->enabled = false;
        uint8_t fx_px[4] = {99, 99, 99, 99};
        bool got_fx = false;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == fx ? 1 : 0; };
        hooks.post_render = [&](Camera* c) {
            if (c == bg) fx->enabled = true;
        };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == fx && in) got_fx = read_rt_pixel(in, in->width / 2, in->height / 2, fx_px);
            render::blit(in, out, nullptr, -1);
        };
        render::render_frame({bg, fx}, hooks, "camera_stacking_test");
        expect(got_fx && fx_px[0] == 0 && fx_px[1] == 0 && fx_px[2] == 0 && fx_px[3] == 0,
               "grabs()==false: non-clearing partial-rect effect camera clears stale temporary to zero");

        // 11b. Standalone HDR camera (no effects) skips HDR temporary when grabs()==false and draws directly to screen.
        Camera* hdr_cam = make_camera(0, 3, true);
        render::RenderTexture* hdr_scene = reinterpret_cast<render::RenderTexture*>(1);
        render::CameraHooks hdr_hooks;
        hdr_hooks.render_object = [&](Camera* c) {
            if (c == hdr_cam) hdr_scene = render::active_target();
        };
        render::render_frame({hdr_cam}, hdr_hooks, "camera_stacking_test");
        expect(hdr_scene == nullptr, "grabs()==false: standalone HDR camera draws straight to back buffer");

        gfx::g_grabs_disabled_for_test = false;
        expect(dev->grabs(), "g_grabs_disabled_for_test=false restores dev->grabs()");
    }

    // 12. CameraHooks::pre_cull ordering and mid-callback cancellation:
    //     pre_cull fires before pre_render/render_object/post_render with render::current_camera() set,
    //     and disabling a camera inside pre_cull skips the rest of that camera without affecting later cameras.
    {
        Camera* c_ok = make_camera(0, 2, false);
        Camera* c_skip = make_camera(1, 2, false);
        Camera* c_after = make_camera(2, 2, false);
        std::vector<int> events;
        Camera* cur_in_pre_cull = nullptr;
        render::CameraHooks hooks;
        hooks.pre_cull = [&](Camera* c) {
            if (c == c_ok) {
                cur_in_pre_cull = render::current_camera();
                events.push_back(1);
            } else if (c == c_skip) {
                events.push_back(10);
                c->enabled = false;
            } else if (c == c_after) {
                events.push_back(20);
            }
        };
        hooks.pre_render = [&](Camera* c) {
            if (c == c_ok) events.push_back(2);
            else if (c == c_skip) events.push_back(11);
            else if (c == c_after) events.push_back(21);
        };
        hooks.render_object = [&](Camera* c) {
            if (c == c_ok) events.push_back(3);
            else if (c == c_skip) events.push_back(12);
            else if (c == c_after) events.push_back(22);
        };
        hooks.post_render = [&](Camera* c) {
            if (c == c_ok) events.push_back(4);
            else if (c == c_skip) events.push_back(13);
            else if (c == c_after) events.push_back(23);
        };
        render::render_frame({c_ok, c_skip, c_after}, hooks, "camera_stacking_test");
        const std::vector<int> expected = {1, 2, 3, 4, 10, 20, 21, 22, 23};
        expect(cur_in_pre_cull == c_ok, "render::current_camera() is set during CameraHooks::pre_cull");
        expect(events == expected,
               "CameraHooks::pre_cull runs before pre_render/render_object/post_render and disabling in pre_cull skips render");
        expect(render::current_camera() == nullptr, "render::current_camera() is cleared after render_frame");
    }

    // 13. An empty camera with a skybox. Reuse the test's unlit MVP shader with a solid green texture.
    if (has_blit_copy) {
        auto* cam = make_camera(0, 1, false);
        cam->culling_mask = 0;
        cam->background = {0, 0, 1, 1};
        cam->near_clip = 10;
        cam->far_clip = 20;
        cam->orthographic = false;
        cam->field_of_view = 110;
        auto* target = render::get_temporary(64, 32, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt,
                                             1, 1, 0, 2, 1);
        cam->target_texture = target;
        render::RenderSettings settings;
        render::Texture2D green;
        green.reinitialize(1, 1, false, 0xff00ff00);
        render::Material mat;
        mat.shader = blit_copy;
        mat.props.set_texture(render::property_id("_MainTex"), &green);
        settings.skybox_id = mat.instance_id;
        auto is_color = [&](int channel) {
            uint8_t px[4];
            for (int x : {0, 32, 63})
                for (int y : {0, 16, 31})
                    if (!read_rt_pixel(target, x, y, px) || px[channel] != 255 || px[(channel + 1) % 3] ||
                        px[(channel + 2) % 3]) return false;
            return true;
        };
        render::render_frame({cam}, {}, "camera_stacking_test");
        expect(is_color(1), "empty frame camera draws sky across wide view despite distant near plane");
        cam->clear_flags = 2;
        render::render_camera_scene(cam);
        expect(is_color(2), "SolidColor ignores the scene skybox");
        for (int flag : {3, 4}) {
            cam->clear_flags = flag;
            render::render_camera_scene(cam);
            expect(is_color(2), "Depth and Nothing retain the preceding colour with a skybox assigned");
        }
        cam->clear_flags = 1;
        cam->orthographic = true;
        render::render_camera_scene(cam);
        expect(is_color(1), "orthographic Camera.Render draws sky with no visible layers");
        mat.shader = nullptr;
        render::render_camera_scene(cam);
        expect(is_color(2), "unusable skybox material leaves the background colour");
        cam->target_texture = nullptr;
        render::release_temporary(target);
    }

    // 14. A pass-through image effect must preserve the target's depth across camera boundaries.
    if (has_blit_copy) {
        using namespace render;
        Shader solid;
        solid.data = std::make_shared<ShaderData>(*blit_copy->data);
        auto& pass = solid.data->subshaders[0].passes[0];
        pass.state.ztest = {4, -1};  // LEqual
        pass.state.zwrite = {1, -1};
        Material mat;
        mat.shader = &solid;
        Texture2D red, green, blue;
        red.reinitialize(1, 1, false, 0xff0000ff);
        green.reinitialize(1, 1, false, 0xff00ff00);
        blue.reinitialize(1, 1, false, 0xffff0000);
        auto quad = [&](Texture2D& tex, float width, float distance) {
            mat.props.set_texture(property_id("_MainTex"), &tex);
            set_pass(&mat, 0);
            gl_push_matrix();
            gl_load_ortho();
            gl_begin(7);
            gl_vertex(0, 0, -distance);
            gl_vertex(width, 0, -distance);
            gl_vertex(width, 1, -distance);
            gl_vertex(0, 1, -distance);
            gl_end();
            gl_pop_matrix();
        };
        auto temp = [](int depth) { return get_temporary(16, 16, fmt::R8G8B8A8_UNorm, depth, 1, 1, 0, 2, 1); };
        auto* target = temp(fmt::D24_UNorm_S8_UInt);
        auto* near_cam = make_camera(0, 2, false);
        auto* middle = make_camera(1, 4, false);
        auto* far_cam = make_camera(2, 4, false);
        near_cam->background = {0, 0, 1, 1};
        CameraHooks hooks;
        hooks.render_object = [&](Camera* cam) {
            if (cam == near_cam) quad(red, 0.5f, 1);
            if (cam == middle) quad(green, 1, 3);
            if (cam == far_cam) quad(blue, 1, 5);
        };
        hooks.image_effect = [](Camera*, int, RenderTexture* src, RenderTexture* dst) { blit(src, dst, nullptr, -1); };
        auto check = [&](Camera* effect, int left_channel, int right_channel, const char* what) {
            for (auto* cam : {near_cam, middle, far_cam}) cam->target_texture = target;
            hooks.image_effect_count = [effect](Camera* cam) { return cam == effect ? 1 : 0; };
            render_frame({near_cam, middle, far_cam}, hooks, "camera_stacking_test");
            uint8_t left[4]{}, right[4]{};
            expect(read_rt_pixel(target, 4, 8, left) && read_rt_pixel(target, 12, 8, right) &&
                   left[left_channel] == 255 && right[right_channel] == 255, what);
        };
        for (float z : {0.0f, 1.0f}) {
            // Neither extreme of a previous user's depth buffer should affect the middle camera.
            auto* stale = temp(fmt::D24_UNorm_S8_UInt);
            set_active_target(stale);
            gl_clear(true, true, {1, 0, 1, 1}, z);
            set_active_target(nullptr);
            release_temporary(stale);
            middle->clear_flags = 4;
            check(middle, 0, 1, "Nothing sees preceding depth and leaves its own writes for the last camera");
            check(near_cam, 0, 1, "the first camera's effect leaves depth for the second camera");
            middle->clear_flags = 3;
            check(middle, 1, 1, "Depth clears the target's near occluder before drawing green");
        }
        release_temporary(target);
        target = temp(fmt::D16_UNorm);
        middle->clear_flags = 4;
        check(middle, 0, 1, "ordinary effects share D16 target depth");
        middle->allow_hdr = true;
        // An HDR camera converting into an 8-bit target uses a separate depth surface.
        auto* hdr = get_temporary(16, 16, camera_effect_format(middle), fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        set_active_target(hdr);
        gl_clear(true, true, {1, 0, 1, 1}, 0);
        set_active_target(nullptr);
        release_temporary(hdr);
        check(nullptr, 1, 2, "HDR conversion ignores pooled depth and leaves the D16 target depth intact");
        check(middle, 1, 2, "HDR conversion with an effect also leaves target depth intact");
        release_temporary(target);
        middle->allow_hdr = false;
        target = temp(fmt::None);
        expect(!target->depth, "a colour-only temporary returns to the pool without camera depth");
        check(middle, 2, 2, "a depthless target has no occlusion between cameras");

        // Force an observable colour change. A pass-through alone could miss a missing final copy.
        for (int count : {1, 2}) {
            int calls = 0;
            hooks.image_effect_count = [count](Camera*) { return count; };
            hooks.image_effect = [&](Camera*, int i, RenderTexture* src, RenderTexture* dst) {
                ++calls;
                expect(src != dst && (i == 0 ? src == target && dst && !dst->depth : dst == target),
                       "the first effect reads the target and the second writes it");
                if (i == 0) blit(&red, dst, nullptr, -1);
                else blit(src, dst, nullptr, -1);
            };
            render_frame({middle}, hooks, "camera_stacking_test");
            uint8_t pixel[4]{};
            expect(calls == count && read_rt_pixel(target, 12, 8, pixel) && pixel[0] == 255 && !pixel[1] && !pixel[2],
                   "the effect result reaches the original target");
        }
        for (auto* cam : {near_cam, middle, far_cam}) cam->target_texture = nullptr;
        release_temporary(target);
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
