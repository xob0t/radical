// Regression tests for:
// 1. Negative-determinant world transforms flipping front_ccw (= into_texture ^ (det3 < 0))
//    and setting unity_WorldTransformParams.w = -1 across PassDrawPlan, draw_pass_resolved,
//    prepare_pass, CachedDrawBinding (cold & hot paths), sprite overrides, and legacy prepass.
// 2. Unity 2020 direct Camera.allowHDR getter/setter icalls.
// 3. GL.GetGPUProjectionMatrix_Injected icall forwarding to render::gpu_projection().
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/shader.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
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

struct SpyProg final : gfx::Program {
    bool reads_slots = false;
    bool reads_texture_slot(int) const override { return reads_slots; }
};

struct SpyDevice final : gfx::Device {
    std::vector<gfx::DrawCall> draws;
    std::vector<uint8_t> last_vs_cb0;
    std::vector<uint8_t> last_ps_cb0;
    std::unique_ptr<gfx::Texture> bb_depth;

    SpyDevice() {
        gfx::TextureDesc d;
        d.width = 64;
        d.height = 64;
        d.format = gfx::Format::D24S8;
        d.render_target = true;
        bb_depth = std::make_unique<gfx::Texture>();
        bb_depth->desc = d;
    }

    gfx::Texture* backbuffer_depth() override { return bb_depth.get(); }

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
        auto p = std::make_unique<SpyProg>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (slot != 0 || !data || !size) return;
        const auto* bytes = static_cast<const uint8_t*>(data);
        if (stage == gfx::Stage::Vertex) last_vs_cb0.assign(bytes, bytes + size);
        else if (stage == gfx::Stage::Fragment) last_ps_cb0.assign(bytes, bytes + size);
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override { draws.push_back(c); }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

float read_f32(const std::vector<uint8_t>& buf, size_t off) {
    float v = 0.0f;
    if (off + 4 <= buf.size()) std::memcpy(&v, buf.data() + off, 4);
    return v;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) {
        std::printf("FAIL: missing icall %s\n", name);
        std::exit(1);
    }
    return reinterpret_cast<F>(fn);
}

void make_triangle_call(Mesh& tri, detail::MeshCall& mc) {
    const Vector3 pos[3] = {{-1, -1, 2}, {0, 1, 2}, {1, -1, 2}};
    const uint32_t idx[3] = {0, 1, 2};
    tri.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
    tri.set_indices(-1, 0, idx, 3, true, 0);
    expect(detail::mesh_geometry(&tri, 0, mc), "triangle mesh geometry created");
}

CBLayout make_world_transform_params_cb() {
    CBLayout cb;
    cb.slot = 0;
    cb.size = 16;
    CBParam p;
    p.prop = property_id("unity_WorldTransformParams");
    p.offset = 0;
    p.rows = 4;
    p.columns = 1;
    cb.params.push_back(p);
    return cb;
}

void build_single_pass_shader(Shader& sh, bool with_world_params, int32_t cull_prop = -1) {
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.state.cull.prop = cull_prop;
    pass.state.cull.value = 2.0f;  // Cull Back
    pass.state.zwrite.value = 1.0f;
    auto vs = std::make_shared<SpyProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<SpyProg>();
    ps->stage = gfx::Stage::Fragment;
    pass.vs.variants.resize(1);
    pass.vs.variants[0].program = vs;
    pass.ps.variants.resize(1);
    pass.ps.variants[0].program = ps;
    if (with_world_params) {
        pass.vs.variants[0].cbs.push_back(make_world_transform_params_cb());
        pass.ps.variants[0].cbs.push_back(make_world_transform_params_cb());
    }
}

void test_matrix_det3() {
    expect_near(matrix_det3(Matrix4::identity()), 1.0f, 1e-6f, "det3(identity) == +1");
    expect_near(matrix_det3(Matrix4::scale(2.0f, 3.0f, 4.0f)), 24.0f, 1e-6f, "det3(positive scale) == +24");
    expect_near(matrix_det3(Matrix4::scale(-1.0f, 1.0f, 1.0f)), -1.0f, 1e-6f, "det3(-1,1,1) == -1");
    expect_near(matrix_det3(Matrix4::scale(1.0f, -1.0f, 1.0f)), -1.0f, 1e-6f, "det3(1,-1,1) == -1");
    expect_near(matrix_det3(Matrix4::scale(1.0f, 1.0f, -1.0f)), -1.0f, 1e-6f, "det3(1,1,-1) == -1");
    expect_near(matrix_det3(Matrix4::scale(-1.0f, -1.0f, -1.0f)), -1.0f, 1e-6f, "det3(-1,-1,-1) == -1");
    expect_near(matrix_det3(Matrix4::scale(-1.0f, -1.0f, 1.0f)), 1.0f, 1e-6f, "det3(-1,-1,1) == +1");
    const Quaternion rot{0.0f, 0.70710678f, 0.0f, 0.70710678f};  // 90 deg Y
    const Matrix4 mirrored = Matrix4::trs({1.0f, 2.0f, 3.0f}, rot, {1.0f, -2.0f, 3.0f});
    expect_near(matrix_det3(mirrored), -6.0f, 1e-5f, "det3(rotated mirrored TRS) == -6");
}

void test_draw_paths_winding_and_world_params(SpyDevice& spy) {
    Mesh tri;
    detail::MeshCall mc{};
    make_triangle_call(tri, mc);

    Shader sh;
    build_single_pass_shader(sh, true);
    Material mat;
    mat.shader = &sh;

    RenderTexture rt;
    rt.width = 64;
    rt.height = 64;
    rt.color_format = fmt::R8G8B8A8_UNorm;
    rt.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(rt.create(), "winding test: RT created");

    const Matrix4 id = Matrix4::identity();
    const Matrix4 neg = Matrix4::scale(1.0f, -1.0f, 1.0f);
    const Matrix4 pos_even = Matrix4::scale(-1.0f, -1.0f, 1.0f);

    auto check_last = [&](bool expected_ccw, float expected_w, const char* label) {
        expect(!spy.draws.empty(), label);
        if (spy.draws.empty()) return;
        expect_eq(spy.draws.back().state.front_ccw, expected_ccw, label);
        expect_near(read_f32(spy.last_vs_cb0, 0), 0.0f, 0.0f, label);
        expect_near(read_f32(spy.last_vs_cb0, 4), 0.0f, 0.0f, label);
        expect_near(read_f32(spy.last_vs_cb0, 8), 0.0f, 0.0f, label);
        expect_near(read_f32(spy.last_vs_cb0, 12), expected_w, 0.0f, label);
        expect_near(read_f32(spy.last_ps_cb0, 12), expected_w, 0.0f, label);
    };

    // --- 1. PassDrawPlan fast path (submit_mesh_draw) with screen target (into_texture=false) ---
    set_active_target(nullptr);
    spy.draws.clear();
    submit_mesh_draw(&tri, 0, id, &mat, nullptr);
    check_last(false, 1.0f, "PassDrawPlan screen + identity: front_ccw=false, w=+1");

    spy.draws.clear();
    submit_mesh_draw(&tri, 0, neg, &mat, nullptr);
    check_last(true, -1.0f, "PassDrawPlan screen + neg det: front_ccw=true, w=-1");

    // Returning to identity after neg det must refresh per_draw_env_patches (last_world_identity was false).
    spy.draws.clear();
    submit_mesh_draw(&tri, 0, id, &mat, nullptr);
    check_last(false, 1.0f, "PassDrawPlan screen + identity after neg det: front_ccw=false, w=+1");

    spy.draws.clear();
    submit_mesh_draw(&tri, 0, pos_even, &mat, nullptr);
    check_last(false, 1.0f, "PassDrawPlan screen + even neg scale: front_ccw=false, w=+1");

    // --- 2. PassDrawPlan fast path with RenderTexture target (into_texture=true) ---
    set_active_target(&rt);
    spy.draws.clear();
    submit_mesh_draw(&tri, 0, id, &mat, nullptr);
    check_last(true, 1.0f, "PassDrawPlan texture + identity: front_ccw=true, w=+1");

    spy.draws.clear();
    submit_mesh_draw(&tri, 0, neg, &mat, nullptr);
    check_last(false, -1.0f, "PassDrawPlan texture + neg det: front_ccw=false, w=-1");

    // --- 3. draw_pass_resolved (non-plan path via override_props) ---
    PropertySheet ovr;
    ovr.set_float(property_id("_UnusedOvr"), 1.0f);
    set_active_target(nullptr);
    spy.draws.clear();
    expect(submit_draw_call(&mat, &ovr, nullptr, neg, false, mc.call), "draw_pass_resolved screen + neg det ran");
    check_last(true, -1.0f, "draw_pass_resolved screen + neg det: front_ccw=true, w=-1");

    set_active_target(&rt);
    spy.draws.clear();
    expect(submit_draw_call(&mat, &ovr, nullptr, neg, false, mc.call), "draw_pass_resolved texture + neg det ran");
    check_last(false, -1.0f, "draw_pass_resolved texture + neg det: front_ccw=false, w=-1");

    // --- 4. prepare_pass + submit_pass ---
    {
        const ShaderData& sd = *sh.data;
        const ShaderPass& pass = sd.subshaders[0].passes[0];
        const detail::Props props{nullptr, &mat.props, &sd, nullptr};
        detail::PreparedPass pp;
        set_active_target(nullptr);
        spy.draws.clear();
        expect(detail::prepare_pass(sd, pass, props, {}, detail::make_env(neg), pp), "prepare_pass screen + neg det");
        detail::submit_pass(pp, mc.call);
        check_last(true, -1.0f, "prepare_pass screen + neg det: front_ccw=true, w=-1");

        set_active_target(&rt);
        spy.draws.clear();
        expect(detail::prepare_pass(sd, pass, props, {}, detail::make_env(neg), pp), "prepare_pass texture + neg det");
        detail::submit_pass(pp, mc.call);
        check_last(false, -1.0f, "prepare_pass texture + neg det: front_ccw=false, w=-1");
    }

    // --- 5. CachedDrawBinding (cold & hot paths, with WorldTransformParams and with empty env_params) ---
    {
        CachedDrawBinding binding;
        set_active_target(nullptr);
        spy.draws.clear();
        expect(submit_draw_call_cached(binding, &mat, nullptr, nullptr, id, false, mc.call, false, false),
               "CachedDrawBinding cold id");
        check_last(false, 1.0f, "CachedDrawBinding cold screen + id: front_ccw=false, w=+1");

        spy.draws.clear();
        expect(submit_draw_call_cached(binding, &mat, nullptr, nullptr, neg, false, mc.call, false, false),
               "CachedDrawBinding hot neg");
        check_last(true, -1.0f, "CachedDrawBinding hot screen + neg det: front_ccw=true, w=-1");

        spy.draws.clear();
        expect(submit_draw_call_cached(binding, &mat, nullptr, nullptr, id, false, mc.call, false, false),
               "CachedDrawBinding hot back to id");
        check_last(false, 1.0f, "CachedDrawBinding hot screen + back to id: front_ccw=false, w=+1");

        // Shader with NO env_params: front_ccw must still flip when world changes on CachedDrawBinding hot path.
        Shader sh_empty;
        build_single_pass_shader(sh_empty, false);
        Material mat_empty;
        mat_empty.shader = &sh_empty;
        CachedDrawBinding empty_binding;
        spy.draws.clear();
        expect(submit_draw_call_cached(empty_binding, &mat_empty, nullptr, nullptr, id, false, mc.call, false, false),
               "CachedDrawBinding empty-env cold id");
        expect(!spy.draws.empty() && !spy.draws.back().state.front_ccw,
               "CachedDrawBinding empty-env cold screen + id: front_ccw=false");
        spy.draws.clear();
        expect(submit_draw_call_cached(empty_binding, &mat_empty, nullptr, nullptr, neg, false, mc.call, false, false),
               "CachedDrawBinding empty-env hot neg");
        expect(!spy.draws.empty() && spy.draws.back().state.front_ccw,
               "CachedDrawBinding empty-env hot screen + neg det: front_ccw=true");
        spy.draws.clear();
        expect(submit_draw_call_cached(empty_binding, &mat_empty, nullptr, nullptr, id, false, mc.call, false, false),
               "CachedDrawBinding empty-env hot back to id");
        expect(!spy.draws.empty() && !spy.draws.back().state.front_ccw,
               "CachedDrawBinding empty-env hot screen + back to id: front_ccw=false");
    }

    // --- 6. Sprite override plan path (both without and with state override) ---
    {
        const int32_t cull_prop = property_id("_TestSpriteCull");
        Shader sh_sp;
        build_single_pass_shader(sh_sp, true, cull_prop);
        Material mat_sp;
        mat_sp.shader = &sh_sp;

        set_active_target(nullptr);
        spy.draws.clear();
        expect(submit_sprite_draw_with_overrides(&mat_sp, nullptr, nullptr, nullptr, 0, nullptr, neg, mc.call, false),
               "sprite overrides (no state ovr) screen + neg det");
        check_last(true, -1.0f, "sprite overrides (no state ovr) screen + neg det: front_ccw=true, w=-1");

        PropertySheet mpb;
        mpb.set_float(cull_prop, 1.0f);  // Cull Front state override
        set_active_target(&rt);
        spy.draws.clear();
        expect(submit_sprite_draw_with_overrides(&mat_sp, nullptr, nullptr, nullptr, 0, &mpb, neg, mc.call, false),
               "sprite overrides (state ovr) texture + neg det");
        check_last(false, -1.0f, "sprite overrides (state ovr) texture + neg det: front_ccw=false, w=-1");
        expect(!spy.draws.empty() && spy.draws.back().state.cull == 1,
               "sprite overrides (state ovr) kept overridden cull=1");
    }

    // --- 7. Legacy prepass cached fast path (DeferredLighting) ---
    {
        Shader sh_leg;
        sh_leg.data = std::make_shared<ShaderData>();
        sh_leg.data->ok = true;
        sh_leg.data->subshaders.resize(1);
        auto vs = std::make_shared<SpyProg>();
        vs->stage = gfx::Stage::Vertex;
        auto ps = std::make_shared<SpyProg>();
        ps->stage = gfx::Stage::Fragment;
        ps->reads_slots = false;
        {
            auto& bp = sh_leg.data->subshaders[0].passes.emplace_back();
            bp.tags["LightMode"] = "PrePassBase";
            bp.state.cull.value = 2.0f;
            bp.state.ztest.value = 4.0f;
            bp.state.zwrite.value = 1.0f;
            bp.vs.variants.resize(1);
            bp.vs.variants[0].program = vs;
            bp.vs.variants[0].cbs.push_back(make_world_transform_params_cb());
            bp.ps.variants.resize(1);
            bp.ps.variants[0].program = ps;
        }
        {
            auto& fp = sh_leg.data->subshaders[0].passes.emplace_back();
            fp.tags["LightMode"] = "PrePassFinal";
            fp.state.cull.value = 2.0f;
            fp.state.ztest.value = 3.0f;
            fp.state.zwrite.value = 0.0f;
            fp.vs.variants.resize(1);
            fp.vs.variants[0].program = vs;
            fp.vs.variants[0].cbs.push_back(make_world_transform_params_cb());
            fp.ps.variants.resize(1);
            fp.ps.variants[0].program = ps;
            fp.ps.variants[0].cbs.push_back(make_world_transform_params_cb());
            fp.ps.variants[0].textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
        }
        Material mat_leg;
        mat_leg.shader = &sh_leg;

        GameObject cam_go;
        Transform cam_tr;
        Camera cam;
        cam_go.add_component(&cam_tr);
        cam_go.add_component(&cam);
        cam.target_texture = &rt;
        cam.orthographic = false;
        cam.rendering_path = Camera::DeferredLighting;

        spy.draws.clear();
        queue_mesh(&tri, 0, neg, &mat_leg, 0, &cam, nullptr);
        render_camera_scene(&cam);
        check_last(false, -1.0f, "LegacyPrepass texture + neg det: front_ccw=false, w=-1");

        spy.draws.clear();
        queue_mesh(&tri, 0, id, &mat_leg, 0, &cam, nullptr);
        render_camera_scene(&cam);
        check_last(true, 1.0f, "LegacyPrepass texture + identity: front_ccw=true, w=+1");
    }

    set_active_target(nullptr);
    rt.release();
}

void test_camera_allow_hdr_direct_and_gl_gpu_projection() {
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** p, void* v) { *p = v; };

    auto get_hdr_direct = icall<bool (*)(Il2CppObject*)>("UnityEngine.Camera::get_allowHDR()");
    auto set_hdr_direct = icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Camera::set_allowHDR(System.Boolean)");
    auto get_hdr_inj = icall<bool (*)(intptr_t)>("UnityEngine.Camera::get_allowHDR_Injected(System.IntPtr)");

    auto* cam = new Camera();
    Il2CppObject* wrapper = static_cast<Il2CppObject*>(std::calloc(1, sizeof(intptr_t)));
    managed::bind_wrapper(cam, wrapper);

    expect(get_hdr_direct(wrapper), "direct Camera.allowHDR defaults to true");
    expect(!get_hdr_direct(nullptr), "direct Camera.allowHDR on null returns false");
    set_hdr_direct(nullptr, false);  // safe no-op

    set_hdr_direct(wrapper, false);
    expect(!cam->allow_hdr && !get_hdr_direct(wrapper) && !get_hdr_inj(intptr_t(cam)),
           "direct Camera.allowHDR = false updates native Camera");

    set_hdr_direct(wrapper, true);
    expect(cam->allow_hdr && get_hdr_direct(wrapper) && get_hdr_inj(intptr_t(cam)),
           "direct Camera.allowHDR = true updates native Camera");

    auto get_gpu_proj = icall<void (*)(const Matrix4*, bool, Matrix4*)>(
        "UnityEngine.GL::GetGPUProjectionMatrix_Injected(UnityEngine.Matrix4x4&,System.Boolean,UnityEngine.Matrix4x4&)");

    const Matrix4 persp = Matrix4::perspective(60.0f, 16.0f / 9.0f, 0.5f, 100.0f);
    const Matrix4 ortho = Matrix4::ortho(-2.0f, 2.0f, -1.0f, 1.0f, 0.1f, 50.0f);

    for (bool into_tex : {false, true}) {
        Matrix4 out_p{}, out_o{};
        get_gpu_proj(&persp, into_tex, &out_p);
        get_gpu_proj(&ortho, into_tex, &out_o);
        const Matrix4 exp_p = gpu_projection(persp, into_tex);
        const Matrix4 exp_o = gpu_projection(ortho, into_tex);
        expect(out_p.bit_equals(exp_p),
               into_tex ? "GL.GetGPUProjectionMatrix perspective (into_texture=true)"
                        : "GL.GetGPUProjectionMatrix perspective (into_texture=false)");
        expect(out_o.bit_equals(exp_o),
               into_tex ? "GL.GetGPUProjectionMatrix ortho (into_texture=true)"
                        : "GL.GetGPUProjectionMatrix ortho (into_texture=false)");
    }

    // In-place aliasing (proj == ret) and null pointers are safe.
    Matrix4 aliased = persp;
    get_gpu_proj(&aliased, true, &aliased);
    expect(aliased.bit_equals(gpu_projection(persp, true)), "GL.GetGPUProjectionMatrix supports proj == ret aliasing");
    get_gpu_proj(nullptr, false, &aliased);
    get_gpu_proj(&persp, false, nullptr);
}

}  // namespace

RADICAL_TEST_MAIN() {
    SpyDevice spy;
    set_device_for_test(&spy);

    test_matrix_det3();
    test_draw_paths_winding_and_world_params(spy);
    test_camera_allow_hdr_direct_and_gl_gpu_projection();

    detail::flush_legacy_prepass();
    set_device_for_test(nullptr);
    return radical::test::summary("negative_scale_winding");
}
