// Unit tests for UnityPerFrame ambient uniform binding (`glstate_lightmodel_ambient`, `unity_AmbientSky`,
// `unity_AmbientEquator`, `unity_AmbientGround`, legacy `unity_Ambient`) across unlit and lit passes,
// PassDrawPlan, CachedDrawBinding, batched unlit sprites, color spaces, and mid-frame/scene RenderSettings updates.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/geometry_pool.h"
#include "render/lighting.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct CapturedCB {
    std::vector<uint8_t> bytes;
    uint64_t version = 0;
};

struct AmbientTestDevice final : gfx::Device {
    int draw_calls = 0;
    uint32_t last_index_count = 0;
    CapturedCB vs_cb[4];
    CapturedCB ps_cb[4];

    void clear_captures() {
        draw_calls = 0;
        last_index_count = 0;
        for (auto& c : vs_cb) c = CapturedCB{};
        for (auto& c : ps_cb) c = CapturedCB{};
    }

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<TestBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<TestBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<TestBuffer*>(buf)->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        set_constants_versioned(stage, slot, data, size, 0);
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size,
                                 uint64_t content_version) override {
        if (slot < 0 || slot >= 4 || !data || !size) return;
        CapturedCB& dst = (stage == gfx::Stage::Vertex) ? vs_cb[slot] : ps_cb[slot];
        const auto* bytes = static_cast<const uint8_t*>(data);
        dst.bytes.assign(bytes, bytes + size);
        dst.version = content_version;
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        ++draw_calls;
        last_index_count = c.index_count;
    }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

CBParam make_vec4_param(const char* name, int offset) {
    CBParam p;
    p.name = name;
    p.prop = property_id(name);
    p.offset = offset;
    p.rows = 4;
    p.columns = 1;
    return p;
}

void read_vec4(const std::vector<uint8_t>& bytes, size_t offset, float out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (offset + 16 <= bytes.size()) std::memcpy(out, bytes.data() + offset, 16);
}

void expect_vec4(const float got[4], const float want[4], const char* what, float eps = 1e-4f) {
    const bool ok = std::fabs(got[0] - want[0]) <= eps && std::fabs(got[1] - want[1]) <= eps &&
                    std::fabs(got[2] - want[2]) <= eps && std::fabs(got[3] - want[3]) <= eps;
    if (!ok) {
        std::printf("  got (%.5f, %.5f, %.5f, %.5f), want (%.5f, %.5f, %.5f, %.5f)\n",
                    double(got[0]), double(got[1]), double(got[2]), double(got[3]),
                    double(want[0]), double(want[1]), double(want[2]), double(want[3]));
    }
    expect(ok, what);
}

void expect_cb_vec4(const std::vector<uint8_t>& bytes, size_t offset, const float want[4], const char* what,
                    float eps = 1e-4f) {
    float got[4];
    read_vec4(bytes, offset, got);
    expect_vec4(got, want, what, eps);
}

float srgb_to_lin_ref(float c) {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

// Shader with all 5 ambient uniforms in PS CB0 (offsets 0, 16, 32, 48, 64), optionally plus
// lit uniforms in PS CB1 (offsets 0, 16, 32) and canonical MVP in VS CB0.
Shader* make_ambient_shader(AmbientTestDevice& dev, const char* light_mode_tag, bool include_lit_uniforms,
                            bool sprite_mvp_vs = false) {
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    sh->data->ok = true;
    sh->data->render_queue = 3000;
    SubShader sub;
    ShaderPass pass;
    if (light_mode_tag) pass.tags["LightMode"] = light_mode_tag;

    {
        ProgramVariant vs;
        vs.materialized = true;
        vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
        if (sprite_mvp_vs) {
            vs.canonical_mvp_transform = true;
            vs.canonical_transform_order[0] = 1;
            vs.canonical_transform_order[1] = 0;
            vs.canonical_transform_order[2] = 2;
            CBLayout cb0;
            cb0.slot = 0;
            cb0.size = 64;
            CBParam mvp;
            mvp.name = "glstate_matrix_mvp";
            mvp.prop = property_id("glstate_matrix_mvp");
            mvp.offset = 0;
            mvp.matrix = true;
            mvp.rows = 4;
            mvp.columns = 4;
            cb0.params.push_back(mvp);
            vs.cbs.push_back(std::move(cb0));
        } else {
            // Also read glstate_lightmodel_ambient in VS CB0 to exercise vertex-stage ambient binding.
            CBLayout cb0;
            cb0.slot = 0;
            cb0.size = 16;
            cb0.params.push_back(make_vec4_param("glstate_lightmodel_ambient", 0));
            vs.cbs.push_back(std::move(cb0));
        }
        pass.vs.variants.push_back(std::move(vs));
    }
    {
        ProgramVariant ps;
        ps.materialized = true;
        ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
        CBLayout cb0;
        cb0.slot = 0;
        cb0.size = 80;
        cb0.params.push_back(make_vec4_param("glstate_lightmodel_ambient", 0));
        cb0.params.push_back(make_vec4_param("unity_AmbientSky", 16));
        cb0.params.push_back(make_vec4_param("unity_AmbientEquator", 32));
        cb0.params.push_back(make_vec4_param("unity_AmbientGround", 48));
        cb0.params.push_back(make_vec4_param("unity_Ambient", 64));
        ps.cbs.push_back(std::move(cb0));
        if (include_lit_uniforms) {
            CBLayout cb1;
            cb1.slot = 1;
            cb1.size = 48;
            cb1.params.push_back(make_vec4_param("_WorldSpaceLightPos0", 0));
            cb1.params.push_back(make_vec4_param("_LightColor0", 16));
            cb1.params.push_back(make_vec4_param("unity_SHAr", 32));
            ps.cbs.push_back(std::move(cb1));
        }
        pass.ps.variants.push_back(std::move(ps));
    }

    sub.passes.push_back(std::move(pass));
    sh->data->subshaders.push_back(std::move(sub));
    return sh;
}

gfx::DrawCall make_dummy_draw_call() {
    gfx::DrawCall c;
    c.index_count = 6;
    c.topology = gfx::Topology::Triangles;
    return c;
}

Texture2D* make_1x1_tex() {
    auto* t = new Texture2D();
    t->width = 1;
    t->height = 1;
    t->texture_format = 4;
    t->pixels = {255, 255, 255, 255};
    t->dirty = true;
    return t;
}

Sprite* make_quad_sprite(Texture2D* tex) {
    auto* s = new Sprite();
    s->texture = tex;
    s->pixels_per_unit = 1.0f;
    s->rect = {0, 0, 1, 1};
    s->positions = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}, {-0.5f, 0.5f, 0}};
    s->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    s->indices = {0, 1, 2, 0, 2, 3};
    s->recompute_bounds();
    return s;
}

}  // namespace

RADICAL_TEST_MAIN() {
    AmbientTestDevice dev;
    set_device_for_test(&dev);

    RenderSettings& rs = active_render_settings();
    const int32_t saved_mode = rs.ambient_mode;
    const Color saved_sky = rs.ambient_sky;
    const Color saved_eq = rs.ambient_equator;
    const Color saved_gr = rs.ambient_ground;
    const float saved_int = rs.ambient_intensity;
    auto& mutable_settings = const_cast<assets::Settings&>(assets::settings());
    const int32_t saved_cs = mutable_settings.active_color_space;

    // -----------------------------------------------------------------------------------------------------------------
    // 1. glstate_lightmodel_ambient == ambient_sky * 0.5f (so * 2.0 == ambient_sky) across Gamma/Linear & modes.
    // -----------------------------------------------------------------------------------------------------------------
    {
        mutable_settings.active_color_space = 0;  // Gamma
        rs.ambient_mode = 3;  // Flat
        rs.ambient_sky = {0.6f, 0.4f, 0.2f, 1.0f};
        rs.ambient_equator = {0.3f, 0.25f, 0.15f, 1.0f};
        rs.ambient_ground = {0.1f, 0.08f, 0.05f, 1.0f};
        rs.changed();

        const FrameAmbient& fa = frame_ambient();
        const float want_sky[4] = {0.6f, 0.4f, 0.2f, 1.0f};
        const float want_eq[4] = {0.3f, 0.25f, 0.15f, 1.0f};
        const float want_gr[4] = {0.1f, 0.08f, 0.05f, 1.0f};
        const float want_lm[4] = {0.3f, 0.2f, 0.1f, 0.5f};
        expect_vec4(fa.sky, want_sky, "gamma: frame_ambient.sky matches RenderSettings.ambient_sky");
        expect_vec4(fa.equator, want_eq, "gamma: frame_ambient.equator matches RenderSettings.ambient_equator");
        expect_vec4(fa.ground, want_gr, "gamma: frame_ambient.ground matches RenderSettings.ambient_ground");
        expect_vec4(fa.lightmodel, want_lm, "gamma: glstate_lightmodel_ambient == ambient_sky * 0.5f (not * 2.0f)");
        const float doubled[4] = {fa.lightmodel[0] * 2.0f, fa.lightmodel[1] * 2.0f, fa.lightmodel[2] * 2.0f,
                                  fa.lightmodel[3] * 2.0f};
        expect_vec4(doubled, fa.sky, "gamma: glstate_lightmodel_ambient * 2.0 == ambient_sky");

        // LightBlock::lightmodel_ambient via object_lights() must match FrameAmbient exactly.
        const ObjectLights& ol = object_lights();
        expect(ol.base != nullptr, "object_lights().base is non-null");
        if (ol.base) {
            expect_vec4(ol.base->lightmodel_ambient, want_lm, "LightBlock::lightmodel_ambient == ambient_sky * 0.5f");
            expect_vec4(ol.base->ambient_sky, want_sky, "LightBlock::ambient_sky matches frame_ambient.sky");
        }

        // Trilight and Skybox modes preserve the exact same ambient color / half-scale relation.
        for (int32_t mode : {1, 0}) {
            rs.ambient_mode = mode;
            rs.changed();
            const FrameAmbient& fm = frame_ambient();
            expect_vec4(fm.lightmodel, want_lm, "trilight/skybox: glstate_lightmodel_ambient == ambient_sky * 0.5f");
        }

        // Linear color space: ambient colors converted sRGB -> Linear, and lightmodel is halved linear.
        mutable_settings.active_color_space = 1;  // Linear
        rs.ambient_mode = 3;
        rs.changed();
        const FrameAmbient& fl = frame_ambient();
        const float lin_sky[4] = {srgb_to_lin_ref(0.6f), srgb_to_lin_ref(0.4f), srgb_to_lin_ref(0.2f), 1.0f};
        const float lin_lm[4] = {lin_sky[0] * 0.5f, lin_sky[1] * 0.5f, lin_sky[2] * 0.5f, 0.5f};
        expect_vec4(fl.sky, lin_sky, "linear: frame_ambient.sky is sRGB->linear");
        expect_vec4(fl.lightmodel, lin_lm, "linear: glstate_lightmodel_ambient == linear_sky * 0.5f");
        const float lin_doubled[4] = {fl.lightmodel[0] * 2.0f, fl.lightmodel[1] * 2.0f, fl.lightmodel[2] * 2.0f,
                                      fl.lightmodel[3] * 2.0f};
        expect_vec4(lin_doubled, fl.sky, "linear: glstate_lightmodel_ambient * 2.0 == linear_sky");

        mutable_settings.active_color_space = 0;  // back to Gamma for subsequent tests
        rs.changed();
    }

    // -----------------------------------------------------------------------------------------------------------------
    // 2. LightMode::Unlit (untagged + Always) receives ambient via write_param (prepare_pass), PassDrawPlan, and
    //    CachedDrawBinding, and updates on mid-frame & scene RenderSettings changes even with zero lit passes!
    // -----------------------------------------------------------------------------------------------------------------
    {
        rs.ambient_mode = 3;
        rs.ambient_sky = {0.8f, 0.5f, 0.2f, 1.0f};
        rs.ambient_equator = {0.4f, 0.3f, 0.2f, 1.0f};
        rs.ambient_ground = {0.2f, 0.1f, 0.05f, 1.0f};
        rs.changed();
        begin_camera_lighting();  // camera with ZERO lit passes

        const float sky1[4] = {0.8f, 0.5f, 0.2f, 1.0f};
        const float eq1[4] = {0.4f, 0.3f, 0.2f, 1.0f};
        const float gr1[4] = {0.2f, 0.1f, 0.05f, 1.0f};
        const float lm1[4] = {0.4f, 0.25f, 0.1f, 0.5f};

        for (const char* tag : {static_cast<const char*>(nullptr), "Always"}) {
            Shader* unlit_sh = make_ambient_shader(dev, tag, false);
            auto* mat = new Material();
            mat->shader = unlit_sh;
            const ShaderPass& pass = unlit_sh->data->subshaders[0].passes[0];
            expect(light_mode_of(pass) == LightMode::Unlit, "pass classified as LightMode::Unlit");

            // 2a. Direct write_param path via prepare_pass().
            detail::PreparedPass pp;
            detail::Props props{nullptr, &mat->props, unlit_sh->data.get(), nullptr};
            detail::DrawEnv env = detail::make_env(Matrix4::identity());
            expect(detail::prepare_pass(*unlit_sh->data, pass, props, mat->keywords, env, pp),
                   "unlit prepare_pass succeeds");
            expect(pp.constants.size() == 2, "unlit prepare_pass captures VS + PS CBs");
            if (pp.constants.size() == 2) {
                std::vector<uint8_t> vs_bytes(pp.data.begin() + ptrdiff_t(pp.constants[0].offset),
                                              pp.data.begin() + ptrdiff_t(pp.constants[0].offset + pp.constants[0].size));
                std::vector<uint8_t> ps_bytes(pp.data.begin() + ptrdiff_t(pp.constants[1].offset),
                                              pp.data.begin() + ptrdiff_t(pp.constants[1].offset + pp.constants[1].size));
                expect_cb_vec4(vs_bytes, 0, lm1, "unlit write_param VS: glstate_lightmodel_ambient");
                expect_cb_vec4(ps_bytes, 0, lm1, "unlit write_param PS: glstate_lightmodel_ambient");
                expect_cb_vec4(ps_bytes, 16, sky1, "unlit write_param PS: unity_AmbientSky");
                expect_cb_vec4(ps_bytes, 32, eq1, "unlit write_param PS: unity_AmbientEquator");
                expect_cb_vec4(ps_bytes, 48, gr1, "unlit write_param PS: unity_AmbientGround");
                expect_cb_vec4(ps_bytes, 64, sky1, "unlit write_param PS: legacy unity_Ambient");
            }

            // 2b. PassDrawPlan path via submit_draw_call() (build_pass_draw_plan + ensure_and_update_pass_draw_plan).
            const gfx::DrawCall dc = make_dummy_draw_call();
            dev.clear_captures();
            expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                   "unlit PassDrawPlan submit_draw_call succeeds");
            expect_cb_vec4(dev.vs_cb[0].bytes, 0, lm1, "unlit PassDrawPlan VS: glstate_lightmodel_ambient");
            expect_cb_vec4(dev.ps_cb[0].bytes, 0, lm1, "unlit PassDrawPlan PS: glstate_lightmodel_ambient");
            expect_cb_vec4(dev.ps_cb[0].bytes, 16, sky1, "unlit PassDrawPlan PS: unity_AmbientSky");
            expect_cb_vec4(dev.ps_cb[0].bytes, 32, eq1, "unlit PassDrawPlan PS: unity_AmbientEquator");
            expect_cb_vec4(dev.ps_cb[0].bytes, 48, gr1, "unlit PassDrawPlan PS: unity_AmbientGround");
            expect_cb_vec4(dev.ps_cb[0].bytes, 64, sky1, "unlit PassDrawPlan PS: legacy unity_Ambient");
            const uint64_t ps_ver_1 = dev.ps_cb[0].version;
            const uint64_t builds_1 = detail::pass_draw_plan_builds_for_test();

            // Steady-state re-draw keeps CB version unchanged and does not rebuild plan.
            dev.clear_captures();
            expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                   "unlit PassDrawPlan second draw succeeds");
            expect_eq(dev.ps_cb[0].version, ps_ver_1, "unlit PassDrawPlan steady-state keeps CB version stable");
            expect_eq(detail::pass_draw_plan_builds_for_test(), builds_1,
                      "unlit PassDrawPlan steady-state does not rebuild plan");

            // 2c. CachedDrawBinding path (UI / CanvasDrawCache).
            CachedDrawBinding cdb;
            dev.clear_captures();
            expect(submit_draw_call_cached(cdb, mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                   "unlit CachedDrawBinding initial draw succeeds");
            expect_cb_vec4(dev.ps_cb[0].bytes, 0, lm1, "unlit CachedDrawBinding PS: glstate_lightmodel_ambient");
            expect_cb_vec4(dev.ps_cb[0].bytes, 16, sky1, "unlit CachedDrawBinding PS: unity_AmbientSky");
            expect_cb_vec4(dev.ps_cb[0].bytes, 32, eq1, "unlit CachedDrawBinding PS: unity_AmbientEquator");
            expect_cb_vec4(dev.ps_cb[0].bytes, 48, gr1, "unlit CachedDrawBinding PS: unity_AmbientGround");
            const uint64_t cdb_ver_1 = dev.ps_cb[0].version;

            // Only run the mid-frame/scene/light-isolation checks once (on the untagged pass).
            if (tag == nullptr) {
                // Unrelated local light mutation must NOT spuriously bump FrameAmbient or unlit CB version.
                const uint64_t amb_ver_before_light = frame_ambient().version;
                auto* pt_go = new GameObject();
                auto* pt_tr = new Transform();
                pt_go->add_component(pt_tr);
                auto* pt = new Light();
                pt->type = Light::Point;
                pt->range = 5.0f;
                pt_go->add_component(pt);
                note_light_changed(pt);
                dev.clear_captures();
                expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                       "unlit PassDrawPlan draw after unrelated light change succeeds");
                expect_eq(frame_ambient().version, amb_ver_before_light,
                          "unrelated light change does not bump FrameAmbient::version");
                expect_eq(dev.ps_cb[0].version, ps_ver_1,
                          "unrelated light change does not bump unlit PassDrawPlan CB version");
                player::destroy_immediate(pt_go, true);

                // Mid-frame RenderSettings ambient change propagates to cached PassDrawPlan and CachedDrawBinding
                // WITHOUT rebuilding the PassDrawPlan!
                rs.ambient_sky = {0.2f, 0.7f, 0.9f, 1.0f};
                rs.ambient_equator = {0.15f, 0.35f, 0.45f, 1.0f};
                rs.ambient_ground = {0.05f, 0.1f, 0.12f, 1.0f};
                rs.changed();
                const float sky2[4] = {0.2f, 0.7f, 0.9f, 1.0f};
                const float eq2[4] = {0.15f, 0.35f, 0.45f, 1.0f};
                const float gr2[4] = {0.05f, 0.1f, 0.12f, 1.0f};
                const float lm2[4] = {0.1f, 0.35f, 0.45f, 0.5f};

                dev.clear_captures();
                expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                       "unlit PassDrawPlan draw after mid-frame ambient change succeeds");
                expect(dev.ps_cb[0].version != ps_ver_1, "mid-frame ambient change bumps PassDrawPlan CB version");
                expect_eq(detail::pass_draw_plan_builds_for_test(), builds_1,
                          "mid-frame ambient change patches PassDrawPlan in place without rebuilding");
                expect_cb_vec4(dev.vs_cb[0].bytes, 0, lm2, "mid-frame PassDrawPlan VS: updated lightmodel");
                expect_cb_vec4(dev.ps_cb[0].bytes, 0, lm2, "mid-frame PassDrawPlan PS: updated lightmodel");
                expect_cb_vec4(dev.ps_cb[0].bytes, 16, sky2, "mid-frame PassDrawPlan PS: updated unity_AmbientSky");
                expect_cb_vec4(dev.ps_cb[0].bytes, 32, eq2, "mid-frame PassDrawPlan PS: updated unity_AmbientEquator");
                expect_cb_vec4(dev.ps_cb[0].bytes, 48, gr2, "mid-frame PassDrawPlan PS: updated unity_AmbientGround");

                dev.clear_captures();
                expect(submit_draw_call_cached(cdb, mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                       "unlit CachedDrawBinding draw after mid-frame ambient change succeeds");
                expect(dev.ps_cb[0].version != cdb_ver_1, "mid-frame ambient change bumps CachedDrawBinding CB version");
                expect_cb_vec4(dev.ps_cb[0].bytes, 0, lm2, "mid-frame CachedDrawBinding PS: updated lightmodel");
                expect_cb_vec4(dev.ps_cb[0].bytes, 16, sky2, "mid-frame CachedDrawBinding PS: updated unity_AmbientSky");

                // Scene RenderSettings switch (new RenderSettings becoming active, then retiring) propagates cleanly.
                auto* scene_rs = new RenderSettings();
                scene_rs->ambient_mode = 3;
                scene_rs->ambient_sky = {0.9f, 0.2f, 0.4f, 1.0f};
                scene_rs->ambient_equator = {0.5f, 0.1f, 0.2f, 1.0f};
                scene_rs->ambient_ground = {0.1f, 0.05f, 0.05f, 1.0f};
                scene_rs->changed();
                const float sky3[4] = {0.9f, 0.2f, 0.4f, 1.0f};
                const float lm3[4] = {0.45f, 0.1f, 0.2f, 0.5f};

                dev.clear_captures();
                expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                       "unlit PassDrawPlan draw after scene RenderSettings switch succeeds");
                expect_cb_vec4(dev.ps_cb[0].bytes, 0, lm3, "scene switch PassDrawPlan PS: new scene lightmodel");
                expect_cb_vec4(dev.ps_cb[0].bytes, 16, sky3, "scene switch PassDrawPlan PS: new scene unity_AmbientSky");

                player::destroy_immediate(scene_rs, true);
                dev.clear_captures();
                expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                       "unlit PassDrawPlan draw after scene RenderSettings destroy succeeds");
                expect_cb_vec4(dev.ps_cb[0].bytes, 0, lm2, "scene unload restores previous RenderSettings lightmodel");
                expect_cb_vec4(dev.ps_cb[0].bytes, 16, sky2, "scene unload restores previous RenderSettings sky");

                // Resetting ambient to all zeros propagates back to zero.
                rs.ambient_sky = {0.0f, 0.0f, 0.0f, 0.0f};
                rs.ambient_equator = {0.0f, 0.0f, 0.0f, 0.0f};
                rs.ambient_ground = {0.0f, 0.0f, 0.0f, 0.0f};
                rs.changed();
                const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                dev.clear_captures();
                expect(submit_draw_call(mat, nullptr, nullptr, Matrix4::identity(), true, dc),
                       "unlit PassDrawPlan draw with zero ambient succeeds");
                expect_cb_vec4(dev.ps_cb[0].bytes, 0, zero4, "zero ambient updates lightmodel back to 0");
                expect_cb_vec4(dev.ps_cb[0].bytes, 16, zero4, "zero ambient updates unity_AmbientSky back to 0");

                // Restore rs to (sky1, eq1, gr1) for the "Always" iteration.
                rs.ambient_sky = {0.8f, 0.5f, 0.2f, 1.0f};
                rs.ambient_equator = {0.4f, 0.3f, 0.2f, 1.0f};
                rs.ambient_ground = {0.2f, 0.1f, 0.05f, 1.0f};
                rs.changed();
            }
        }
    }

    // -----------------------------------------------------------------------------------------------------------------
    // 3. Unlit sprites reading ambient uniforms remain batchable into 1 draw call in a camera with zero lit passes.
    // -----------------------------------------------------------------------------------------------------------------
    {
        rs.ambient_mode = 3;
        rs.ambient_sky = {0.5f, 0.6f, 0.7f, 1.0f};
        rs.ambient_equator = {0.25f, 0.3f, 0.35f, 1.0f};
        rs.ambient_ground = {0.1f, 0.12f, 0.14f, 1.0f};
        rs.changed();
        const float want_sky[4] = {0.5f, 0.6f, 0.7f, 1.0f};
        const float want_lm[4] = {0.25f, 0.3f, 0.35f, 0.5f};

        Shader* sp_sh = make_ambient_shader(dev, nullptr, false, /*sprite_mvp_vs=*/true);
        auto* sp_mat = new Material();
        sp_mat->shader = sp_sh;
        Texture2D* tex = make_1x1_tex();
        Sprite* sp = make_quad_sprite(tex);

        auto* cam_go = new GameObject();
        auto* cam_tr = new Transform();
        cam_tr->local_position = {0, 0, -10};
        cam_go->add_component(cam_tr);
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 10.0f;
        cam->near_clip = 0.1f;
        cam->far_clip = 100.0f;
        cam_go->add_component(cam);

        std::vector<GameObject*> sprite_gos;
        for (float x : {-2.0f, 0.0f, 2.0f}) {
            auto* go = new GameObject();
            auto* tr = new Transform();
            tr->local_position = {x, 0.0f, 0.0f};
            go->add_component(tr);
            auto* sr = new SpriteRenderer();
            sr->sprite = sp;
            sr->set_shared_material(0, sp_mat);
            sr->enabled = true;
            go->add_component(sr);
            sprite_gos.push_back(go);
        }

        detail::g_gl.view = Matrix4::trs({0, 0, 10}, {0, 0, 0, 1}, {1, 1, 1});
        detail::g_gl.proj = Matrix4::ortho(-10, 10, -10, 10, 0.1f, 100.0f);
        ++detail::g_gl_ver;
        set_sprite_extended_batch_for_test(1);

        dev.clear_captures();
        begin_camera_lighting();
        render_camera_scene_components(cam, 10);
        expect_eq(dev.draw_calls, 1, "unlit ambient sprites: 3 sprites still batch into 1 draw call");
        expect_eq(dev.last_index_count, 18u, "unlit ambient sprites: batched draw renders all 3 quads");
        expect_cb_vec4(dev.ps_cb[0].bytes, 0, want_lm, "unlit ambient sprites: batched PS glstate_lightmodel_ambient");
        expect_cb_vec4(dev.ps_cb[0].bytes, 16, want_sky, "unlit ambient sprites: batched PS unity_AmbientSky");

        // Mid-frame ambient update propagates on the next camera render (still zero lit passes!).
        rs.ambient_sky = {0.3f, 0.8f, 0.4f, 1.0f};
        rs.changed();
        const float want_sky2[4] = {0.3f, 0.8f, 0.4f, 1.0f};
        const float want_lm2[4] = {0.15f, 0.4f, 0.2f, 0.5f};
        dev.clear_captures();
        begin_camera_lighting();
        render_camera_scene_components(cam, 11);
        expect_eq(dev.draw_calls, 1, "unlit ambient sprites after change: still 1 batched draw call");
        expect_cb_vec4(dev.ps_cb[0].bytes, 0, want_lm2, "unlit ambient sprites after change: updated lightmodel");
        expect_cb_vec4(dev.ps_cb[0].bytes, 16, want_sky2, "unlit ambient sprites after change: updated sky");

        for (GameObject* go : sprite_gos) player::destroy_immediate(go, true);
        player::destroy_immediate(cam_go, true);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // 4. ForwardBase lit passes receive exact same ambient values alongside directional light & SH (and on zero-light
    //    unlit fallback!).
    // -----------------------------------------------------------------------------------------------------------------
    {
        rs.ambient_mode = 3;  // Flat
        rs.ambient_sky = {0.6f, 0.4f, 0.2f, 1.0f};
        rs.ambient_equator = {0.3f, 0.2f, 0.1f, 1.0f};
        rs.ambient_ground = {0.1f, 0.08f, 0.04f, 1.0f};
        rs.changed();

        const float want_sky[4] = {0.6f, 0.4f, 0.2f, 1.0f};
        const float want_eq[4] = {0.3f, 0.2f, 0.1f, 1.0f};
        const float want_gr[4] = {0.1f, 0.08f, 0.04f, 1.0f};
        const float want_lm[4] = {0.3f, 0.2f, 0.1f, 0.5f};

        Shader* lit_sh = make_ambient_shader(dev, "ForwardBase", /*include_lit_uniforms=*/true);
        auto* lit_mat = new Material();
        lit_mat->shader = lit_sh;
        const gfx::DrawCall dc = make_dummy_draw_call();

        auto* sun_go = new GameObject();
        auto* sun_tr = new Transform();
        sun_go->add_component(sun_tr);
        auto* sun = new Light();
        sun->type = Light::Directional;
        sun->color = {0.9f, 0.8f, 0.7f, 1.0f};
        sun->intensity = 1.0f;
        sun_go->add_component(sun);
        note_light_changed(sun);
        begin_camera_lighting();

        dev.clear_captures();
        expect(submit_draw_call(lit_mat, nullptr, nullptr, Matrix4::identity(), true, dc),
               "ForwardBase lit submit_draw_call succeeds");
        expect_cb_vec4(dev.vs_cb[0].bytes, 0, want_lm, "ForwardBase lit VS: glstate_lightmodel_ambient");
        expect_cb_vec4(dev.ps_cb[0].bytes, 0, want_lm, "ForwardBase lit PS: glstate_lightmodel_ambient");
        expect_cb_vec4(dev.ps_cb[0].bytes, 16, want_sky, "ForwardBase lit PS: unity_AmbientSky");
        expect_cb_vec4(dev.ps_cb[0].bytes, 32, want_eq, "ForwardBase lit PS: unity_AmbientEquator");
        expect_cb_vec4(dev.ps_cb[0].bytes, 48, want_gr, "ForwardBase lit PS: unity_AmbientGround");
        const float want_sun_col[4] = {0.9f, 0.8f, 0.7f, 1.0f};
        expect_cb_vec4(dev.ps_cb[1].bytes, 16, want_sun_col, "ForwardBase lit PS: _LightColor0 populated alongside ambient");
        float sh_ar[4];
        read_vec4(dev.ps_cb[1].bytes, 32, sh_ar);
        expect(sh_ar[3] > 0.0f, "ForwardBase lit PS: unity_SHAr.w populated alongside ambient");

        // Mid-frame ambient change updates ForwardBase PassDrawPlan too.
        rs.ambient_sky = {0.2f, 0.5f, 0.8f, 1.0f};
        rs.changed();
        const float want_sky2[4] = {0.2f, 0.5f, 0.8f, 1.0f};
        const float want_lm2[4] = {0.1f, 0.25f, 0.4f, 0.5f};
        dev.clear_captures();
        expect(submit_draw_call(lit_mat, nullptr, nullptr, Matrix4::identity(), true, dc),
               "ForwardBase lit draw after mid-frame ambient change succeeds");
        expect_cb_vec4(dev.ps_cb[0].bytes, 0, want_lm2, "ForwardBase lit PS: updated glstate_lightmodel_ambient");
        expect_cb_vec4(dev.ps_cb[0].bytes, 16, want_sky2, "ForwardBase lit PS: updated unity_AmbientSky");
        expect_cb_vec4(dev.ps_cb[1].bytes, 16, want_sun_col, "ForwardBase lit PS: _LightColor0 still intact");

        // Zero-light, zero-SH ForwardBase fallback (ambient_mode = Skybox with zero probe, no lights):
        // lighting_matters() is false so it runs the unlit pass, which still gets exact ambient colors!
        player::destroy_immediate(sun_go, true);
        rs.ambient_mode = 0;  // Skybox with zero ambient_probe -> f.sh_zero == true
        std::memset(rs.ambient_probe, 0, sizeof(rs.ambient_probe));
        rs.changed();
        begin_camera_lighting();
        dev.clear_captures();
        expect(submit_draw_call(lit_mat, nullptr, nullptr, Matrix4::identity(), true, dc),
               "ForwardBase zero-light/zero-SH fallback draw succeeds");
        expect_cb_vec4(dev.ps_cb[0].bytes, 0, want_lm2, "ForwardBase fallback PS: glstate_lightmodel_ambient");
        expect_cb_vec4(dev.ps_cb[0].bytes, 16, want_sky2, "ForwardBase fallback PS: unity_AmbientSky");
    }

    // Restore global state cleanly.
    mutable_settings.active_color_space = saved_cs;
    rs.ambient_mode = saved_mode;
    rs.ambient_sky = saved_sky;
    rs.ambient_equator = saved_eq;
    rs.ambient_ground = saved_gr;
    rs.ambient_intensity = saved_int;
    rs.changed();
    set_device_for_test(nullptr);

    return radical::test::summary("render_ambient_binding");
}
