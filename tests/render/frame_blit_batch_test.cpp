// Regression tests for rendering frame-end, blit, and batching hot-path optimizations:
// 1. RenderTexture.Release() (via icall and mark_render_texture_released()) releases GPU resources on the
//    next present_frame(), while steady-state present_frame() skips scanning all RenderTextures.
// 2. drop_destroyed_references() clears Canvas::world_camera when a Camera is destroyed, while steady-state
//    frames with unchanged Camera class_generation skip scanning all Canvases.
// 3. blit() / blit_quad_rect() uploads the exact 6-vertex ImmVertex quad without heap allocation.
// 4. Dynamic batching (draw_batch) produces bit-identical vertex and index streams for:
//    - stride == element_bytes (bulk memcpy fast path),
//    - stride != element_bytes (per-vertex padded copy with zero padding),
//    - !same_matrix direct-from-blob CPU position transform (non-fused mul then add).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/geometry_pool.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct RecordedDraw {
    gfx::DrawCall call{};
    std::vector<gfx::VertexAttrib> attribs;
    std::vector<std::vector<uint8_t>> stream_snapshots;
    std::vector<uint8_t> index_snapshot;
};

struct SpyDevice final : gfx::Device {
    std::vector<RecordedDraw> draws;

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
    void target_size(int& w, int& h) const override {
        w = 64;
        h = 64;
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        RecordedDraw rec;
        rec.call = c;
        if (c.attribs && c.attrib_count > 0) rec.attribs.assign(c.attribs, c.attribs + c.attrib_count);
        rec.stream_snapshots.resize(size_t(c.stream_count));
        for (int s = 0; s < c.stream_count; ++s) {
            if (auto* tb = static_cast<const TestBuffer*>(c.streams[s].buffer)) {
                rec.stream_snapshots[size_t(s)] = tb->data;
            }
        }
        if (auto* ib = static_cast<const TestBuffer*>(c.index_buffer)) {
            rec.index_snapshot = ib->data;
        }
        draws.push_back(std::move(rec));
    }
    void backbuffer_size(int& w, int& h) const override {
        w = 64;
        h = 64;
    }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

template <class F>
F find_icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    expect(fn != nullptr, name);
    return reinterpret_cast<F>(fn);
}

// 1. RenderTexture.Release() deferred release + steady-state scan skip in present_frame().
void test_render_texture_release_gating() {
    auto release_icall = find_icall<void (*)(intptr_t)>("UnityEngine.RenderTexture::Release_Injected(System.IntPtr)");
    if (!release_icall) return;

    auto* rt1 = new RenderTexture();
    rt1->width = 32;
    rt1->height = 16;
    rt1->color_format = fmt::R8G8B8A8_UNorm;
    auto* rt2 = new RenderTexture();
    rt2->width = 16;
    rt2->height = 16;
    rt2->color_format = fmt::R8G8B8A8_UNorm;
    expect(rt1->create() && rt2->create(), "rt gating: initial RenderTextures created");

    // Flush any prior pending release flag before measuring steady-state frames.
    present_frame();
    reset_frame_sweep_stats_for_test();

    present_frame();
    present_frame();
    expect_eq(frame_sweep_stats_for_test().rt_release_sweeps, uint64_t(0),
              "rt gating: steady-state present_frame skips RenderTexture scan");
    expect(rt1->created() && rt2->created(), "rt gating: live RenderTextures remain created");

    // Managed RenderTexture.Release() marks pending release; GPU textures stay alive until present_frame().
    release_icall(intptr_t(rt1));
    expect(!rt1->is_created() && rt1->created() && rt1->released,
           "rt gating: Release() sets released while deferring GPU teardown to present_frame");

    present_frame();
    expect_eq(frame_sweep_stats_for_test().rt_release_sweeps, uint64_t(1),
              "rt gating: present_frame runs exactly one sweep after Release()");
    expect(!rt1->created() && !rt1->released, "rt gating: present_frame frees released RenderTexture GPU resources");
    expect(rt2->created() && !rt2->released, "rt gating: unreleased RenderTexture stays intact");

    // Subsequent steady-state frames skip scanning again.
    present_frame();
    present_frame();
    expect_eq(frame_sweep_stats_for_test().rt_release_sweeps, uint64_t(1),
              "rt gating: subsequent steady-state frames skip RenderTexture scan");

    // Release() followed by same-frame create() must survive the end-of-frame sweep.
    release_icall(intptr_t(rt2));
    expect(rt2->create() && rt2->is_created(), "rt gating: same-frame create() clears released");
    present_frame();
    expect_eq(frame_sweep_stats_for_test().rt_release_sweeps, uint64_t(2),
              "rt gating: sweep runs once for the pending flag after Release()+create()");
    expect(rt2->created() && !rt2->released, "rt gating: recreated RenderTexture survives sweep");

    // Direct mark_render_texture_released() also triggers end-of-frame release.
    rt2->released = true;
    mark_render_texture_released();
    present_frame();
    expect_eq(frame_sweep_stats_for_test().rt_release_sweeps, uint64_t(3),
              "rt gating: mark_render_texture_released() triggers present_frame sweep");
    expect(!rt2->created() && !rt2->released, "rt gating: direct release freed on present_frame");

    present_frame();
    expect_eq(frame_sweep_stats_for_test().rt_release_sweeps, uint64_t(3),
              "rt gating: flag resets to idle after sweep");

    retire_object(rt1);
    retire_object(rt2);
    flush_graveyard();
}

// 2. drop_destroyed_references() gates Canvas world_camera sweep on Camera class_generation.
void test_canvas_camera_sweep_gating() {
    auto* cam1 = new Camera();
    auto* cam2 = new Camera();
    auto* cv1 = new Canvas();
    auto* cv2 = new Canvas();
    cv1->world_camera = cam1;
    cv2->world_camera = cam2;

    // Sync last-seen camera generation after creating cam1/cam2.
    drop_destroyed_references();
    reset_frame_sweep_stats_for_test();

    // Steady-state calls must not sweep Canvases.
    drop_destroyed_references();
    present_frame();
    drop_destroyed_references();
    expect_eq(frame_sweep_stats_for_test().canvas_camera_sweeps, uint64_t(0),
              "canvas gating: steady-state frames skip Canvas camera sweep");
    expect(cv1->world_camera == cam1 && cv2->world_camera == cam2,
           "canvas gating: live world_camera pointers preserved");

    // Retiring cam1 bumps ClassID::Camera generation; next drop_destroyed_references() clears cv1->world_camera.
    retire_object(cam1);
    expect(cam1->is_destroyed(), "canvas gating: cam1 marked destroyed on retire");

    drop_destroyed_references();
    expect_eq(frame_sweep_stats_for_test().canvas_camera_sweeps, uint64_t(1),
              "canvas gating: Canvas sweep runs once after Camera retirement");
    expect(cv1->world_camera == nullptr, "canvas gating: destroyed cam1 cleared from cv1->world_camera");
    expect(cv2->world_camera == cam2, "canvas gating: live cam2 preserved on cv2->world_camera");

    // Subsequent calls return to skipping the Canvas scan.
    drop_destroyed_references();
    present_frame();
    expect_eq(frame_sweep_stats_for_test().canvas_camera_sweeps, uint64_t(1),
              "canvas gating: steady-state skips Canvas scan again after clearing destroyed camera");

    retire_object(cam2);
    retire_object(cv1);
    retire_object(cv2);
    flush_graveyard();
}

// 3. blit() / blit_quad_rect() emits the exact 6-vertex ImmVertex quad via draw_immediate_raw().
void test_blit_quad_rect_vertices(SpyDevice& spy) {
    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<gfx::Program>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<gfx::Program>();
    ps->stage = gfx::Stage::Fragment;
    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.vs.variants.resize(1);
    pass.vs.variants[0].program = vs;
    pass.ps.variants.resize(1);
    pass.ps.variants[0].program = ps;

    Material mat;
    mat.shader = &sh;
    Texture2D src;
    src.reinitialize(8, 8, false, 0xffffffffu);
    RenderTexture dst;
    dst.width = 16;
    dst.height = 16;
    dst.color_format = fmt::R8G8B8A8_UNorm;
    expect(dst.create(), "blit: dst RT created");

    spy.draws.clear();
    blit(&src, &dst, &mat, 0);

    expect_eq(spy.draws.size(), size_t(1), "blit: emitted exactly 1 draw call");
    if (spy.draws.size() == 1) {
        const RecordedDraw& rd = spy.draws[0];
        expect_eq(rd.call.index_count, uint32_t(6), "blit: quad has 6 vertices");
        expect_eq(rd.call.stream_count, 1, "blit: single vertex stream");
        expect_eq(rd.call.streams[0].stride, uint32_t(40), "blit: ImmVertex stride is 40 bytes");
        expect(rd.call.topology == gfx::Topology::Triangles, "blit: triangle list topology");
        expect_eq(rd.attribs.size(), size_t(3), "blit: 3 vertex attributes (pos, uv, color)");
        if (rd.attribs.size() == 3) {
            expect(rd.attribs[0].semantic == gfx::Semantic::Position && rd.attribs[0].dim == 3 &&
                       rd.attribs[0].offset == 0,
                   "blit: attrib 0 is float3 Position at offset 0");
            expect(rd.attribs[1].semantic == gfx::Semantic::TexCoord && rd.attribs[1].dim == 3 &&
                       rd.attribs[1].offset == 12,
                   "blit: attrib 1 is float3 TexCoord0 at offset 12");
            expect(rd.attribs[2].semantic == gfx::Semantic::Color && rd.attribs[2].dim == 4 &&
                       rd.attribs[2].offset == 24,
                   "blit: attrib 2 is float4 Color at offset 24");
        }
        struct ExpectedVert {
            float pos[3];
            float uv[3];
            float color[4];
        };
        const ExpectedVert expected[6] = {
            {{0, 0, 0.1f}, {0, 0, 0}, {1, 1, 1, 1}}, {{0, 1, 0.1f}, {0, 1, 0}, {1, 1, 1, 1}},
            {{1, 1, 0.1f}, {1, 1, 0}, {1, 1, 1, 1}}, {{0, 0, 0.1f}, {0, 0, 0}, {1, 1, 1, 1}},
            {{1, 1, 0.1f}, {1, 1, 0}, {1, 1, 1, 1}}, {{1, 0, 0.1f}, {1, 0, 0}, {1, 1, 1, 1}},
        };
        const auto& vb = rd.stream_snapshots[0];
        const size_t off0 = rd.call.streams[0].offset;
        expect(rd.call.streams[0].buffer == geometry::buffer(gfx::BufferKind::Vertex, 0),
               "blit: static fullscreen quad lives in geometry_pool vertex page");
        expect(off0 + sizeof(expected) <= vb.size() && std::memcmp(vb.data() + off0, expected, sizeof(expected)) == 0,
               "blit: uploaded 6-vertex quad matches ImmVertex layout bit-for-bit");
    }
    set_active_target(nullptr);
    dst.release();
}

// Non-fused float mul-then-add reference matching GPU and batching.cpp (-ffp-contract=off).
float ref_mul_add(float p, float scale, float trans) {
    volatile float prod = p * scale;
    return prod + trans;
}

Matrix4 make_axis_aligned_matrix(float sx, float sy, float sz, float tx, float ty, float tz) {
    Matrix4 m = Matrix4::identity();
    m.m[0] = sx;
    m.m[5] = sy;
    m.m[10] = sz;
    m.m[12] = tx;
    m.m[13] = ty;
    m.m[14] = tz;
    return m;
}

// 4. draw_batch() bulk memcpy (stride == es), strided copy (stride != es), and !same_matrix CPU transform.
void test_batching_channel_copies_and_transform(SpyDevice& spy) {
    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<gfx::Program>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<gfx::Program>();
    ps->stage = gfx::Stage::Fragment;

    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.vs.variants.resize(1);
    pass.vs.variants[0].program = vs;
    pass.vs.variants[0].canonical_object_transform = true;
    CBLayout cb;
    cb.slot = 0;
    cb.size = 64;
    CBParam o2w;
    o2w.prop = property_id("unity_ObjectToWorld");
    o2w.offset = 0;
    o2w.rows = 4;
    o2w.columns = 4;
    o2w.matrix = true;
    cb.params.push_back(o2w);
    pass.vs.variants[0].cbs.push_back(cb);

    pass.ps.variants.resize(1);
    pass.ps.variants[0].program = ps;

    Material mat;
    mat.shader = &sh;

    // Build two meshes with a mix of stride == es channels (ch0 Float32x3=12, ch3 UNorm8x4=4, ch4 Float32x2=8)
    // and stride != es channels (ch5 Float16x3: es=6, stride=8; ch6 UNorm8x2: es=2, stride=4).
    const Vector3 pos_a[3] = {{1.25f, -2.5f, 0.75f}, {-0.33333334f, 4.125f, -9.5f}, {7.1f, 0.2f, 3.3f}};
    const uint8_t col_a[3][4] = {{10, 20, 30, 40}, {50, 60, 70, 80}, {90, 100, 110, 120}};
    const float uv0_a[3][2] = {{0.0f, 0.25f}, {0.5f, 0.75f}, {1.0f, 0.125f}};
    const uint16_t uv1_a[3][3] = {{0x3c00, 0x4000, 0x4200}, {0x4400, 0x4500, 0x4600}, {0x4700, 0x4800, 0x4900}};
    const uint8_t uv2_a[3][2] = {{0x11, 0x22}, {0x33, 0x44}, {0x55, 0x66}};
    const uint32_t idx_a[3] = {0, 1, 2};

    const Vector3 pos_b[4] = {
        {-3.1415927f, 2.7182817f, 1.4142135f},
        {0.1f, -0.2f, 0.3f},
        {12.5f, -6.25f, 0.0625f},
        {99.9f, -44.4f, 11.1f},
    };
    const uint8_t col_b[4][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}, {9, 10, 11, 12}, {13, 14, 15, 16}};
    const float uv0_b[4][2] = {{0.1f, 0.9f}, {0.2f, 0.8f}, {0.3f, 0.7f}, {0.4f, 0.6f}};
    const uint16_t uv1_b[4][3] = {
        {0x3800, 0x3900, 0x3a00},
        {0x3b00, 0x3c00, 0x3d00},
        {0x3e00, 0x3f00, 0x4000},
        {0x4100, 0x4200, 0x4300},
    };
    const uint8_t uv2_b[4][2] = {{0xaa, 0xbb}, {0xcc, 0xdd}, {0xee, 0xff}, {0x77, 0x88}};
    const uint32_t idx_b[6] = {0, 1, 2, 0, 2, 3};

    Mesh ma, mb;
    ma.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos_a), 3, true);
    ma.set_channel(3, gfx::AttribFormat::UNorm8, 4, reinterpret_cast<const uint8_t*>(col_a), 3, false);
    ma.set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv0_a), 3, false);
    ma.set_channel(5, gfx::AttribFormat::Float16, 3, reinterpret_cast<const uint8_t*>(uv1_a), 3, false);
    ma.set_channel(6, gfx::AttribFormat::UNorm8, 2, reinterpret_cast<const uint8_t*>(uv2_a), 3, false);
    ma.set_indices(-1, 0, idx_a, 3, true, 0);

    mb.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos_b), 4, true);
    mb.set_channel(3, gfx::AttribFormat::UNorm8, 4, reinterpret_cast<const uint8_t*>(col_b), 4, false);
    mb.set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv0_b), 4, false);
    mb.set_channel(5, gfx::AttribFormat::Float16, 3, reinterpret_cast<const uint8_t*>(uv1_b), 4, false);
    mb.set_channel(6, gfx::AttribFormat::UNorm8, 2, reinterpret_cast<const uint8_t*>(uv2_b), 4, false);
    mb.set_indices(-1, 0, idx_b, 6, true, 0);

    RenderTexture target;
    target.width = 64;
    target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    expect(target.create(), "batch: target RT created");

    GameObject cam_go;
    Transform cam_tr;
    Camera cam;
    cam_go.add_component(&cam_tr);
    cam_go.add_component(&cam);
    cam.target_texture = &target;

    // Build expected packed streams for channels 3, 4, 5, 6 (identical in both same_matrix and !same_matrix).
    std::vector<uint8_t> exp_col(7 * 4);
    std::memcpy(exp_col.data(), col_a, sizeof(col_a));
    std::memcpy(exp_col.data() + sizeof(col_a), col_b, sizeof(col_b));

    std::vector<uint8_t> exp_uv0(7 * 8);
    std::memcpy(exp_uv0.data(), uv0_a, sizeof(uv0_a));
    std::memcpy(exp_uv0.data() + sizeof(uv0_a), uv0_b, sizeof(uv0_b));

    std::vector<uint8_t> exp_uv1(7 * 8, 0);  // es=6, stride=8 (2 zero pad bytes per vertex)
    for (int v = 0; v < 3; ++v) std::memcpy(exp_uv1.data() + size_t(v) * 8, uv1_a[v], 6);
    for (int v = 0; v < 4; ++v) std::memcpy(exp_uv1.data() + size_t(3 + v) * 8, uv1_b[v], 6);

    std::vector<uint8_t> exp_uv2(7 * 4, 0);  // es=2, stride=4 (2 zero pad bytes per vertex)
    for (int v = 0; v < 3; ++v) std::memcpy(exp_uv2.data() + size_t(v) * 4, uv2_a[v], 2);
    for (int v = 0; v < 4; ++v) std::memcpy(exp_uv2.data() + size_t(3 + v) * 4, uv2_b[v], 2);

    const uint16_t exp_idx[9] = {0, 1, 2, 3, 4, 5, 3, 5, 6};

    auto verify_common_streams = [&](const RecordedDraw& rd, const char* label) {
        expect_eq(rd.call.stream_count, 5, label);
        if (rd.call.stream_count != 5) return;
        const auto check_stream = [&](int s, uint32_t expected_stride, const std::vector<uint8_t>& expected_bytes,
                                      const char* what) {
            expect_eq(rd.call.streams[s].stride, expected_stride, what);
            const auto& snap = rd.stream_snapshots[size_t(s)];
            const size_t off = rd.call.streams[s].offset;
            expect(off + expected_bytes.size() <= snap.size() &&
                       std::memcmp(snap.data() + off, expected_bytes.data(), expected_bytes.size()) == 0,
                   what);
        };
        check_stream(1, 4, exp_col, "batch: ch3 UNorm8x4 (stride==es) matches bit-for-bit");
        check_stream(2, 8, exp_uv0, "batch: ch4 Float32x2 (stride==es) matches bit-for-bit");
        check_stream(3, 8, exp_uv1, "batch: ch5 Float16x3 (stride!=es, 2B zero pad) matches bit-for-bit");
        check_stream(4, 4, exp_uv2, "batch: ch6 UNorm8x2 (stride!=es, 2B zero pad) matches bit-for-bit");

        expect_eq(rd.call.index_count, uint32_t(9), "batch: merged index count is 9");
        const size_t ioff = size_t(rd.call.first_index) * 2;
        expect(ioff + sizeof(exp_idx) <= rd.index_snapshot.size() &&
                   std::memcmp(rd.index_snapshot.data() + ioff, exp_idx, sizeof(exp_idx)) == 0,
               "batch: merged 16-bit indices match bit-for-bit");
    };

    // Case 4a: same_matrix == true (channel 0 takes bulk memcpy fast path).
    {
        const Matrix4 m_same = make_axis_aligned_matrix(2.0f, 3.0f, 4.0f, 5.0f, -6.0f, 7.0f);
        spy.draws.clear();
        const uint64_t batches_before = render_counters().batches;
        queue_mesh(&ma, 0, m_same, &mat, 0, &cam, nullptr);
        queue_mesh(&mb, 0, m_same, &mat, 0, &cam, nullptr);
        render_camera_scene(&cam);

        expect_eq(render_counters().batches, batches_before + 1, "batch same_matrix: merged into 1 batch");
        expect_eq(spy.draws.size(), size_t(1), "batch same_matrix: emitted 1 GPU draw call");
        if (spy.draws.size() == 1) {
            const RecordedDraw& rd = spy.draws[0];
            verify_common_streams(rd, "batch same_matrix: 5 streams emitted");
            std::vector<uint8_t> exp_pos(7 * 12);
            std::memcpy(exp_pos.data(), pos_a, sizeof(pos_a));
            std::memcpy(exp_pos.data() + sizeof(pos_a), pos_b, sizeof(pos_b));
            const size_t off0 = rd.call.streams[0].offset;
            expect(rd.call.streams[0].stride == 12 && off0 + exp_pos.size() <= rd.stream_snapshots[0].size() &&
                       std::memcmp(rd.stream_snapshots[0].data() + off0, exp_pos.data(), exp_pos.size()) == 0,
                   "batch same_matrix: ch0 positions (stride==es bulk memcpy) match bit-for-bit");
        }
    }

    // Case 4b: !same_matrix (channel 0 reads directly from MeshBlob and applies non-fused CPU transform).
    {
        const Matrix4 ma_mat = make_axis_aligned_matrix(1.3f, -2.7f, 0.6f, 10.125f, -3.5f, 7.25f);
        const Matrix4 mb_mat = make_axis_aligned_matrix(0.33333334f, 3.1415927f, -0.75f, -100.25f, 42.1f, 0.1f);
        spy.draws.clear();
        const uint64_t batches_before = render_counters().batches;
        queue_mesh(&ma, 0, ma_mat, &mat, 0, &cam, nullptr);
        queue_mesh(&mb, 0, mb_mat, &mat, 0, &cam, nullptr);
        render_camera_scene(&cam);

        expect_eq(render_counters().batches, batches_before + 1, "batch !same_matrix: merged into 1 batch");
        expect_eq(spy.draws.size(), size_t(1), "batch !same_matrix: emitted 1 GPU draw call");
        if (spy.draws.size() == 1) {
            const RecordedDraw& rd = spy.draws[0];
            verify_common_streams(rd, "batch !same_matrix: 5 streams emitted");
            Vector3 exp_pos[7];
            for (int v = 0; v < 3; ++v) {
                exp_pos[v] = {
                    ref_mul_add(pos_a[v].x, ma_mat.at(0, 0), ma_mat.at(0, 3)),
                    ref_mul_add(pos_a[v].y, ma_mat.at(1, 1), ma_mat.at(1, 3)),
                    ref_mul_add(pos_a[v].z, ma_mat.at(2, 2), ma_mat.at(2, 3)),
                };
            }
            for (int v = 0; v < 4; ++v) {
                exp_pos[3 + v] = {
                    ref_mul_add(pos_b[v].x, mb_mat.at(0, 0), mb_mat.at(0, 3)),
                    ref_mul_add(pos_b[v].y, mb_mat.at(1, 1), mb_mat.at(1, 3)),
                    ref_mul_add(pos_b[v].z, mb_mat.at(2, 2), mb_mat.at(2, 3)),
                };
            }
            const size_t off0 = rd.call.streams[0].offset;
            expect(rd.call.streams[0].stride == 12 && off0 + sizeof(exp_pos) <= rd.stream_snapshots[0].size() &&
                       std::memcmp(rd.stream_snapshots[0].data() + off0, exp_pos, sizeof(exp_pos)) == 0,
                   "batch !same_matrix: ch0 CPU-transformed positions match bit-for-bit");
        }
    }

    target.release();
}

}  // namespace

RADICAL_TEST_MAIN() {
    SpyDevice spy;
    set_device_for_test(&spy);

    test_render_texture_release_gating();
    test_canvas_camera_sweep_gating();
    test_blit_quad_rect_vertices(spy);
    test_batching_channel_copies_and_transform(spy);

    present_frame();
    set_device_for_test(nullptr);
    return radical::test::summary("frame_blit_batch");
}
