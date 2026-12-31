// Deferred identity Graphics.Blit(src, dst) elision and OnRenderImage chain handoff:
// - PostProcessLayer pattern (Blit(temp, dst); ReleaseTemporary(temp)): zero Hidden/BlitCopy draw, zero extra
//   color texture allocation, preserves dst depth attachment and exact pixel values;
// - Multi-effect OnRenderImage chains (2 & 3 effects) with pass-throughs and final direct-to-screen (dst == null),
//   both full-screen and partial-rect viewports, releasing own_src immediately after effect 0;
// - Single-effect camera.targetTexture (copy_back == src): pass-through cancels both blits (0 draws, 0 temp RT
//   GPU alloc), real effect hands off final_out->color into target while preserving target depth;
// - Full Unity-faithful fallbacks: read_back(dst) before release flushes, mutating src via GL.Clear before release
//   flushes, post-handoff GL.Clear syncs dirty target, Internal_BlitMaterial5(set_rt=false) preserves active target
//   and still hands off, double overwrite cancels first blit, format/size/material mismatches never defer,
//   IsCreated/Release/GetColorBuffer interact cleanly, no-op OnRenderImage without Blit is safe;
// - Non-HDR counting device (Vita model): verifies exact 0 BlitCopy draws and 0 extra color allocations.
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

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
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
    int dy = h - 1 - y;
    if (!dev->read_pixels(grab.get(), x, dy, 1, 1, px) || px.size() < 4) return false;
    std::memcpy(out, px.data(), 4);
    return true;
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

// Counting non-HDR device (Vita model) to assert exact GPU draw and color-texture creation counts.
class CountingNonHdrDevice final : public gfx::Device {
public:
    int draw_count = 0;
    int color_rt_creates = 0;
    int depth_rt_creates = 0;
    gfx::Texture* bound_color = nullptr;

    bool hdr_targets() const override { return false; }
    bool texture_supported(const gfx::TextureDesc& d) const override {
        return d.format != gfx::Format::RG11B10F;
    }
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        if (desc.render_target) {
            if (gfx::is_depth(desc.format)) depth_rt_creates++;
            else color_rt_creates++;
        }
        auto t = std::make_unique<gfx::Texture>();
        t->desc = desc;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void*, gfx::BufferUsage) override {
        auto b = std::make_unique<gfx::Buffer>();
        b->kind = kind;
        b->size = size;
        return b;
    }
    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t, const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture* color, gfx::Texture*) override { bound_color = color; }
    void target_size(int& w, int& h) const override {
        if (bound_color) {
            w = bound_color->desc.width;
            h = bound_color->desc.height;
        } else {
            w = 960;
            h = 544;
        }
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override { draw_count++; }
    void backbuffer_size(int& w, int& h) const override { w = 960; h = 544; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

void clear_rt(gfx::Device* dev, render::RenderTexture* rt, float r, float g, float b, float a) {
    render::set_active_target(rt);
    const float col[4] = {r, g, b, a};
    dev->clear(true, col, false, 0.0f, false, 0);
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
    if (!has_blit_copy) {
        std::printf("SKIP no d3dcompiler for Hidden/BlitCopy\n");
        return 0;
    }

    auto blit_mat5 = icall<void (*)(intptr_t, intptr_t, intptr_t, int32_t, bool)>(
        "UnityEngine.Graphics::Internal_BlitMaterial5_Injected(System.IntPtr,System.IntPtr,System.IntPtr,System.Int32,System.Boolean)");
    auto is_created_icall = icall<bool (*)(intptr_t)>("UnityEngine.RenderTexture::IsCreated_Injected(System.IntPtr)");
    auto release_icall = icall<void (*)(intptr_t)>("UnityEngine.RenderTexture::Release_Injected(System.IntPtr)");
    auto set_width_icall = icall<void (*)(intptr_t, int32_t)>("UnityEngine.RenderTexture::set_width_Injected(System.IntPtr,System.Int32)");
    auto set_height_icall = icall<void (*)(intptr_t, int32_t)>("UnityEngine.RenderTexture::set_height_Injected(System.IntPtr,System.Int32)");
    struct RenderBuffer { int32_t id; uintptr_t tok; };
    auto get_color_buf = icall<void (*)(intptr_t, RenderBuffer*)>(
        "UnityEngine.RenderTexture::GetColorBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)");
    if (!blit_mat5 || !is_created_icall || !release_icall || !set_width_icall || !set_height_icall || !get_color_buf)
        return 1;

    int bb_w = 0, bb_h = 0;
    dev->backbuffer_size(bb_w, bb_h);

    auto& tier = const_cast<assets::Settings&>(assets::settings());
    tier.tier_use_hdr = false;  // Keep LDR for crisp exact-byte RGB checks unless testing HDR explicitly.

    // 1. PostProcessLayer pattern: Blit(temp, dst); ReleaseTemporary(temp) into a fresh dst with depth attachment.
    {
        render::reset_blit_elision_stats_for_test();
        auto* temp = render::get_temporary(32, 32, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst = render::get_temporary(32, 32, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        clear_rt(dev, temp, 0.0f, 1.0f, 1.0f, 1.0f);  // cyan
        gfx::Texture* orig_temp_color = temp->color.get();
        expect(orig_temp_color != nullptr && dst->color == nullptr, "temp has GPU color and fresh dst is unallocated");

        render::blit(temp, dst, nullptr, -1);
        expect(render::active_target() == dst, "deferred Blit leaves RenderTexture.active == dst");
        expect(is_created_icall(intptr_t(dst)), "deferred Blit reports dst.IsCreated() == true");
        expect(dst->color == nullptr, "deferred Blit does not eagerly allocate GPU color for dst");

        render::release_temporary(temp);
        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "Blit(temp, dst) + ReleaseTemporary(temp) hands off with 0 flushes");
        expect(dst->color.get() == orig_temp_color && temp->color == nullptr,
               "dst took ownership of temp's GPU color without allocating a second color surface");
        expect(is_created_icall(intptr_t(dst)) && dst->depth == nullptr,
               "dst.IsCreated() stays true immediately after handoff onto fresh depth-bearing dst");

        uint8_t px[4] = {};
        expect(read_rt_pixel(dst, 16, 16, px) && close_to(px[0], 0) && close_to(px[1], 255) && close_to(px[2], 255),
               "dst reads back exact cyan pixels after zero-copy handoff");

        // Subtest 4c: Post-handoff GL.Clear without re-setting RenderTexture.active must sync the dirty target.
        render::gl_clear(false, true, {0.0f, 0.0f, 1.0f, 1.0f}, 0.0f);
        expect(read_rt_pixel(dst, 16, 16, px) && close_to(px[0], 0) && close_to(px[1], 0) && close_to(px[2], 255),
               "post-handoff GL.Clear syncs dirty target and clears dst to blue");
        render::set_active_target(nullptr);
        render::release_temporary(dst);
    }

    // 2. 3-effect OnRenderImage chain (eff0 pass-through, eff1 pass-through, eff2 direct-to-screen dst == null):
    //    both intermediate pass-throughs hand off immediately (own_src released after eff0) with 0 flushes.
    {
        render::reset_blit_elision_stats_for_test();
        Camera* cam = make_camera(0, 2, false);
        cam->background = {0.0f, 1.0f, 0.0f, 1.0f};  // green
        render::RenderTexture* seen_out[3] = {
            reinterpret_cast<render::RenderTexture*>(1),
            reinterpret_cast<render::RenderTexture*>(1),
            reinterpret_cast<render::RenderTexture*>(1),
        };
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam ? 3 : 0; };
        hooks.image_effect = [&](Camera* c, int i, render::RenderTexture* in, render::RenderTexture* out) {
            if (c != cam) return;
            seen_out[i] = out;
            render::blit(in, out, nullptr, -1);
        };
        uint8_t bb_px[4] = {};
        bool got_bb = false;
        g_after_cameras = [&]() { got_bb = read_backbuffer_pixel(dev, bb_w / 2, bb_h / 2, bb_px); };
        render::RenderProbeHooks ph;
        ph.after_cameras = on_after_cameras;
        render::set_render_probe_hooks(ph);
        render::render_frame({cam}, hooks, "blit_elision_test");
        render::set_render_probe_hooks({});
        g_after_cameras = nullptr;

        auto st = render::blit_elision_stats_for_test();
        expect(seen_out[0] != nullptr && seen_out[1] != nullptr && seen_out[2] == nullptr,
               "3-effect chain passes temp RTs to eff0/eff1 and null (screen) to final eff2");
        expect(st.deferred == 2 && st.handoffs == 2 && st.flushed == 0,
               "3-effect chain elides both intermediate BlitCopy passes via zero-copy handoff");
        expect(got_bb && close_to(bb_px[0], 0) && close_to(bb_px[1], 255) && close_to(bb_px[2], 0),
               "3-effect chain delivers exact green scene to screen back buffer");
    }

    // 2b. Partial-rect 2-effect chain: eff0 pass-through elided, eff1 writes directly to right half of back buffer.
    {
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport(gfx::Viewport{0, 0, bb_w, bb_h});
        const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        dev->clear(true, blue, true, 0.0f, true, 0);

        render::reset_blit_elision_stats_for_test();
        Camera* cam = make_camera(0, 2, false, {0.5f, 0.0f, 0.5f, 1.0f});
        cam->background = {1.0f, 0.0f, 0.0f, 1.0f};  // red
        render::RenderTexture* final_out_seen = reinterpret_cast<render::RenderTexture*>(1);
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam ? 2 : 0; };
        hooks.image_effect = [&](Camera* c, int i, render::RenderTexture* in, render::RenderTexture* out) {
            if (c != cam) return;
            if (i == 1) final_out_seen = out;
            render::blit(in, out, nullptr, -1);
        };
        uint8_t left[4] = {}, right[4] = {};
        bool ok_l = false, ok_r = false;
        g_after_cameras = [&]() {
            ok_l = read_backbuffer_pixel(dev, bb_w / 4, bb_h / 2, left);
            ok_r = read_backbuffer_pixel(dev, bb_w * 3 / 4, bb_h / 2, right);
        };
        render::RenderProbeHooks ph;
        ph.after_cameras = on_after_cameras;
        render::set_render_probe_hooks(ph);
        render::render_frame({cam}, hooks, "blit_elision_test");
        render::set_render_probe_hooks({});
        g_after_cameras = nullptr;

        auto st = render::blit_elision_stats_for_test();
        expect(final_out_seen == nullptr && st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "partial-rect 2-effect chain elides eff0 pass-through and writes eff1 directly to screen rect");
        expect(ok_l && close_to(left[0], 0) && close_to(left[2], 255) &&
                   ok_r && close_to(right[0], 255) && close_to(right[2], 0),
               "partial-rect 2-effect chain leaves left half blue and fills right half red");
    }

    // 3. Single-effect camera.targetTexture (copy_back == src):
    //    3a: pass-through cancels BOTH blits (0 draws, 0 flushes, temp color never allocated);
    //    3b: real effect hands off copy_back without a trailing BlitCopy draw while preserving target depth.
    {
        auto* target = new render::RenderTexture();
        target->width = 40;
        target->height = 40;
        target->color_format = render::fmt::R8G8B8A8_UNorm;
        target->depth_format = render::fmt::D24_UNorm_S8_UInt;
        expect(target->create(), "created persistent 40x40 target with depth");
        gfx::Texture* orig_depth = target->depth.get();

        Camera* cam = make_camera(0, 2, false);
        cam->target_texture = target;
        cam->background = {0.0f, 1.0f, 0.0f, 1.0f};  // green

        // 3a: pass-through
        render::reset_blit_elision_stats_for_test();
        render::RenderTexture* seen_tmp = nullptr;
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam ? 1 : 0; };
        hooks.image_effect = [&](Camera*, int, render::RenderTexture* in, render::RenderTexture* out) {
            seen_tmp = out;
            render::blit(in, out, nullptr, -1);
        };
        render::render_frame({cam}, hooks, "blit_elision_test");
        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 1 && st.cancelled == 1 && st.flushed == 0,
               "target_texture 1-effect pass-through cancels round-trip copy_back with 0 GPU blits");
        expect(seen_tmp && seen_tmp->color == nullptr,
               "target_texture 1-effect pass-through never allocates GPU color for temp out");
        expect(target->depth.get() == orig_depth && read_rt_pixel(target, 20, 20, px) &&
                   close_to(px[0], 0) && close_to(px[1], 255) && close_to(px[2], 0),
               "target_texture retains exact green pixels and depth attachment");

        // 3b: real effect drawing magenta into out -> copy_back hands off into target with 0 copy_back draws
        render::reset_blit_elision_stats_for_test();
        hooks.image_effect = [&](Camera*, int, render::RenderTexture*, render::RenderTexture* out) {
            clear_rt(dev, out, 1.0f, 0.0f, 1.0f, 1.0f);  // magenta
        };
        render::render_frame({cam}, hooks, "blit_elision_test");
        st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "target_texture 1-effect real output hands off copy_back into target with 0 draws");
        expect(target->depth.get() == orig_depth && read_rt_pixel(target, 20, 20, px) &&
                   close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 255),
               "target_texture receives magenta output and preserves its depth attachment");
        cam->target_texture = nullptr;
        target->release();
    }

    // 4a. Reading dst before src is released materializes deferred blit, isolating dst from later src writes.
    {
        render::reset_blit_elision_stats_for_test();
        auto* src = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, src, 0.0f, 1.0f, 0.0f, 1.0f);  // green
        render::blit(src, dst, nullptr, -1);

        uint8_t px[4] = {};
        expect(read_rt_pixel(dst, 12, 12, px) && close_to(px[0], 0) && close_to(px[1], 255) && close_to(px[2], 0),
               "read_back(dst) before release materializes deferred blit and reads green");
        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.flushed == 1 && st.handoffs == 0, "read_back(dst) triggered flush");

        clear_rt(dev, src, 1.0f, 0.0f, 0.0f, 1.0f);  // mutate src to red
        expect(read_rt_pixel(dst, 12, 12, px) && close_to(px[0], 0) && close_to(px[1], 255) && close_to(px[2], 0),
               "mutating src after flush does not corrupt dst");
        render::set_active_target(nullptr);
        render::release_temporary(src);
        render::release_temporary(dst);
    }

    // 4b. Mutating src via GL.Clear before releasing src flushes deferred blit first.
    {
        render::reset_blit_elision_stats_for_test();
        auto* src = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, src, 0.0f, 1.0f, 0.0f, 1.0f);  // green
        render::blit(src, dst, nullptr, -1);

        render::set_active_target(src);
        render::gl_clear(false, true, {1.0f, 0.0f, 0.0f, 1.0f}, 0.0f);  // clear src to red

        auto st = render::blit_elision_stats_for_test();
        uint8_t px_src[4] = {}, px_dst[4] = {};
        expect(st.deferred == 1 && st.flushed == 1 && st.handoffs == 0,
               "GL.Clear on src while deferred blit pending flushes before clearing src");
        expect(read_rt_pixel(src, 12, 12, px_src) && close_to(px_src[0], 255) && close_to(px_src[1], 0) &&
                   read_rt_pixel(dst, 12, 12, px_dst) && close_to(px_dst[0], 0) && close_to(px_dst[1], 255),
               "src is red while dst preserved original green");
        render::set_active_target(nullptr);
        render::release_temporary(src);
        render::release_temporary(dst);
    }

    // 4d. Internal_BlitMaterial5(src, dst, null, -1, set_rt=false) restores active target AND still hands off!
    {
        render::reset_blit_elision_stats_for_test();
        auto* saved = render::get_temporary(20, 20, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* src = render::get_temporary(20, 20, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst = render::get_temporary(20, 20, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, src, 1.0f, 1.0f, 0.0f, 1.0f);  // yellow
        render::set_active_target(saved);

        blit_mat5(intptr_t(src), intptr_t(dst), 0, -1, false);
        expect(render::active_target() == saved, "BlitMaterial5(set_rt=false) restores RenderTexture.active");
        render::release_temporary(src);

        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "BlitMaterial5(set_rt=false) still completes zero-copy handoff on ReleaseTemporary(src)");
        expect(read_rt_pixel(dst, 10, 10, px) && close_to(px[0], 255) && close_to(px[1], 255) && close_to(px[2], 0),
               "dst has yellow pixels after BlitMaterial5(set_rt=false) handoff");
        render::set_active_target(nullptr);
        render::release_temporary(saved);
        render::release_temporary(dst);
    }

    // 4e. Double overwrite of dst: first deferred blit cancelled, second handed off.
    {
        render::reset_blit_elision_stats_for_test();
        auto* s1 = render::get_temporary(28, 28, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* s2 = render::get_temporary(28, 28, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst = render::get_temporary(28, 28, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, s1, 1.0f, 0.0f, 0.0f, 1.0f);  // red
        clear_rt(dev, s2, 0.0f, 0.0f, 1.0f, 1.0f);  // blue
        render::blit(s1, dst, nullptr, -1);
        render::blit(s2, dst, nullptr, -1);
        render::release_temporary(s2);

        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 2 && st.cancelled == 1 && st.handoffs == 1 && st.flushed == 0,
               "overwriting dst cancels first deferred blit and hands off second");
        expect(read_rt_pixel(dst, 14, 14, px) && close_to(px[0], 0) && close_to(px[1], 0) && close_to(px[2], 255),
               "dst contains s2's blue pixels");
        render::set_active_target(nullptr);
        render::release_temporary(s1);
        render::release_temporary(dst);
    }

    // 4f. Format mismatch, size mismatch, and custom material never defer.
    {
        render::reset_blit_elision_stats_for_test();
        auto* src16 = render::get_temporary(16, 16, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst32 = render::get_temporary(32, 32, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst16f = render::get_temporary(16, 16, render::fmt::R16G16B16A16_SFloat, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst16 = render::get_temporary(16, 16, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, src16, 0.0f, 1.0f, 0.0f, 1.0f);

        render::Material custom_mat;
        custom_mat.shader = blit_copy;

        render::blit(src16, dst32, nullptr, -1);
        render::blit(src16, dst16f, nullptr, -1);
        render::blit(src16, dst16, &custom_mat, 0);

        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 0 && st.handoffs == 0 && st.flushed == 0,
               "size mismatch, format mismatch, and explicit Material never defer");
        render::set_active_target(nullptr);
        render::release_temporary(src16);
        render::release_temporary(dst32);
        render::release_temporary(dst16f);
        render::release_temporary(dst16);
    }

    // 4g. RenderTexture.Release() on dst cancels; GetColorBuffer() flushes.
    {
        render::reset_blit_elision_stats_for_test();
        auto* src = render::get_temporary(36, 36, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* dst = render::get_temporary(36, 36, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, src, 1.0f, 0.0f, 0.0f, 1.0f);
        render::blit(src, dst, nullptr, -1);
        release_icall(intptr_t(dst));
        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.cancelled == 1 && st.flushed == 0,
               "RenderTexture.Release() on deferred dst cancels pending blit");

        render::reset_blit_elision_stats_for_test();
        render::blit(src, dst, nullptr, -1);
        RenderBuffer cb{};
        get_color_buf(intptr_t(dst), &cb);
        st = render::blit_elision_stats_for_test();
        expect(cb.tok != 0 && st.deferred == 1 && st.flushed == 1,
               "GetColorBuffer() on deferred dst flushes before issuing RenderBuffer token");
        render::set_active_target(nullptr);
        render::release_temporary(src);
        render::release_temporary(dst);
    }

    // 4h. OnRenderImage that does not call Blit at all leaves renderer clean.
    {
        render::reset_blit_elision_stats_for_test();
        Camera* cam = make_camera(0, 2, false);
        cam->background = {0.0f, 0.5f, 1.0f, 1.0f};
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam ? 2 : 0; };
        hooks.image_effect = [&](Camera*, int, render::RenderTexture*, render::RenderTexture*) {};
        render::render_frame({cam}, hooks, "blit_elision_test");
        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 0 && st.flushed == 0, "no-blit OnRenderImage chain leaves blit elision state clean");
    }

    // 4i. Regression: DestroyImmediate / retire_object(A) while Blit(A, B) is deferred must preserve A's pixels in B.
    {
        render::reset_blit_elision_stats_for_test();
        auto* a = new render::RenderTexture();
        a->width = 24;
        a->height = 24;
        a->color_format = render::fmt::R8G8B8A8_UNorm;
        a->depth_format = render::fmt::None;
        expect(a->create(), "created persistent red source A for retire regression");
        clear_rt(dev, a, 1.0f, 0.0f, 0.0f, 1.0f);  // red

        auto* b = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, b, 0.0f, 0.0f, 1.0f, 1.0f);  // blue

        render::blit(a, b, nullptr, -1);
        retire_object(a);  // sets a->destroyed = true before invoking a->on_retire()

        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 1 && (st.handoffs == 1 || st.flushed == 1),
               "retire_object(A) hands off or materializes pending Blit(A, B) despite A already marked destroyed");
        expect(read_rt_pixel(b, 12, 12, px) && close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 0),
               "B contains A's red pixels (not stale blue) after retire_object(A)");
        render::set_active_target(nullptr);
        render::release_temporary(b);
    }

    // 4j. Regression: Release() + resize 32x32->64x64 on depth-bearing dst followed by Blit(temp64, dst) +
    //     release_temporary(temp64) must drop stale 32x32 depth and recreate 64x64 depth on next bind.
    {
        render::reset_blit_elision_stats_for_test();
        auto* dst = new render::RenderTexture();
        dst->width = 32;
        dst->height = 32;
        dst->color_format = render::fmt::R8G8B8A8_UNorm;
        dst->depth_format = render::fmt::D24_UNorm_S8_UInt;
        expect(dst->create() && dst->depth && dst->depth->desc.width == 32 && dst->depth->desc.height == 32,
               "created 32x32 D24S8 dst");

        release_icall(intptr_t(dst));
        expect(!is_created_icall(intptr_t(dst)), "Release() marks 32x32 dst not created");
        set_width_icall(intptr_t(dst), 64);
        set_height_icall(intptr_t(dst), 64);

        auto* temp64 = render::get_temporary(64, 64, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, temp64, 0.0f, 1.0f, 0.0f, 1.0f);  // green
        render::blit(temp64, dst, nullptr, -1);
        render::release_temporary(temp64);

        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "Release()+resize 64x64 dst hands off temp64 color cleanly");
        expect(dst->color && dst->color->desc.width == 64 && dst->color->desc.height == 64 && dst->depth == nullptr,
               "handoff dropped stale 32x32 depth instead of pairing it with 64x64 color");
        expect(is_created_icall(intptr_t(dst)), "dst.IsCreated() is true after 64x64 handoff");

        render::set_active_target(dst);
        expect(dst->depth && dst->depth->desc.width == 64 && dst->depth->desc.height == 64,
               "binding dst lazily recreates depth at matching 64x64 dimensions");
        uint8_t px[4] = {};
        expect(read_rt_pixel(dst, 32, 32, px) && close_to(px[0], 0) && close_to(px[1], 255) && close_to(px[2], 0),
               "64x64 dst preserves handed-off green pixels after depth recreation");
        render::set_active_target(nullptr);
        dst->release();
    }

    // 4k. Regression: Materializing a deferred Blit(A, B) while a StencilOverride(color_off=true) is active
    //     must ignore the override during replay and preserve the override afterwards.
    {
        render::reset_blit_elision_stats_for_test();
        auto* a = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* b = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, a, 1.0f, 0.0f, 0.0f, 1.0f);  // red
        clear_rt(dev, b, 0.0f, 0.0f, 1.0f, 1.0f);  // blue

        render::blit(a, b, nullptr, -1);

        render::StencilOverride ovr{};
        ovr.color_off = true;
        render::set_stencil_override(&ovr);
        uint8_t px[4] = {};
        const bool ok_read = read_rt_pixel(b, 12, 12, px);
        render::set_stencil_override(nullptr);

        auto st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.flushed == 1,
               "read_back(B) under StencilOverride(color_off=true) materialized deferred Blit");
        expect(ok_read && close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 0),
               "materialized Blit wrote red into B despite active StencilOverride(color_off=true)");
        render::set_active_target(nullptr);
        render::release_temporary(a);
        render::release_temporary(b);
    }

    // 4l. Regression: Switching color_format between two Unity GraphicsFormats that share the same device
    //     gfx::Format (e.g. R8G8B8A8_UNorm <-> R8G8B8A8_SRGB -> RGBA8) keeps the GPU color texture and
    //     establishes attachments_ready() == true after create()/gpu() without re-entering create() forever.
    {
        auto* rt = new render::RenderTexture();
        rt->width = 16;
        rt->height = 16;
        rt->color_format = render::fmt::R8G8B8A8_UNorm;
        rt->depth_format = render::fmt::None;
        expect(rt->create() && rt->attachments_ready(), "initial R8G8B8A8_UNorm RT is attachments_ready");
        gfx::Texture* orig = rt->color.get();

        rt->color_format = render::fmt::R8G8B8A8_SRGB;
        expect(!rt->attachments_ready(), "changing color_format marks attachments_ready false until synced");
        expect(rt->gpu() == orig && rt->attachments_ready(),
               "gpu()/create() reuses same RGBA8 texture and restores attachments_ready() == true");
        rt->release();
    }

    // 4m. Regression: Incoming overwrite Blit to deferred dst must NOT cancel when StencilOverride(color_off=true)
    //     is active or when pass is out-of-range (e.g. pass=1 on single-pass Hidden/BlitCopy); both must flush so
    //     dst preserves the earlier deferred Blit's pixels.
    {
        render::reset_blit_elision_stats_for_test();
        auto* a = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* b = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* c = render::get_temporary(24, 24, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        clear_rt(dev, a, 1.0f, 0.0f, 0.0f, 1.0f);  // red
        clear_rt(dev, b, 0.0f, 0.0f, 1.0f, 1.0f);  // blue
        clear_rt(dev, c, 0.0f, 1.0f, 0.0f, 1.0f);  // green

        // Case 1: StencilOverride(color_off=true) on incoming Blit(c, b)
        render::blit(a, b, nullptr, -1);
        render::StencilOverride ovr{};
        ovr.color_off = true;
        render::set_stencil_override(&ovr);
        render::blit(c, b, nullptr, -1);
        render::set_stencil_override(nullptr);

        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 1 && st.cancelled == 0 && st.flushed == 1,
               "overwrite Blit under StencilOverride(color_off=true) flushes instead of cancelling");
        expect(read_rt_pixel(b, 12, 12, px) && close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 0),
               "b preserves a's red pixels when incoming Blit(c, b) had color_off=true");

        // Case 2: Out-of-range pass=1 on incoming Blit(c, b, nullptr, 1)
        render::reset_blit_elision_stats_for_test();
        clear_rt(dev, b, 0.0f, 0.0f, 1.0f, 1.0f);  // blue
        render::blit(a, b, nullptr, -1);
        render::blit(c, b, nullptr, 1);

        st = render::blit_elision_stats_for_test();
        expect(st.deferred == 1 && st.cancelled == 0 && st.flushed == 1,
               "overwrite Blit with out-of-range pass=1 flushes instead of cancelling");
        expect(read_rt_pixel(b, 12, 12, px) && close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 0),
               "b preserves a's red pixels when incoming Blit(c, b, nullptr, 1) drew nothing");

        render::set_active_target(nullptr);
        render::release_temporary(a);
        render::release_temporary(b);
        render::release_temporary(c);
    }

    // 4n. Regression: Stale src->color (descriptor mutated without Release/Create) must NOT be handed off to dst.
    {
        // Case 1: Format mutated (R8G8B8A8_UNorm -> R8G8B8A8_SRGB) without Release/Create
        render::reset_blit_elision_stats_for_test();
        auto* src = new render::RenderTexture();
        src->width = 32;
        src->height = 32;
        src->color_format = render::fmt::R8G8B8A8_UNorm;
        src->depth_format = render::fmt::None;
        expect(src->create(), "created 32x32 UNorm src for stale descriptor regression");
        clear_rt(dev, src, 1.0f, 0.0f, 0.0f, 1.0f);  // red

        // Mutate color_format without Release/Create (created_gformat stays UNorm != SRGB).
        src->color_format = render::fmt::R8G8B8A8_SRGB;
        auto* dst = render::get_temporary(32, 32, render::fmt::R8G8B8A8_SRGB, render::fmt::None, 1, 1, 0, 2, 1);
        render::blit(src, dst, nullptr, -1);
        retire_object(src);

        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 0 && st.handoffs == 0,
               "stale src created_gformat != color_format rejects deferral and handoff");
        expect(dst->attachments_ready() && read_rt_pixel(dst, 16, 16, px) &&
                   close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 0),
               "dst receives red pixels via normal blit and stays attachments_ready()");
        render::set_active_target(nullptr);
        render::release_temporary(dst);

        // Case 2: Size mutated (32x32 -> 64x64) without Release/Create
        render::reset_blit_elision_stats_for_test();
        auto* src_sz = new render::RenderTexture();
        src_sz->width = 32;
        src_sz->height = 32;
        src_sz->color_format = render::fmt::R8G8B8A8_UNorm;
        src_sz->depth_format = render::fmt::None;
        expect(src_sz->create(), "created 32x32 src for stale size regression");
        src_sz->width = 64;
        src_sz->height = 64;
        auto* dst64 = render::get_temporary(64, 64, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        render::blit(src_sz, dst64, nullptr, -1);
        retire_object(src_sz);

        st = render::blit_elision_stats_for_test();
        expect(st.deferred == 0 && st.handoffs == 0 && dst64->color &&
                   dst64->color->desc.width == 64 && dst64->color->desc.height == 64 && dst64->attachments_ready(),
               "stale 32x32 src resized to 64x64 without Release/Create never hands off 32x32 color to 64x64 dst");
        render::set_active_target(nullptr);
        render::release_temporary(dst64);
    }

    // 4o. Regression: Round-trip copy_back cancellation on target_texture camera restores RenderTexture.active to
    //     target (NOT the just-released final_out temporary) for subsequent camera hooks.
    {
        auto* target = new render::RenderTexture();
        target->width = 32;
        target->height = 32;
        target->color_format = render::fmt::R8G8B8A8_UNorm;
        target->depth_format = render::fmt::D24_UNorm_S8_UInt;
        expect(target->create(), "created 32x32 target for copy_back active-target regression");

        Camera* cam0 = make_camera(0, 2, false);
        cam0->target_texture = target;
        cam0->background = {0.0f, 1.0f, 0.0f, 1.0f};  // green
        Camera* cam1 = make_camera(1, 2, false);

        render::RenderTexture* active_in_cam1_precull = nullptr;
        render::RenderTexture* seen_final_out = nullptr;
        render::reset_blit_elision_stats_for_test();
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return c == cam0 ? 1 : 0; };
        hooks.image_effect = [&](Camera*, int, render::RenderTexture* in, render::RenderTexture* out) {
            seen_final_out = out;
            render::blit(in, out, nullptr, -1);
        };
        hooks.pre_cull = [&](Camera* c) {
            if (c == cam1) {
                active_in_cam1_precull = render::active_target();
                // Clearing active target in cam1.pre_cull must target `target` cleanly (not released final_out).
                render::gl_clear(false, true, {1.0f, 0.0f, 1.0f, 1.0f}, 0.0f);  // magenta
            }
        };
        render::render_frame({cam0, cam1}, hooks, "blit_elision_test");

        auto st = render::blit_elision_stats_for_test();
        uint8_t px[4] = {};
        expect(st.deferred == 1 && st.cancelled == 1 && st.flushed == 0,
               "copy_back round-trip cancelled with 0 flushes");
        expect(active_in_cam1_precull == target && active_in_cam1_precull != seen_final_out,
               "cam1.OnPreCull sees RenderTexture.active == target (not released final_out)");
        expect(read_rt_pixel(target, 16, 16, px) && close_to(px[0], 255) && close_to(px[1], 0) && close_to(px[2], 255),
               "GL.Clear during cam1.OnPreCull synced and wrote magenta into target");
        cam0->target_texture = nullptr;
        target->release();
    }

    // 5. Counting non-HDR device (Vita model): prove exact 0 BlitCopy draws & 0 extra color RT allocations for:
    //    - 3-effect chain with 2 pass-throughs + 1 final direct-to-screen draw (only 1 draw total, 1 color RT);
    //    - PostProcessLayer pattern Blit(temp, dst); ReleaseTemporary(temp) (0 draws, 0 extra color RT).
    {
        CountingNonHdrDevice fake;
        // Build a Hidden/BlitCopy ShaderData whose ProgramVariants hold valid fake programs so draw_immediate_raw
        // actually reaches fake.draw() whenever a BlitCopy is NOT elided.
        auto saved_sd = blit_copy->data;
        auto fsd = std::make_shared<render::ShaderData>();
        fsd->name = "Hidden/BlitCopy";
        fsd->ok = true;
        render::SubShader fsub;
        render::ShaderPass fpass;
        render::ProgramVariant fvs, fps;
        fvs.program = std::shared_ptr<gfx::Program>(fake.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
        fps.program = std::shared_ptr<gfx::Program>(fake.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
        fpass.vs.variants.push_back(std::move(fvs));
        fpass.ps.variants.push_back(std::move(fps));
        fsub.passes.push_back(std::move(fpass));
        fsd->subshaders.push_back(std::move(fsub));
        blit_copy->data = fsd;

        render::set_device_for_test(&fake);
        render::reset_blit_elision_stats_for_test();

        // 5a: PostProcessLayer temp -> dst handoff on non-HDR device
        auto* pp_temp = render::get_temporary(960, 544, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        auto* pp_dst = render::get_temporary(960, 544, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        pp_temp->create();
        const int creates_before = fake.color_rt_creates;
        const int draws_before = fake.draw_count;
        render::blit(pp_temp, pp_dst, nullptr, -1);
        render::release_temporary(pp_temp);
        auto st = render::blit_elision_stats_for_test();
        expect(fake.draw_count == draws_before && fake.color_rt_creates == creates_before &&
                   st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "Vita non-HDR model: Blit(temp, dst)+ReleaseTemporary emits 0 BlitCopy draws and 0 extra color RT allocs");
        render::release_temporary(pp_dst);

        // 5b: Stacked Main Camera (eff=1 pass-through) -> AmplifyColor camera (eff=1 direct to screen) -> UICamera (hdr=1, eff=0):
        //     On Vita (!hdr_targets), UICamera does NOT force screen_accum/FinalResolve; Main Camera's pass-through
        //     hands off into screen_accum with 0 BlitCopy draws; AmplifyColor writes directly to back buffer (1 draw total).
        render::reset_blit_elision_stats_for_test();
        tier.tier_use_hdr = true;
        tier.tier_hdr_mode = 2;
        Camera* main_cam = make_camera(-1, 2, true);
        Camera* amp_cam = make_camera(10, 3, true);
        amp_cam->culling_mask = 0;
        Camera* ui_cam = make_camera(11, 3, true);
        ui_cam->culling_mask = 0;

        render::RenderTexture* amp_out = reinterpret_cast<render::RenderTexture*>(1);
        render::CameraHooks hooks;
        hooks.image_effect_count = [&](Camera* c) { return (c == main_cam || c == amp_cam) ? 1 : 0; };
        hooks.image_effect = [&](Camera* c, int, render::RenderTexture* in, render::RenderTexture* out) {
            if (c == amp_cam) amp_out = out;
            render::blit(in, out, nullptr, -1);
        };
        fake.draw_count = 0;
        fake.color_rt_creates = 0;
        render::render_frame({main_cam, amp_cam, ui_cam}, hooks, "blit_elision_test");
        st = render::blit_elision_stats_for_test();
        expect(amp_out == nullptr,
               "Vita non-HDR model: trailing HDR UICamera does not force FinalResolve; AmplifyColor writes screen directly");
        expect(st.deferred == 1 && st.handoffs == 1 && st.flushed == 0,
               "Vita non-HDR model: Main Camera pass-through hands off into screen_accum with 0 BlitCopy draws");
        expect(fake.draw_count == 1 && fake.color_rt_creates == 1,
               "Vita non-HDR model: entire 3-camera + 2-effect frame runs 1 final draw and allocates only 1 color RT");

        render::set_device_for_test(nullptr);
        blit_copy->data = saved_sd;
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
