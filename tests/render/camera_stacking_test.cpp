// Camera stacking (render_frame's screen_accum path):
// - partial-rect cameras keep their pixel viewport instead of having it overwritten with the full buffer size;
// - screen_accum is flushed to the screen before a later camera that clears colour, or before an LDR camera that no
//   later consumer needs;
// - when allocating screen_accum for a first camera that does not clear colour, the back buffer is copied in (or the
//   buffer cleared) so a recycled pooled temporary's stale pixels are never exposed.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"

namespace {

using namespace radical;

int g_failures = 0;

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
    go->active = true;
    auto* c = new Camera();
    go->add_component(c);
    c->depth = depth;
    c->clear_flags = clear_flags;
    c->allow_hdr = allow_hdr;
    c->rect = rect;
    return c;
}

}  // namespace

int main() {
    auto* blit_copy = new render::Shader();
    blit_copy->name = "Hidden/BlitCopy";

    gfx::Device* dev = render::device();
    if (!dev) {
        std::printf("SKIP no device\n");
        return 0;
    }
    int bb_w = 0, bb_h = 0;
    dev->backbuffer_size(bb_w, bb_h);
    const Rect full_vp{0, 0, float(bb_w), float(bb_h)};
    const Rect right_vp{float(bb_w) * 0.5f, 0, float(bb_w) * 0.5f, float(bb_h)};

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
        // Clear back buffer to black.
        dev->set_render_target(nullptr, nullptr);
        dev->set_viewport(gfx::Viewport{0, 0, bb_w, bb_h});
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        dev->clear(true, black, true, 0.0f, true, 0);

        Camera* cam0 = make_camera(0, 3, false);  // depth-only, does not clear colour
        Camera* cam1 = make_camera(1, 3, true);   // HDR depth-only consumer
        int red_ch = -1;
        render::RenderTexture* seen_accum = nullptr;
        render::CameraHooks hooks;
        hooks.render_object = [&](Camera* c) {
            if (c != cam0) return;
            seen_accum = render::active_target();
            std::vector<uint8_t> px;
            if (seen_accum && render::read_back(seen_accum, bb_w / 2, bb_h / 2, 1, 1, px) && px.size() >= 4)
                red_ch = int(px[0]);
        };
        render::render_frame({cam0, cam1}, hooks, "camera_stacking_test");
        expect(seen_accum != nullptr && seen_accum == stale, "screen_accum recycled the pooled RT");
        expect(red_ch == 0, "recycled screen_accum has no stale red pixels for a non-clearing first camera");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
