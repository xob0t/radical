// RenderTexture lifetime and format fallback:
// - Release() followed by resize + gpu() or bind_device_target() recreates with the new size and clears `released`
//   (so end-of-frame cleanup does not free a target that was re-bound in the same frame);
// - RenderTexture::release() unbinds if active or bound;
// - D3D11Device defensively clears its bound render target pointers when a texture is destroyed;
// - on a device without HDR targets (Vita / sceGxm), HDR render target formats fall back to RGBA8 so repeated
//   create() calls do not mismatch and reallocate on every call.
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include "assets/settings.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/objects.h"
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

// Mirrors GxmDevice's render-target behaviour: no HDR targets, no RG11B10F texture support, RGBX8 supported when
// allow_rgbx8 is true, and any other non-RGBA8 render target is substituted with RGBA8.
class FakeNonHdrDevice final : public gfx::Device {
public:
    bool allow_rgbx8 = true;
    int create_count = 0;
    std::vector<gfx::Format> requested_formats;

    bool hdr_targets() const override { return false; }
    bool texture_supported(const gfx::TextureDesc& d) const override {
        if (d.format == gfx::Format::RG11B10F || d.format == gfx::Format::RGBA16_UNorm) return false;
        if (d.format == gfx::Format::RGBX8) return allow_rgbx8;
        return true;
    }
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        create_count++;
        requested_formats.push_back(desc.format);
        auto t = std::make_unique<gfx::Texture>();
        t->desc = desc;
        if (desc.render_target && !gfx::is_depth(desc.format) && desc.format != gfx::Format::RGBA8 &&
            desc.format != gfx::Format::RGBA8_SRGB && !(allow_rgbx8 && desc.format == gfx::Format::RGBX8)) {
            t->desc.format = gfx::Format::RGBA8;
        }
        if (desc.mips > 1) t->desc.mips = 1;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
        return nullptr;
    }
    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t, const gfx::ProgramLayout*) override {
        return nullptr;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 960; h = 544; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override { w = 960; h = 544; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

}  // namespace

RADICAL_TEST_MAIN() {
    auto release_icall = icall<void (*)(intptr_t)>("UnityEngine.RenderTexture::Release_Injected(System.IntPtr)");
    auto is_created_icall = icall<bool (*)(intptr_t)>("UnityEngine.RenderTexture::IsCreated_Injected(System.IntPtr)");
    if (!release_icall || !is_created_icall) return 1;

    gfx::Device* dev = render::device();
    if (!dev) {
        std::printf("SKIP no device\n");
        return 0;
    }
    int bb_w = 0, bb_h = 0;
    dev->backbuffer_size(bb_w, bb_h);

    // ARGB64 must clamp colour and alpha on every write, including additive lighting.
    {
        const auto format = render::fmt::to_device(render::fmt::R16G16B16A16_UNorm);
        expect(format == gfx::Format::RGBA16_UNorm && gfx::format_bytes(format) == 8,
               "ARGB64 uses normalized 16-bit channels");
        expect(render::fmt::to_device(render::fmt::R16G16B16A16_SFloat) == gfx::Format::RGBA16F,
               "ARGBHalf retains floating-point channels");
        auto* rt = new render::RenderTexture();
        rt->width = 4;
        rt->height = 2;
        rt->color_format = render::fmt::R16G16B16A16_UNorm;
        expect(rt->create() && rt->color && rt->color->desc.format == format, "ARGB64 render target created");
        if (rt->color) {
            const float color[] = {-1.0f, 0.25f, 0.75f, 7.0f};
            dev->set_render_target(rt->color.get(), nullptr);
            dev->clear(true, color, false, 1.0f, false, 0);
            dev->set_render_target(nullptr, nullptr);
            std::vector<uint8_t> rgba;
            expect(dev->read_pixels(rt->color.get(), 1, 1, 1, 1, rgba) &&
                       rgba == std::vector<uint8_t>{0, 64, 191, 255},
                   "ARGB64 readback normalizes, rounds and clamps all four channels");
        }
        rt->release();
        FakeNonHdrDevice fake;
        expect(rt->create_on(&fake) && !fake.requested_formats.empty() &&
                   fake.requested_formats.front() == gfx::Format::RGBA8,
               "unsupported ARGB64 falls back to a normalized RGBA8 target");
        expect(rt->create_on(&fake) && fake.create_count == 1, "ARGB64 fallback target is reused");
        rt->release();
    }

    // 1. Release() + resize + gpu() must recreate with the new size, not return the old texture.
    {
        auto* rt = new render::RenderTexture();
        rt->width = 16;
        rt->height = 16;
        rt->color_format = render::fmt::R8G8B8A8_UNorm;
        expect(rt->create() && rt->color && rt->color->desc.width == 16 && rt->color->desc.height == 16,
               "initial 16x16 RenderTexture created");
        release_icall(intptr_t(rt));
        expect(!is_created_icall(intptr_t(rt)), "Release() clears IsCreated");
        rt->width = 32;
        rt->height = 24;
        gfx::Texture* t = rt->gpu();
        expect(t != nullptr && t->desc.width == 32 && t->desc.height == 24 && is_created_icall(intptr_t(rt)),
               "Release() + resize + gpu() recreates with the new 32x24 size");
        rt->release();
    }

    // 2. Release() + resize + set_active_target() (bind_device_target) + render_frame():
    //    bind_device_target must recreate the released RT and clear `released`, so render_frame's end-of-frame
    //    sweep does not free the bound texture underneath D3D11Device.
    {
        auto* rt = new render::RenderTexture();
        rt->width = 16;
        rt->height = 16;
        rt->color_format = render::fmt::R8G8B8A8_UNorm;
        rt->create();
        release_icall(intptr_t(rt));
        rt->width = 24;
        rt->height = 20;
        render::set_active_target(rt);
        expect(is_created_icall(intptr_t(rt)) && rt->color && rt->color->desc.width == 24 && rt->color->desc.height == 20,
               "Release() + resize + set_active_target() recreates with 24x20 and clears released");
        render::CameraHooks hooks;
        render::render_frame({}, hooks, "rt_lifetime_test");
        expect(rt->created() && rt->color && rt->color->desc.width == 24 && rt->color->desc.height == 20,
               "re-bound RenderTexture survives render_frame end-of-frame release sweep");
        int tw = 0, th = 0;
        dev->target_size(tw, th);
        expect(tw == 24 && th == 20, "device target_size remains 24x20 after render_frame");
        const float zero[4] = {0, 0, 0, 1};
        dev->clear(true, zero, false, 0.0f, false, 0);

        // 3. RenderTexture::release() while active must unbind first.
        rt->release();
        expect(render::active_target() == nullptr, "RenderTexture::release() unbinds active_target");
        dev->target_size(tw, th);
        expect(tw == bb_w && th == bb_h, "device target_size returns to back buffer after release()");
        dev->clear(true, zero, false, 0.0f, false, 0);
    }

    // 4. Defensive D3D11Device unbinding when a bound gfx::Texture is destroyed directly.
    {
        gfx::TextureDesc d;
        d.width = 20;
        d.height = 12;
        d.format = gfx::Format::RGBA8;
        d.render_target = true;
        auto tex = dev->create_texture(d, nullptr);
        expect(tex != nullptr, "direct device RT created");
        if (tex) {
            dev->set_render_target(tex.get(), nullptr);
            int tw = 0, th = 0;
            dev->target_size(tw, th);
            expect(tw == 20 && th == 12, "device target_size is 20x12 while bound");
            tex.reset();
            dev->target_size(tw, th);
            expect(tw == bb_w && th == bb_h,
                   "destroying a bound device texture clears D3D11Device target pointers safely");
            const float zero[4] = {0, 0, 0, 1};
            dev->clear(true, zero, false, 0.0f, false, 0);
        }

        // Destroying a texture bound as an SRV clears cached SRV slot state (bound_ and bound_srv_id_).
        auto srv_tex = dev->create_texture(d, nullptr);
        if (srv_tex) {
            const gfx::Texture* raw = srv_tex.get();
            dev->set_texture(gfx::Stage::Fragment, 0, srv_tex.get());
            expect(dev->texture_bound(raw), "SRV texture is recorded as bound");
            srv_tex.reset();
            expect(!dev->texture_bound(raw), "destroying a bound SRV texture clears D3D11Device SRV slot state");
            auto srv_tex2 = dev->create_texture(d, nullptr);
            if (srv_tex2) {
                dev->set_texture(gfx::Stage::Fragment, 0, srv_tex2.get());
                expect(dev->texture_bound(srv_tex2.get()), "new SRV texture binds cleanly into the cleared slot");
                dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
            }
        }
    }

    // 5. Non-HDR device (Vita / sceGxm): R11G11B10 falls back to RGBX8 (opaque alpha = 1) where supported and
    //    other HDR formats fall back to RGBA8; repeated create() does not reallocate.
    {
        FakeNonHdrDevice fake;
        {
            fake.create_count = 0;
            fake.requested_formats.clear();
            auto* rt = new render::RenderTexture();
            rt->width = 32;
            rt->height = 16;
            rt->color_format = render::fmt::B10G11R11_UFloatPack32;
            expect(rt->create_on(&fake), "R11G11B10 RT created on non-HDR device with RGBX8");
            expect(fake.create_count == 1 && fake.requested_formats.size() == 1 &&
                       fake.requested_formats[0] == gfx::Format::RGBX8 && rt->color &&
                       rt->color->desc.format == gfx::Format::RGBX8,
                   "non-HDR device requests RGBX8 for R11G11B10 so sampled alpha reads 1");
            expect(rt->create_on(&fake) && fake.create_count == 1,
                   "second create() on RGBX8 target does not reallocate");
            rt->release();
        }
        {
            fake.create_count = 0;
            fake.requested_formats.clear();
            auto* rt = new render::RenderTexture();
            rt->width = 32;
            rt->height = 16;
            rt->color_format = render::fmt::R16G16B16A16_SFloat;
            expect(rt->create_on(&fake), "FP16 RT created on non-HDR device");
            expect(fake.create_count == 1 && fake.requested_formats.size() == 1 &&
                       fake.requested_formats[0] == gfx::Format::RGBA8,
                   "non-HDR device requests RGBA8 for FP16 HDR format");
            expect(rt->create_on(&fake) && fake.create_count == 1,
                   "second create() on non-HDR device does not reallocate");
            rt->release();
        }
        {
            fake.allow_rgbx8 = false;
            fake.create_count = 0;
            fake.requested_formats.clear();
            auto* rt = new render::RenderTexture();
            rt->width = 32;
            rt->height = 16;
            rt->color_format = render::fmt::B10G11R11_UFloatPack32;
            expect(rt->create_on(&fake), "R11G11B10 RT created on non-HDR device without RGBX8");
            expect(fake.create_count == 1 && fake.requested_formats.size() == 1 &&
                       fake.requested_formats[0] == gfx::Format::RGBA8,
                   "non-HDR device without RGBX8 falls back to RGBA8 for R11G11B10");
            expect(rt->create_on(&fake) && fake.create_count == 1,
                   "second create() without RGBX8 does not reallocate");
            rt->release();
            fake.allow_rgbx8 = true;
        }
        // Even for a non-HDR format substituted by the backend (e.g. R8 -> RGBA8 on GXM), repeated create() stays stable.
        fake.create_count = 0;
        auto* r8 = new render::RenderTexture();
        r8->width = 16;
        r8->height = 16;
        r8->color_format = render::fmt::R8_UNorm;
        expect(r8->create_on(&fake) && fake.create_count == 1, "R8 RT created on non-HDR device");
        expect(r8->create_on(&fake) && fake.create_count == 1,
               "repeated create() after backend format substitution does not reallocate");
        r8->release();

        // When the backend clamps mips to 1 (like GxmDevice), a mipmapped RT must not reallocate on repeated create().
        fake.create_count = 0;
        auto* mipped = new render::RenderTexture();
        mipped->width = 32;
        mipped->height = 32;
        mipped->color_format = render::fmt::R8G8B8A8_UNorm;
        mipped->use_mipmap = true;
        expect(mipped->create_on(&fake) && fake.create_count == 1 && mipped->color && mipped->color->desc.mips == 1,
               "mipmapped RT created on mip-clamping device");
        expect(mipped->create_on(&fake) && fake.create_count == 1,
               "repeated create() after backend mip clamp does not reallocate");
        mipped->release();

        // camera_effect_format on a non-HDR device: R11G11B10 tier keeps B10G11R11 (backed by RGBX8), FP16/LDR use RGBA8.
        auto* cam = new Camera();
        cam->allow_hdr = true;
        auto& tier = const_cast<assets::Settings&>(assets::settings());
        const bool orig_use = tier.tier_use_hdr;
        const int orig_mode = tier.tier_hdr_mode;
        tier.tier_use_hdr = true;
        tier.tier_hdr_mode = 2;
        expect(render::camera_effect_format(cam, &fake) == render::fmt::B10G11R11_UFloatPack32,
               "non-HDR device, R11G11B10 tier: allowHDR camera effect target keeps B10G11R11");
        tier.tier_hdr_mode = 1;
        expect(render::camera_effect_format(cam, &fake) == render::fmt::R8G8B8A8_UNorm,
               "non-HDR device, FP16 tier: allowHDR camera effect target uses RGBA8");
        tier.tier_hdr_mode = 2;
        cam->allow_hdr = false;
        expect(render::camera_effect_format(cam, &fake) == render::fmt::R8G8B8A8_UNorm,
               "non-HDR device, R11G11B10 tier: LDR camera effect target uses RGBA8");
        tier.tier_use_hdr = orig_use;
        tier.tier_hdr_mode = orig_mode;
    }

    // 6. Temporary RT pool: retains idle post-process targets across >15 frames within budget,
    // evicts LRU stale targets when exceeding budget, and releases immediately on gfx::reclaim_memory().
    {
        // 64x64 RGBA8 = 16,384 bytes; set budget to 20,000 bytes so one 64x64 fits, two exceed budget.
        render::set_temp_rt_budget_for_test(20000);
        render::RenderTexture* rt1 =
            render::get_temporary(64, 64, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        expect(rt1 && rt1->create(), "temp pool: first 64x64 RT created");
        render::release_temporary(rt1);
        for (int f = 0; f < 20; f++) render::render_frame({}, {}, "");
        expect(rt1->created(), "temp pool: single idle RT within budget stays pooled after >15 frames");

        // Allocate a second distinct 64x64 (with depth). While rt2 is actively used (age <= 15), it is not
        // counted against the stale retention budget, so stale rt1 stays pooled.
        render::RenderTexture* rt2 =
            render::get_temporary(64, 64, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        expect(rt2 && rt2 != rt1 && rt2->create(), "temp pool: second 64x64 RT created");
        render::release_temporary(rt2);
        render::render_frame({}, {}, "");
        expect(rt1->created() && rt2->created(),
               "temp pool: active RT (age <= 15) does not evict stale RT within stale retention budget");
        // Advance 20 frames so both become stale (32,768 B > 20,000 B budget); LRU (rt1) must be evicted.
        for (int f = 0; f < 20; f++) render::render_frame({}, {}, "");
        expect(!rt1->created() && rt2->created(),
               "temp pool: LRU stale RT evicted past budget while newest RT stays pooled");

        // Under memory pressure, gfx::reclaim_memory() drops idle temporary RTs before fallback handlers.
        bool fallback_called = false;
        gfx::set_reclaim_handler([&](size_t) -> size_t {
            fallback_called = true;
            return 0;
        });
        const size_t reclaimed = gfx::reclaim_memory(16384);
        gfx::set_reclaim_handler(nullptr);
        expect(reclaimed >= 16384 && !rt2->created() && !fallback_called,
               "temp pool: gfx::reclaim_memory() frees idle temporary RT before fallback handler");

        // Proactive headroom reclaim preserves recently used pooled temporary RTs (< kProactiveTempRtMinIdleFrames)
        // so active per-frame post-process RTs are not evicted/reallocated every frame, while still reclaiming
        // genuinely idle temporaries once they age past kProactiveTempRtMinIdleFrames and allowing OOM reclaim
        // (proactive = false) to evict same-frame idle temporaries immediately.
        render::RenderTexture* rt3 =
            render::get_temporary(64, 64, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        expect(rt3 && rt3->create(), "temp pool: active RT created for proactive reclaim check");
        render::release_temporary(rt3);
        expect(gfx::reclaim_memory(16384, /*proactive=*/true) == 0 && rt3->created(),
               "temp pool: proactive reclaim preserves same-frame pooled RT");
        for (uint64_t f = 0; f < render::kProactiveTempRtMinIdleFrames - 1; ++f) render::render_frame({}, {}, "");
        expect(gfx::reclaim_memory(16384, /*proactive=*/true) == 0 && rt3->created(),
               "temp pool: proactive reclaim preserves pooled RT below idle threshold");
        render::render_frame({}, {}, "");
        expect(gfx::reclaim_memory(16384, /*proactive=*/true) >= 16384 && !rt3->created(),
               "temp pool: proactive reclaim evicts pooled RT once idle >= kProactiveTempRtMinIdleFrames");

        // Re-create and verify HardProactive still preserves same-frame pooled RT while Oom evicts immediately.
        render::RenderTexture* rt4 =
            render::get_temporary(64, 64, render::fmt::R8G8B8A8_UNorm, render::fmt::None, 1, 1, 0, 2, 1);
        expect(rt4 && rt4->create(), "temp pool: RT re-created for HardProactive/OOM reclaim check");
        render::release_temporary(rt4);
        expect(gfx::reclaim_memory(16384, gfx::ReclaimMode::HardProactive) == 0 && rt4->created(),
               "temp pool: HardProactive reclaim preserves same-frame active pooled RT");
        expect(gfx::reclaim_memory(16384, /*proactive=*/false) >= 16384 && !rt4->created(),
               "temp pool: OOM reclaim immediately evicts same-frame idle pooled RT");
        // Depth-only temporaries (no color attachment, e.g. shadow/depth targets) must not be retained
        // past 15 idle frames even when the color pool budget has plenty of headroom.
        render::RenderTexture* depth_only =
            render::get_temporary(64, 64, render::fmt::None, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
        expect(depth_only && depth_only->create() && !depth_only->color && depth_only->depth,
               "temp pool: depth-only temporary RT created");
        render::release_temporary(depth_only);
        for (int f = 0; f < 10; f++) render::render_frame({}, {}, "");
        expect(depth_only->created(), "temp pool: depth-only temporary RT still alive before 15 idle frames");
        for (int f = 0; f < 10; f++) render::render_frame({}, {}, "");
        expect(!depth_only->created(), "temp pool: depth-only temporary RT evicted after >15 idle frames");

        render::set_temp_rt_budget_for_test(0);
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
