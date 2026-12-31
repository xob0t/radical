// Regression tests for render cache and state bugs:
// 1. Mesh::drop_cpu_data() (via Mesh::upload_mesh_data(true)) invalidates Mesh::Extra::geo_cache so
//    subsequent Mesh::geometry() calls return the new GPU vertex spans instead of freed old spans.
// 2. Prepass captures camera matrices/flags by value in prepare() instead of holding a raw CamEnv*,
//    so mutating/destroying the source CamEnv before flush_legacy_prepass() does not corrupt resolve().
// 3. get_temporary() checks rt->mip_count != mips on pool reuse.
// 4. PrePassBase cached state in draw_legacy_prepass_cached() invalidates when global_properties() changes
//    (and PassDrawPlan::GlobalStateDep invalidates when transitioning between absent and 0.0f).
// 5. legacy_prepass_enqueue_final() compares sampler aniso when deduplicating bindings, and
//    RenderTexture::create_on() propagates no_reclaim to the depth attachment.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "core/object.h"
#include "render/ui.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/geometry_pool.h"
#include "render/lighting.h"
#include "render/material.h"
#include "render/scene_internal.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/visibility.h"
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

struct SlotProg final : gfx::Program {
    bool reads_slots = false;
    bool reads_texture_slot(int) const override { return reads_slots; }
};

struct SpyDevice final : gfx::Device {
    std::vector<gfx::DrawCall> draws;
    std::vector<gfx::Sampler> fragment_samplers;
    std::vector<uint8_t> last_ps_cb0;
    std::unique_ptr<gfx::Texture> bb_depth;
    bool fail_depth_no_reclaim = false;
    bool fail_color_no_reclaim = false;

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
        if (d.no_reclaim && gfx::is_depth(d.format) && fail_depth_no_reclaim) return nullptr;
        if (d.no_reclaim && !gfx::is_depth(d.format) && fail_color_no_reclaim) return nullptr;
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
        auto p = std::make_unique<SlotProg>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (stage == gfx::Stage::Fragment && slot == 0 && data && size > 0) {
            const auto* bytes = static_cast<const uint8_t*>(data);
            last_ps_cb0.assign(bytes, bytes + size);
        }
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage stage, int, const gfx::Sampler& s) override {
        if (stage == gfx::Stage::Fragment) fragment_samplers.push_back(s);
    }
    void draw(const gfx::DrawCall& c) override { draws.push_back(c); }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

// 1. Mesh::geometry() + Mesh::upload_mesh_data(true) must not return stale freed GPU vertex spans.
void test_mesh_drop_cpu_data_invalidates_geo_cache() {
    Mesh mesh;
    const Vector3 pos[3] = {{1.25f, 2.5f, 3.75f}, {-4.0f, 5.0f, -6.0f}, {7.5f, -8.5f, 9.5f}};
    const uint32_t idx0[3] = {0, 1, 2};
    const uint32_t idx1[3] = {2, 1, 0};
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
    // Two submeshes ensures Mesh::extra_ is allocated so extra_->geo_cache is active.
    mesh.set_submesh_count(2);
    mesh.set_indices(0, 0, idx0, 3, true, 0);
    mesh.set_indices(1, 0, idx1, 3, true, 0);

    gfx::DrawCall dc_before{};
    gfx::VertexAttrib attribs_before[Mesh::kChannels]{};
    expect(mesh.geometry(0, dc_before, attribs_before), "mesh: initial geometry() succeeds");
    expect(dc_before.stream_count == 1 && dc_before.streams[0].buffer != nullptr,
           "mesh: initial geometry() populates vertex stream");
    const gfx::VertexStream old_stream = dc_before.streams[0];

    mesh.upload_mesh_data(/*no_longer_readable=*/true);
    expect(!mesh.readable && !mesh.has_cpu_data(), "mesh: upload_mesh_data(true) drops CPU data");

    gfx::DrawCall dc_after{};
    gfx::VertexAttrib attribs_after[Mesh::kChannels]{};
    expect(mesh.geometry(0, dc_after, attribs_after), "mesh: geometry() after drop_cpu_data() succeeds");
    const MeshBlob* pos_blob = mesh.channel(0);
    expect(pos_blob != nullptr, "mesh: position blob header retained after drop_cpu_data()");
    expect(dc_after.stream_count == 1 && dc_after.streams[0].buffer != nullptr,
           "mesh: post-drop geometry() populates vertex stream");
    expect(dc_after.streams[0].buffer == geometry::buffer(gfx::BufferKind::Vertex, pos_blob->gpu_page) &&
               dc_after.streams[0].offset == pos_blob->gpu_offset,
           "mesh: post-drop geometry() stream matches new gpu_only_copy blob page and offset");
    expect(dc_after.streams[0].buffer != old_stream.buffer || dc_after.streams[0].offset != old_stream.offset,
           "mesh: post-drop geometry() does not return released pre-drop GPU span");

    // Verify the new GPU span contains the original vertex data.
    const auto* vb = static_cast<const TestBuffer*>(dc_after.streams[0].buffer);
    expect(vb && dc_after.streams[0].offset + sizeof(pos) <= vb->data.size(),
           "mesh: post-drop vertex stream is in bounds of backing GPU buffer");
    if (vb && dc_after.streams[0].offset + sizeof(pos) <= vb->data.size()) {
        Vector3 readback[3]{};
        std::memcpy(readback, vb->data.data() + dc_after.streams[0].offset, sizeof(pos));
        expect(std::memcmp(readback, pos, sizeof(pos)) == 0,
               "mesh: post-drop vertex stream contains the original vertex positions");
    }
}

// 2. get_temporary() must not reuse an idle RT when `mips` differs.
void test_get_temporary_respects_mips() {
    // Mipmapped RTs: mips == 0 (full chain) vs explicit mips == 3 vs mips == 4.
    RenderTexture* rt_m0 = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 0, 1u, 2, 1);
    expect(rt_m0 != nullptr && rt_m0->create(), "temp mips: create mips=0 (full chain) RT");
    expect_eq(rt_m0->mip_count, 0, "temp mips: mips=0 stored verbatim");
    expect(rt_m0->color && rt_m0->color->desc.mips == 6, "temp mips: 32x32 mips=0 creates 6 mip levels");
    release_temporary(rt_m0);

    RenderTexture* rt_m3 = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 3, 1u, 2, 1);
    expect(rt_m3 != nullptr && rt_m3 != rt_m0, "temp mips: mips=3 does not reuse mips=0 RT");
    expect(rt_m3 && rt_m3->create() && rt_m3->color && rt_m3->color->desc.mips == 3,
           "temp mips: mips=3 creates 3 mip levels");
    release_temporary(rt_m3);

    RenderTexture* rt_m4 = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 4, 1u, 2, 1);
    expect(rt_m4 != nullptr && rt_m4 != rt_m0 && rt_m4 != rt_m3,
           "temp mips: mips=4 does not reuse mips=0 or mips=3 RT");
    expect(rt_m4 && rt_m4->create() && rt_m4->color && rt_m4->color->desc.mips == 4,
           "temp mips: mips=4 creates 4 mip levels");
    release_temporary(rt_m4);

    // Matching mips must still reuse the pooled RT.
    RenderTexture* rt_m3_again = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 3, 1u, 2, 1);
    expect(rt_m3_again == rt_m3, "temp mips: matching mips=3 reuses pooled RT");
    release_temporary(rt_m3_again);

    RenderTexture* rt_m0_again = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 0, 1u, 2, 1);
    expect(rt_m0_again == rt_m0, "temp mips: matching mips=0 reuses pooled RT");
    release_temporary(rt_m0_again);

    // Non-mipmapped RTs with differing mips values (0 vs 1) also stay distinct.
    RenderTexture* rt_nomip0 = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 0, 0u, 2, 1);
    release_temporary(rt_nomip0);
    RenderTexture* rt_nomip1 = get_temporary(32, 32, fmt::R8G8B8A8_UNorm, fmt::None, 1, 1, 0u, 2, 1);
    expect(rt_nomip1 != nullptr && rt_nomip1 != rt_nomip0,
           "temp mips: flags=0 mips=1 does not reuse flags=0 mips=0 RT");
    release_temporary(rt_nomip1);
}

// 3. RenderTexture::create_on() propagates no_reclaim to depth attachment as well as color.
void test_render_texture_depth_no_reclaim(SpyDevice& spy) {
    RenderTexture rt;
    rt.width = 32;
    rt.height = 32;
    rt.color_format = fmt::R8G8B8A8_UNorm;
    rt.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(rt.create_on(&spy, /*fast_memory_only=*/true, /*no_reclaim=*/true),
           "rt no_reclaim: create_on(true, true) succeeds");
    expect(rt.color && rt.color->desc.no_reclaim, "rt no_reclaim: color texture receives no_reclaim=true");
    expect(rt.depth && rt.depth->desc.no_reclaim, "rt no_reclaim: depth texture receives no_reclaim=true");
    rt.release();

    expect(rt.create_on(&spy, /*fast_memory_only=*/false, /*no_reclaim=*/false),
           "rt no_reclaim: create_on(false, false) succeeds");
    expect(rt.color && !rt.color->desc.no_reclaim, "rt no_reclaim: color texture receives no_reclaim=false");
    expect(rt.depth && !rt.depth->desc.no_reclaim, "rt no_reclaim: depth texture receives no_reclaim=false");
    rt.release();

    // When depth allocation fails during optional prewarm (no_reclaim=true), create_on must roll back
    // the newly allocated color attachment so created() stays false and a subsequent normal checkout
    // retries and creates both color and depth cleanly.
    spy.fail_depth_no_reclaim = true;
    expect(!rt.create_on(&spy, /*fast_memory_only=*/true, /*no_reclaim=*/true),
           "rt no_reclaim: prewarm returns false when depth allocation fails under no_reclaim");
    expect(!rt.created() && !rt.color && !rt.depth,
           "rt no_reclaim: failed depth prewarm rolls back color so RT remains uncreated");
    // Normal checkout (no_reclaim=false) retries and succeeds with both attachments.
    set_active_target(&rt);
    expect(rt.created() && rt.color && rt.depth,
           "rt no_reclaim: subsequent normal binding retries and creates both color and depth");
    set_active_target(nullptr);
    rt.release();
    spy.fail_depth_no_reclaim = false;

    // Similarly, when color allocation fails under no_reclaim=true (even with fast_memory_only=false),
    // create_on must not leave an orphaned depth-only target behind.
    spy.fail_color_no_reclaim = true;
    expect(!rt.create_on(&spy, /*fast_memory_only=*/false, /*no_reclaim=*/true),
           "rt no_reclaim: prewarm returns false when color allocation fails under no_reclaim");
    expect(!rt.created() && !rt.color && !rt.depth,
           "rt no_reclaim: failed color prewarm does not allocate orphaned depth");
    spy.fail_color_no_reclaim = false;
}

// 4. PrePassBase cached state invalidates on global_properties() change (and material override wins/clears),
//    plus PassDrawPlan::GlobalStateDep handles absent <-> 0.0f transitions.
void test_prepass_base_state_global_invalidation(SpyDevice& spy) {
    const int32_t p_ztest = property_id("_TestPrepassBaseZTest");
    const int32_t p_zwrite = property_id("_TestPrepassBaseZWrite");
    const int32_t p_gcull = property_id("_TestGlobalPlanCull");

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto base_ps = std::make_shared<SlotProg>();
    base_ps->stage = gfx::Stage::Fragment;
    auto final_ps = std::make_shared<SlotProg>();
    final_ps->stage = gfx::Stage::Fragment;
    final_ps->reads_slots = false;  // takes the cached base_resolved_state fast path (single-pass eligible)

    {
        auto& bp = sh.data->subshaders[0].passes.emplace_back();
        bp.tags["LightMode"] = "PrePassBase";
        bp.state.cull.value = 0.0f;
        bp.state.ztest.prop = p_ztest;
        bp.state.ztest.value = 4.0f;   // LessEqual -> reversed-Z 7
        bp.state.zwrite.prop = p_zwrite;
        bp.state.zwrite.value = 1.0f;
        bp.vs.variants.resize(1);
        bp.vs.variants[0].program = vs;
        bp.ps.variants.resize(1);
        bp.ps.variants[0].program = base_ps;
    }
    {
        auto& fp = sh.data->subshaders[0].passes.emplace_back();
        fp.tags["LightMode"] = "PrePassFinal";
        fp.state.cull.value = 0.0f;
        fp.state.ztest.value = 3.0f;   // Equal
        fp.state.zwrite.value = 0.0f;
        fp.vs.variants.resize(1);
        fp.vs.variants[0].program = vs;
        fp.ps.variants.resize(1);
        fp.ps.variants[0].program = final_ps;
        fp.ps.variants[0].textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
    }

    Material mat;
    mat.shader = &sh;

    Mesh tri;
    const Vector3 pos[3] = {{-1, -1, 2}, {0, 1, 2}, {1, -1, 2}};
    const uint32_t idx[3] = {0, 1, 2};
    tri.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
    tri.set_indices(-1, 0, idx, 3, true, 0);

    RenderTexture target;
    target.width = 64;
    target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(target.create(), "prepass state: target created");

    GameObject cam_go;
    Transform cam_tr;
    Camera cam;
    cam_go.add_component(&cam_tr);
    cam_go.add_component(&cam);
    cam.target_texture = &target;
    cam.orthographic = false;
    cam.rendering_path = Camera::DeferredLighting;

    auto draw_once = [&]() {
        spy.draws.clear();
        queue_mesh(&tri, 0, Matrix4::identity(), &mat, 0, &cam, nullptr);
        render_camera_scene(&cam);
    };

    // Initial state: neither material nor global sets _TestPrepassBaseZTest -> default 4 (reversed-Z 7).
    global_properties().erase(p_ztest);
    global_properties().erase(p_zwrite);
    draw_once();
    expect(spy.draws.size() == 1 && spy.draws[0].state.zwrite && spy.draws[0].state.ztest == 7,
           "prepass state: initial default resolves ztest=7 (LessEqual reversed-Z) in single-pass bypass");

    // Global property changes -> cached base_resolved_state must invalidate and reflect ztest=8 (Always).
    global_properties().set_float(p_ztest, 8.0f);
    draw_once();
    expect(spy.draws.size() == 1 && spy.draws[0].state.zwrite && spy.draws[0].state.ztest == 8,
           "prepass state: global property update invalidates cached PrePassBase state (ztest=8)");

    // Global property sets ZWrite to 0 -> PrePassBase rejects deferred path (NotLegacy) and does not single-pass draw.
    global_properties().set_float(p_zwrite, 0.0f);
    draw_once();
    expect(spy.draws.empty() || !spy.draws[0].state.zwrite,
           "prepass state: global ZWrite=0 invalidates cached PrePassBase state");

    // Erase global ZWrite -> returns to default ZWrite=1 and single-pass draw with ztest=8.
    global_properties().erase(p_zwrite);
    draw_once();
    expect(spy.draws.size() == 1 && spy.draws[0].state.zwrite && spy.draws[0].state.ztest == 8,
           "prepass state: erasing global ZWrite restores default ZWrite=1");

    // Material override wins over global and stays unaffected by subsequent global changes.
    mat.props.set_float(p_ztest, 2.0f);  // Less -> reversed-Z 5
    draw_once();
    expect(spy.draws.size() == 1 && spy.draws[0].state.ztest == 5,
           "prepass state: material override wins over global (ztest=5)");
    global_properties().set_float(p_ztest, 6.0f);  // NotEqual
    draw_once();
    expect(spy.draws.size() == 1 && spy.draws[0].state.ztest == 5,
           "prepass state: global change does not override active material state property");

    // Erasing material override falls back to global (ztest=6).
    mat.props.erase(p_ztest);
    draw_once();
    expect(spy.draws.size() == 1 && spy.draws[0].state.ztest == 6,
           "prepass state: erasing material override falls back to current global value (ztest=6)");

    // Also test PassDrawPlan::GlobalStateDep absent -> 0.0f -> absent transition on a standard pass.
    {
        Shader unlit;
        unlit.data = std::make_shared<ShaderData>();
        unlit.data->ok = true;
        unlit.data->subshaders.resize(1);
        auto& pass = unlit.data->subshaders[0].passes.emplace_back();
        pass.state.cull.prop = p_gcull;
        pass.state.cull.value = 2.0f;  // default Back
        pass.vs.variants.resize(1);
        pass.vs.variants[0].program = vs;
        pass.ps.variants.resize(1);
        pass.ps.variants[0].program = base_ps;

        Material umat;
        umat.shader = &unlit;

        global_properties().erase(p_gcull);
        spy.draws.clear();
        queue_mesh(&tri, 0, Matrix4::identity(), &umat, 0, &cam, nullptr);
        render_camera_scene(&cam);
        expect(spy.draws.size() == 1 && spy.draws[0].state.cull == 2,
               "draw plan global state: absent property uses ShaderLab default cull=2");

        global_properties().set_float(p_gcull, 0.0f);
        spy.draws.clear();
        queue_mesh(&tri, 0, Matrix4::identity(), &umat, 0, &cam, nullptr);
        render_camera_scene(&cam);
        expect(spy.draws.size() == 1 && spy.draws[0].state.cull == 0,
               "draw plan global state: absent -> 0.0f updates cull to 0");

        global_properties().erase(p_gcull);
        spy.draws.clear();
        queue_mesh(&tri, 0, Matrix4::identity(), &umat, 0, &cam, nullptr);
        render_camera_scene(&cam);
        expect(spy.draws.size() == 1 && spy.draws[0].state.cull == 2,
               "draw plan global state: 0.0f -> absent restores default cull=2");
    }

    global_properties().erase(p_ztest);
    global_properties().erase(p_zwrite);
    global_properties().erase(p_gcull);
    target.release();
}

bool hlsl_compiler_available() {
#ifdef _WIN32
    HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
    return dll && GetProcAddress(dll, "D3DCompile") != nullptr;
#else
    return false;
#endif
}

// 5a. Portable Prepass tests (no HLSL compiler required): sampler aniso deduplication and
//     legacy_prepass_active() camera matching against a mutated CamEnv.
void test_prepass_sampler_aniso_dedup(SpyDevice& spy) {
    RenderTexture target;
    target.width = 64;
    target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(target.create(), "prepass sampler dedup: target created");
    set_active_target(&target);

    // Full-sized texture target with sample_normals=true and empty lights avoids screen-shader compilation.
    std::vector<PrepassLight> no_lights;
    Matrix4 view1 = Matrix4::identity();
    view1.m[12] = -3.0f;
    view1.m[13] = -4.0f;
    view1.m[14] = -5.0f;
    Matrix4 proj1 = Matrix4::identity();
    proj1.m[0] = 2.0f;
    proj1.m[5] = 2.0f;

    detail::CamEnv env;
    env.gl_ver = 101;
    env.view = view1;
    env.proj_gl = proj1;
    env.proj_gpu = proj1;
    env.vp = proj1 * view1;
    env.into_texture = true;
    env.target_w = 64;
    env.target_h = 64;

    const detail::LegacyTargets t = detail::legacy_targets(env, no_lights, /*hdr=*/true, /*sample_normals=*/true, 1);
    expect(t.normals != nullptr, "prepass sampler dedup: legacy_targets prepares normals-only batch");

    detail::legacy_prepass_begin_depth();

    auto dummy_vs = std::make_unique<SlotProg>();
    dummy_vs->stage = gfx::Stage::Vertex;
    auto dummy_ps = std::make_unique<SlotProg>();
    dummy_ps->stage = gfx::Stage::Fragment;
    gfx::Texture dummy_tex;
    gfx::DrawCall geom{};
    geom.index_count = 3;

    // Enqueue two final draws whose samplers differ ONLY in `aniso` (1 vs 8, and 2 vs 16).
    detail::PreparedPass::Tex tex1{gfx::Stage::Fragment, 0, &dummy_tex, 0,
                                   gfx::Sampler{gfx::Filter::Bilinear, gfx::Wrap::Repeat, gfx::Wrap::Repeat, 1}};
    detail::PreparedPass::Tex tex2{gfx::Stage::Fragment, 0, &dummy_tex, 0,
                                   gfx::Sampler{gfx::Filter::Bilinear, gfx::Wrap::Repeat, gfx::Wrap::Repeat, 8}};
    detail::PreparedPass::Samp smp1{gfx::Stage::Fragment, 1,
                                    gfx::Sampler{gfx::Filter::Bilinear, gfx::Wrap::Clamp, gfx::Wrap::Clamp, 2}};
    detail::PreparedPass::Samp smp2{gfx::Stage::Fragment, 1,
                                    gfx::Sampler{gfx::Filter::Bilinear, gfx::Wrap::Clamp, gfx::Wrap::Clamp, 16}};

    detail::LegacyFinalSubmission sub1{dummy_vs.get(), dummy_ps.get(), {}, nullptr, 0, &tex1, 1, &smp1, 1};
    detail::LegacyFinalSubmission sub2{dummy_vs.get(), dummy_ps.get(), {}, nullptr, 0, &tex2, 1, &smp2, 1};
    detail::legacy_prepass_enqueue_final(sub1, geom);
    detail::legacy_prepass_enqueue_final(sub2, geom);

    expect(detail::legacy_prepass_active(env), "prepass sampler dedup: legacy_prepass_active matches original CamEnv");

    // Mutate CamEnv and confirm legacy_prepass_active rejects the mismatched camera.
    Matrix4 view2 = Matrix4::identity();
    view2.m[12] = -99.0f;
    env.gl_ver = 202;
    env.view = view2;
    env.vp = view2;
    env.has_inv_v = false;
    env.into_texture = false;
    expect(!detail::legacy_prepass_active(env),
           "prepass sampler dedup: legacy_prepass_active rejects mutated camera environment");

    spy.fragment_samplers.clear();
    detail::flush_legacy_prepass();

    bool saw_a1 = false, saw_a8 = false, saw_a2 = false, saw_a16 = false;
    for (const gfx::Sampler& s : spy.fragment_samplers) {
        if (s.aniso == 1 && s.wrap_u == gfx::Wrap::Repeat) saw_a1 = true;
        if (s.aniso == 8 && s.wrap_u == gfx::Wrap::Repeat) saw_a8 = true;
        if (s.aniso == 2 && s.wrap_u == gfx::Wrap::Clamp) saw_a2 = true;
        if (s.aniso == 16 && s.wrap_u == gfx::Wrap::Clamp) saw_a16 = true;
    }
    expect(saw_a1 && saw_a8, "prepass sampler dedup: texture sampler change differing only in aniso is not dropped");
    expect(saw_a2 && saw_a16, "prepass sampler dedup: inline sampler change differing only in aniso is not dropped");

    set_active_target(nullptr);
    target.release();
}

// 5b. Prepass::draw_screen() camera matrix capture across CamEnv mutation (requires D3DCompile on Windows).
void test_prepass_cam_capture_screen_resolve(SpyDevice& spy) {
    if (!hlsl_compiler_available()) {
        std::printf("SKIP: prepass screen resolve camera capture (D3DCompile unavailable)\n");
        return;
    }

    RenderTexture target;
    target.width = 64;
    target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(target.create(), "prepass capture: target created");
    set_active_target(&target);

    std::vector<PrepassLight> lights(1);
    lights[0].source = {0, 0, 1, 0};  // directional
    lights[0].color = {1, 1, 1, 0};

    Matrix4 view1 = Matrix4::identity();
    view1.m[12] = -3.0f;  // inverse translation => eye = (+3, +4, +5)
    view1.m[13] = -4.0f;
    view1.m[14] = -5.0f;
    Matrix4 proj1 = Matrix4::identity();
    proj1.m[0] = 2.0f;
    proj1.m[5] = 2.0f;
    Matrix4 vp1 = proj1 * view1;
    const Matrix4 expected_clip_to_world = vp1.inverse();

    detail::CamEnv env;
    env.gl_ver = 301;
    env.view = view1;
    env.proj_gl = proj1;
    env.proj_gpu = proj1;
    env.vp = vp1;
    env.into_texture = true;
    env.target_w = 64;
    env.target_h = 64;

    const detail::LegacyTargets t = detail::legacy_targets(env, lights, /*hdr=*/true, /*sample_normals=*/false, 1);
    expect(t.buffer != nullptr && t.normals != nullptr, "prepass capture: legacy_targets prepares batch");

    detail::legacy_prepass_begin_depth();

    auto dummy_vs = std::make_unique<SlotProg>();
    dummy_vs->stage = gfx::Stage::Vertex;
    auto dummy_ps = std::make_unique<SlotProg>();
    dummy_ps->stage = gfx::Stage::Fragment;
    gfx::DrawCall geom{};
    geom.index_count = 3;
    detail::LegacyFinalSubmission sub{dummy_vs.get(), dummy_ps.get(), {}, nullptr, 0, nullptr, 0, nullptr, 0};
    detail::legacy_prepass_enqueue_final(sub, geom);

    // Mutate the source CamEnv before flush_legacy_prepass() to simulate current_cam_env() overwriting
    // its static s_cam (or a stack CamEnv going out of scope).
    Matrix4 view2 = Matrix4::identity();
    view2.m[12] = -99.0f;
    view2.m[13] = -88.0f;
    view2.m[14] = -77.0f;
    env.gl_ver = 302;
    env.view = view2;
    env.vp = view2;
    env.has_inv_v = false;
    env.into_texture = false;

    spy.last_ps_cb0.clear();
    detail::flush_legacy_prepass();

    // Verify draw_screen() used the captured clip_to_world (stored at offset 0 of the fragment CB).
    expect(spy.last_ps_cb0.size() >= sizeof(Matrix4), "prepass capture: draw_screen uploaded fragment constants");
    if (spy.last_ps_cb0.size() >= sizeof(Matrix4)) {
        Matrix4 sent_c2w{};
        std::memcpy(sent_c2w.m, spy.last_ps_cb0.data(), sizeof(Matrix4));
        bool mat_ok = true;
        for (int i = 0; i < 16; ++i) {
            if (std::fabs(sent_c2w.m[i] - expected_clip_to_world.m[i]) > 1e-4f) mat_ok = false;
        }
        expect(mat_ok, "prepass capture: draw_screen uses captured clip_to_world, not mutated CamEnv");
    }

    set_active_target(nullptr);
    target.release();
}

// 6. Dynamic-mesh cull epoch isolation: mutating a watched dynamic mesh bumps mesh_cull_epoch()
//    only on its first mutation (marking it dynamic), leaving all static MeshRenderers cached while
//    the dynamic MeshRenderer still updates its cull bounds when its mesh mutates.
void test_dynamic_mesh_cull_epoch_isolation(SpyDevice& spy) {
    auto dyn = std::make_unique<Mesh>();
    const Vector3 far_pos[3] = {{500, 500, 2}, {501, 500, 2}, {500, 501, 2}};
    const Vector3 near_pos[3] = {{-1, -1, 2}, {0, 1, 2}, {1, -1, 2}};
    const uint32_t idx[3] = {0, 1, 2};
    dyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(far_pos), 3, true);
    dyn->set_indices(-1, 0, idx, 3, true, 0);

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<SlotProg>();
    ps->stage = gfx::Stage::Fragment;
    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.state.cull.value = 0.0f;
    pass.vs.variants.resize(1);
    pass.vs.variants[0].program = vs;
    pass.ps.variants.resize(1);
    pass.ps.variants[0].program = ps;

    Material mat;
    mat.shader = &sh;

    RenderTexture target;
    target.width = 64;
    target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(target.create(), "dyn mesh cull: target created");

    GameObject cam_go;
    Transform cam_tr;
    Camera cam;
    cam_go.add_component(&cam_tr);
    cam_go.add_component(&cam);
    cam_go.set_active_self(true);
    cam.target_texture = &target;
    cam.orthographic = true;
    cam.orthographic_size = 5.0f;
    cam.near_clip = 0.1f;
    cam.far_clip = 100.0f;

    GameObject go;
    Transform tr;
    MeshFilter mf;
    MeshRenderer mr;
    go.add_component(&tr);
    go.add_component(&mf);
    go.add_component(&mr);
    mf.shared_mesh = dyn.get();
    mr.set_shared_material(0, &mat);
    go.set_active_self(true);

    // First cull watches `dyn` (not yet dynamic) and culls it out because its vertices are at x=500.
    spy.draws.clear();
    render_camera_scene_components(&cam);
    expect(spy.draws.empty(), "dyn mesh cull: initial offscreen mesh is culled");
    expect(!dyn->is_cull_dynamic(), "dyn mesh cull: mesh starts non-dynamic before first watched mutation");

    // 1st watched mutation -> marks mesh dynamic AND bumps global mesh_cull_epoch() once.
    const uint64_t epoch_before_first = mesh_cull_epoch();
    dyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(far_pos), 3, true);
    expect(dyn->is_cull_dynamic(), "dyn mesh cull: first watched mutation marks mesh dynamic");
    expect_eq(mesh_cull_epoch(), epoch_before_first + 1, "dyn mesh cull: first watched mutation bumps epoch once");

    // Cull once so `mr.cull_cache` records `mesh_is_dynamic = true`.
    spy.draws.clear();
    render_camera_scene_components(&cam);
    expect(spy.draws.empty(), "dyn mesh cull: still offscreen after first mutation");

    // 2nd mutation moves mesh into camera frustum -> must NOT bump global mesh_cull_epoch(),
    // yet `mr` MUST detect the mesh revision change and render!
    const uint64_t epoch_before_second = mesh_cull_epoch();
    const uint64_t rev_before_second = dyn->revision();
    dyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(near_pos), 3, true);
    expect(dyn->revision() != rev_before_second, "dyn mesh cull: second mutation advances mesh revision");
    expect_eq(mesh_cull_epoch(), epoch_before_second,
              "dyn mesh cull: subsequent dynamic mesh mutations do not bump global mesh_cull_epoch()");

    spy.draws.clear();
    render_camera_scene_components(&cam);
    expect_eq(spy.draws.size(), size_t(1),
              "dyn mesh cull: MeshRenderer picks up updated dynamic mesh bounds without global epoch bump");

    // Retiring/destroying a dynamic mesh must still bump mesh_cull_epoch() so cached Mesh* pointers invalidate.
    mf.shared_mesh = nullptr;
    const uint64_t epoch_before_retire = mesh_cull_epoch();
    dyn->on_retire();
    expect(mesh_cull_epoch() > epoch_before_retire, "dyn mesh cull: Mesh::on_retire() still bumps mesh_cull_epoch()");

    go.set_active_self(false);
    cam_go.set_active_self(false);
    target.release();
}

// 7. visibility_after_cull() batch hook brackets dispatches cleanly, including nested culls.
void test_visibility_batch_hook() {
    struct State {
        int begins = 0;
        int ends = 0;
        int depth = 0;
        int max_depth = 0;
        int msgs = 0;
        bool trigger_nested = false;
        MeshRenderer* nested_mr = nullptr;
    };
    static State* s = nullptr;
    State st{};
    s = &st;

    auto batch_hook = [](bool begin) {
        if (begin) {
            ++s->begins;
            ++s->depth;
            if (s->depth > s->max_depth) s->max_depth = s->depth;
        } else {
            ++s->ends;
            --s->depth;
        }
    };
    auto msg_hook = [](GameObject*, VisibilityMessage) {
        expect(s->depth > 0, "visibility batch hook: active during message dispatch");
        ++s->msgs;
        if (s->trigger_nested) {
            s->trigger_nested = false;
            detail::visibility_will_render(s->nested_mr);
            expect(visibility_after_cull(), "visibility batch hook: nested visibility_after_cull dispatches");
        }
    };

    set_visibility_message_hook(msg_hook, /*filter_by_game_object=*/false, batch_hook);
    visibility_track_will_render();

    GameObject go1, go2;
    MeshRenderer mr1, mr2;
    go1.add_component(&mr1);
    go2.add_component(&mr2);
    go1.set_active_self(true);
    go2.set_active_self(true);
    st.nested_mr = &mr2;
    st.trigger_nested = true;

    detail::visibility_will_render(&mr1);
    expect(visibility_after_cull(), "visibility batch hook: outer visibility_after_cull returns true");
    expect_eq(st.msgs, 2, "visibility batch hook: dispatched outer and nested messages");
    expect_eq(st.begins, 2, "visibility batch hook: begin called once per outer + nested batch");
    expect_eq(st.ends, 2, "visibility batch hook: end called once per outer + nested batch");
    expect_eq(st.depth, 0, "visibility batch hook: balanced depth returns to 0");
    expect_eq(st.max_depth, 2, "visibility batch hook: nested batch reached depth 2");

    // Empty cull must not invoke batch hook.
    const int begins_before = st.begins;
    expect(!visibility_after_cull(), "visibility batch hook: empty cull returns false");
    expect_eq(st.begins, begins_before, "visibility batch hook: empty cull skips batch hook");

    set_visibility_message_hook(nullptr, false, nullptr);
    s = nullptr;
}

void test_scoped_retire_epochs_and_asset_tex_gen() {
    // 1. Retiring and flushing an unrelated RenderTexture must advance graveyard_flush_epoch()
    //    and texture_state_generation(), WITHOUT advancing any scoped asset/cull/physics3d epochs.
    const uint64_t gy0 = graveyard_flush_epoch();
    const uint64_t cull0 = cull_retire_epoch();
    const uint64_t tex_ret0 = texture_asset_retire_epoch();
    const uint64_t tex_gen0 = texture_state_generation();
    const uint64_t tex_asset_gen0 = texture_asset_state_generation();
    const uint64_t p3d0 = physics3d_retire_epoch();
    const uint64_t anim_asset0 = anim_asset_retire_epoch();

    auto* rt = new RenderTexture();
    rt->width = 32;
    rt->height = 32;
    retire_object(rt);
    flush_graveyard();

    expect(graveyard_flush_epoch() > gy0, "scoped retire: RenderTexture flush bumps graveyard_flush_epoch");
    expect(texture_state_generation() > tex_gen0, "scoped retire: RenderTexture retire bumps texture_state_generation");
    expect_eq(cull_retire_epoch(), cull0, "scoped retire: RenderTexture flush leaves cull_retire_epoch unchanged");
    expect_eq(texture_asset_retire_epoch(), tex_ret0,
              "scoped retire: RenderTexture flush leaves texture_asset_retire_epoch unchanged");
    expect_eq(texture_asset_state_generation(), tex_asset_gen0,
              "scoped retire: RenderTexture retire leaves texture_asset_state_generation unchanged");
    expect_eq(physics3d_retire_epoch(), p3d0, "scoped retire: RenderTexture flush leaves physics3d_retire_epoch unchanged");
    expect_eq(anim_asset_retire_epoch(), anim_asset0,
              "scoped retire: RenderTexture flush leaves anim_asset_retire_epoch unchanged");

    // 2. MeshRenderer::cached_mesh_filter() survives unrelated RenderTexture flushes and invalidates
    //    immediately with zero dangling dereference when its cached MeshFilter is retired & flushed.
    GameObject go;
    auto* mf = new MeshFilter();
    MeshRenderer mr;
    go.add_component(mf);
    go.add_component(&mr);
    expect(mr.cached_mesh_filter() == mf, "scoped retire: cached_mesh_filter resolves initial MeshFilter");
    const uint64_t mf_ep_before = mr.cull_cache.mf_gy_epoch;

    auto* rt2 = new RenderTexture();
    retire_object(rt2);
    flush_graveyard();
    expect_eq(cull_retire_epoch(), mf_ep_before,
              "scoped retire: RenderTexture flush preserves MeshRenderer::cached_mesh_filter epoch");
    expect(mr.cached_mesh_filter() == mf, "scoped retire: cached_mesh_filter hits after RenderTexture flush");

    retire_object(mf);
    flush_graveyard();
    expect(cull_retire_epoch() > mf_ep_before,
           "scoped retire: retiring cached MeshFilter bumps cull_retire_epoch");
    expect(mr.cached_mesh_filter() == nullptr,
           "scoped retire: cached_mesh_filter returns nullptr after MeshFilter retire+flush");

    // 3. Canvas::root_canvas() survives unrelated RenderTexture flushes and invalidates when root Canvas retires.
    GameObject root_go, child_go;
    auto* root_t = new Transform();
    auto* child_t = new Transform();
    root_go.add_component(root_t);
    child_go.add_component(child_t);
    child_t->set_parent(root_t);
    auto* root_canvas = new Canvas();
    Canvas child_canvas;
    root_go.add_component(root_canvas);
    child_go.add_component(&child_canvas);
    root_go.set_active_self(true);
    child_go.set_active_self(true);
    expect(child_canvas.root_canvas() == root_canvas, "scoped retire: child Canvas resolves root_canvas");
    const uint64_t cull_before_rt3 = cull_retire_epoch();

    auto* rt3 = new RenderTexture();
    retire_object(rt3);
    flush_graveyard();
    expect_eq(cull_retire_epoch(), cull_before_rt3,
              "scoped retire: RenderTexture flush leaves Canvas cull_retire_epoch unchanged");
    expect(child_canvas.root_canvas() == root_canvas, "scoped retire: root_canvas hits after RenderTexture flush");

    retire_object(root_canvas);
    flush_graveyard();
    expect(cull_retire_epoch() > cull_before_rt3, "scoped retire: retiring root Canvas bumps cull_retire_epoch");
    expect(child_canvas.root_canvas() == &child_canvas,
           "scoped retire: child Canvas falls back to self after root Canvas retire+flush");

    retire_object(child_t);
    retire_object(root_t);
    flush_graveyard();

    // 4. Texture2D retire (and direct delete) and generic bump_texture_state_generation() MUST bump
    //    both texture_asset_retire_epoch / texture_asset_state_generation.
    const uint64_t ta_ret1 = texture_asset_retire_epoch();
    const uint64_t ta_gen1 = texture_asset_state_generation();
    auto* t2d = new Texture2D();
    t2d->width = 4;
    t2d->height = 4;
    retire_object(t2d);
    flush_graveyard();
    expect(texture_asset_retire_epoch() > ta_ret1, "scoped retire: Texture2D retire bumps texture_asset_retire_epoch");
    expect(texture_asset_state_generation() > ta_gen1,
           "scoped retire: Texture2D retire bumps texture_asset_state_generation");

    const uint64_t ta_ret2 = texture_asset_retire_epoch();
    const uint64_t ta_gen2 = texture_asset_state_generation();
    {
        Texture2D direct_t2d;
    }
    expect(texture_asset_retire_epoch() > ta_ret2,
           "scoped retire: direct Texture2D destruction bumps texture_asset_retire_epoch");
    expect(texture_asset_state_generation() > ta_gen2,
           "scoped retire: direct Texture2D destruction bumps texture_asset_state_generation");

    const uint64_t ta_gen3 = texture_asset_state_generation();
    bump_texture_state_generation();
    expect(texture_asset_state_generation() > ta_gen3,
           "scoped retire: generic bump_texture_state_generation also bumps texture_asset_state_generation");
}

void test_quiet_and_bone_transform_epochs() {
    // 1. Quiet transform generation stays stable when unrelated transforms move, bumps when a
    //    quiet transform or its ancestor moves, and bans re-marking that moving subtree quiet.
    GameObject parent_go, child_go, unrelated_go;
    auto* parent_t = new Transform();
    auto* child_t = new Transform();
    auto* unrelated_t = new Transform();
    parent_go.add_component(parent_t);
    child_go.add_component(child_t);
    unrelated_go.add_component(unrelated_t);
    child_t->set_parent(parent_t, false);

    detail::TransformWorldCache tcache(/*inline_slots=*/true);
    tcache.begin_pass(true, 1);
    const uint32_t cslot = tcache.resolve_idx(child_t);
    expect(tcache.inline_valid_slot(child_t) == cslot,
           "quiet/inline: inline_valid_slot returns live slot for resolved transform");
    expect(child_t->mark_quiet_transform(), "quiet: stationary transform marks quiet");

    const uint32_t qt0 = quiet_transform_generation();
    unrelated_t->set_local_position({1.0f, 2.0f, 3.0f});
    expect_eq(quiet_transform_generation(), qt0,
              "quiet: moving unrelated transform does not bump quiet_transform_generation");

    // Moving ancestor bumps quiet_transform_generation, clears kTcacheWorldValid, and bans subtree.
    parent_t->set_local_position({5.0f, 0.0f, 0.0f});
    expect(quiet_transform_generation() != qt0,
           "quiet: moving ancestor of quiet transform bumps quiet_transform_generation");
    expect(tcache.inline_valid_slot(child_t) == detail::TransformWorldCache::kInvalid,
           "quiet/inline: moving ancestor invalidates inline_valid_slot");
    tcache.begin_pass(true, 2);
    tcache.resolve_idx(child_t);
    expect(!child_t->mark_quiet_transform(),
           "quiet: child under previously-moved quiet ancestor is banned from re-marking quiet");

    // 2. sweep_stale() bumps tcache_epoch so stale inline slots cannot alias recycled slots.
    GameObject stale_go;
    auto* stale_t = new Transform();
    stale_go.add_component(stale_t);
    tcache.begin_pass(true, 3);
    const uint32_t sslot = tcache.resolve_idx(stale_t);
    expect(tcache.inline_valid_slot(stale_t) == sslot, "sweep_stale: initial inline_valid_slot hits");
    const uint32_t ep_before = tcache.tcache_epoch;
    tcache.pass_stamp += 300u;
    tcache.sweep_stale();
    expect(tcache.tcache_epoch != ep_before, "sweep_stale: freeing a slot bumps tcache_epoch");
    expect(tcache.inline_valid_slot(stale_t) == detail::TransformWorldCache::kInvalid,
           "sweep_stale: swept transform no longer passes inline_valid_slot");

    // 3. bone_transform_generation() ignores unrelated transforms and tracks bones + ancestors + reparent.
    GameObject rig_root_go, bone_go, new_root_go;
    auto* rig_root_t = new Transform();
    auto* bone_t = new Transform();
    auto* new_root_t = new Transform();
    rig_root_go.add_component(rig_root_t);
    bone_go.add_component(bone_t);
    new_root_go.add_component(new_root_t);
    bone_t->set_parent(rig_root_t, false);
    bone_t->watch_skin_bone();

    const uint64_t bt0 = bone_transform_generation();
    unrelated_t->set_local_position({9.0f, 8.0f, 7.0f});
    expect_eq(bone_transform_generation(), bt0,
              "bone_tgen: moving unrelated transform does not bump bone_transform_generation");
    rig_root_t->set_local_position({1.0f, 0.0f, 0.0f});
    expect(bone_transform_generation() > bt0,
           "bone_tgen: moving bone ancestor bumps bone_transform_generation");
    const uint64_t bt1 = bone_transform_generation();
    bone_t->set_parent(new_root_t, false);
    expect(bone_transform_generation() > bt1,
           "bone_tgen: reparenting watched bone bumps bone_transform_generation");
    const uint64_t bt2 = bone_transform_generation();
    new_root_t->set_local_position({2.0f, 0.0f, 0.0f});
    expect(bone_transform_generation() > bt2,
           "bone_tgen: new parent inherits kBoneWatched after reparent");

    retire_object(bone_t);
    retire_object(rig_root_t);
    retire_object(new_root_t);
    retire_object(stale_t);
    retire_object(child_t);
    retire_object(parent_t);
    retire_object(unrelated_t);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    SpyDevice spy;
    set_device_for_test(&spy);

    test_mesh_drop_cpu_data_invalidates_geo_cache();
    test_get_temporary_respects_mips();
    test_render_texture_depth_no_reclaim(spy);
    test_prepass_base_state_global_invalidation(spy);
    test_prepass_sampler_aniso_dedup(spy);
    test_prepass_cam_capture_screen_resolve(spy);
    test_dynamic_mesh_cull_epoch_isolation(spy);
    test_visibility_batch_hook();
    test_scoped_retire_epochs_and_asset_tex_gen();
    test_quiet_and_bone_transform_epochs();

    detail::flush_legacy_prepass();
    set_device_for_test(nullptr);
    return radical::test::summary("render_cache_state");
}
