// Unit tests for SpriteShapeRenderer static GPU geometry caching (runtime/render/sprite.cpp):
// - Prepare()-committed shapes upload validated, interleaved VB + IB spans to geometry_pool once
//   and draw subsequent frames with zero buffer writes;
// - Multi-segment shapes align each segment's vertex stream offset to 16 bytes, bind per-segment
//   materials and fill/sprite textures, and index locally from each segment's first vertex;
// - Tint color changes on !has_colors shapes reuse the cached VB/IB via stride-0 constant color
//   with zero geometry rebuilds;
// - Vertex-colored (has_colors) shapes cache interleaved pos+uv+color and rebuild when tint changes;
// - Geometry mutation icalls (SetMeshDataCount, SetMeshChannelInfo, SetSegmentCount, GetDataInfo
//   for data channels, GetChannelInfo) invalidate the cache and clear prepared, whereas GetDataInfo
//   for BoundingBox does not;
// - Unprepared shapes (no Prepare call) stay live on raw pointer writes without stale caching;
// - Invalid/out-of-range segments are skipped identically to the transient path;
// - MaterialPropertyBlock overrides work on cached shapes;
// - Destroying/retiring a SpriteShapeRenderer releases its geometry_pool spans cleanly.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/geometry_pool.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

struct ShapeChannelInfo {
    void* buffer;
    int32_t count;
    int32_t offset;
    int32_t stride;
};

struct RecordingBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct RecordedDraw {
    gfx::Buffer* vb0 = nullptr;
    uint32_t vb0_stride = 0;
    uint32_t vb0_offset = 0;
    gfx::Buffer* vb1 = nullptr;
    uint32_t vb1_stride = 0;
    uint32_t vb1_offset = 0;
    int stream_count = 0;
    int attrib_count = 0;
    gfx::Buffer* ib = nullptr;
    uint32_t first_index = 0;
    uint32_t index_count = 0;
    gfx::Texture* ps_tex0 = nullptr;
};

struct RecordingDevice final : gfx::Device {
    int write_buffer_calls = 0;
    size_t write_buffer_bytes = 0;
    gfx::Texture* bound_ps_tex0 = nullptr;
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
        auto b = std::make_unique<RecordingBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        auto* b = static_cast<RecordingBuffer*>(buf);
        std::memcpy(b->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        ++write_buffer_calls;
        write_buffer_bytes += size;
        auto* b = static_cast<RecordingBuffer*>(buf);
        std::memcpy(b->data.data() + offset, data, size);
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
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* tex) override {
        if (stage == gfx::Stage::Fragment && slot == 0) bound_ps_tex0 = tex;
    }
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        RecordedDraw rd;
        rd.stream_count = c.stream_count;
        rd.attrib_count = c.attrib_count;
        if (c.stream_count > 0) {
            rd.vb0 = c.streams[0].buffer;
            rd.vb0_stride = c.streams[0].stride;
            rd.vb0_offset = c.streams[0].offset;
        }
        if (c.stream_count > 1) {
            rd.vb1 = c.streams[1].buffer;
            rd.vb1_stride = c.streams[1].stride;
            rd.vb1_offset = c.streams[1].offset;
        }
        rd.ib = c.index_buffer;
        rd.first_index = c.first_index;
        rd.index_count = c.index_count;
        rd.ps_tex0 = bound_ps_tex0;
        draws.push_back(rd);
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

Texture2D* make_1x1_texture(uint8_t r) {
    auto* t = new Texture2D();
    t->width = 1;
    t->height = 1;
    t->texture_format = 4;  // RGBA32
    t->pixels = {r, 255, 255, 255};
    t->dirty = true;
    return t;
}

Material* make_sprite_material(RecordingDevice& dev) {
    auto* shader = new Shader();
    shader->data = std::make_shared<ShaderData>();
    shader->data->ok = true;
    SubShader sub;
    ShaderPass pass;
    pass.type = 0;
    ProgramVariant vs;
    vs.materialized = true;
    vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
    {
        CBLayout cb0;
        cb0.name = "UnityPerDraw";
        cb0.slot = 0;
        cb0.size = 64;
        CBParam o2w;
        o2w.prop = property_id("unity_ObjectToWorld");
        o2w.name = "unity_ObjectToWorld";
        o2w.offset = 0;
        o2w.type = 0;
        o2w.rows = 4;
        o2w.columns = 4;
        o2w.matrix = true;
        o2w.row_major = false;
        cb0.params.push_back(std::move(o2w));
        vs.cbs.push_back(std::move(cb0));
    }
    ProgramVariant ps;
    ps.materialized = true;
    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
    {
        TexBinding main_tb;
        main_tb.prop = property_id("_MainTex");
        main_tb.name = "_MainTex";
        main_tb.slot = 0;
        main_tb.sampler_slot = -1;
        main_tb.dim = 2;
        ps.textures.push_back(std::move(main_tb));
    }
    pass.vs.variants.push_back(std::move(vs));
    pass.ps.variants.push_back(std::move(ps));
    sub.passes.push_back(std::move(pass));
    shader->data->subshaders.push_back(std::move(sub));

    auto* mat = new Material();
    mat->shader = shader;
    return mat;
}

Camera* make_camera(GameObject*& out_go) {
    out_go = new GameObject();
    auto* t = new Transform();
    // At z = -10, as Unity's default 2D camera: the cull takes the camera's own view and projection (radical#479), so
    // a camera at z = 0 would have the shapes (z = 0) in front of its 0.3 near plane, culled.
    t->local_position = {0.0f, 0.0f, -10.0f};
    out_go->add_component(t);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 10.0f;
    cam->culling_mask = ~0u;
    out_go->add_component(cam);
    out_go->set_active_self(true);
    return cam;
}

}  // namespace

RADICAL_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // a crash keeps every line before it
    RecordingDevice dev;
    set_device_for_test(&dev);

    using SetMeshCountFn = void (*)(intptr_t, int32_t, int32_t);
    using SetMeshChanFn = void (*)(intptr_t, int32_t, int32_t, int32_t);
    using SetSegCountFn = void (*)(intptr_t, int32_t);
    using GetDataInfoFn = void (*)(intptr_t, int32_t, ShapeChannelInfo*);
    using GetChanInfoFn = void (*)(intptr_t, int32_t, ShapeChannelInfo*);
    using PrepareFn = void (*)(intptr_t, const void*, const uint8_t*, void*);
    using SetColorFn = void (*)(intptr_t, const Color*);

    auto set_mesh_count = reinterpret_cast<SetMeshCountFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::SetMeshDataCount_Injected(System.IntPtr,System.Int32,System.Int32)"));
    auto set_mesh_chan = reinterpret_cast<SetMeshChanFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::SetMeshChannelInfo_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32)"));
    auto set_seg_count = reinterpret_cast<SetSegCountFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::SetSegmentCount_Injected(System.IntPtr,System.Int32)"));
    auto get_data = reinterpret_cast<GetDataInfoFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::GetDataInfo_Injected(System.IntPtr,UnityEngine.U2D.SpriteShapeDataType,UnityEngine.U2D.SpriteChannelInfo&)"));
    auto get_chan = reinterpret_cast<GetChanInfoFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::GetChannelInfo_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.U2D.SpriteChannelInfo&)"));
    auto prepare = reinterpret_cast<PrepareFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::Prepare_Injected(System.IntPtr,Unity.Jobs.JobHandle&,UnityEngine.U2D.SpriteShapeParameters&,UnityEngine.Sprite[])"));
    auto set_color = reinterpret_cast<SetColorFn>(icalls::registered_for_test(
        "UnityEngine.U2D.SpriteShapeRenderer::set_color_Injected(System.IntPtr,UnityEngine.Color&)"));

    expect(set_mesh_count && set_mesh_chan && set_seg_count && get_data && get_chan && prepare && set_color,
           "SpriteShapeRenderer icalls registered");

    GameObject* cam_go = nullptr;
    Camera* cam = make_camera(cam_go);
    Material* mat_fill = make_sprite_material(dev);
    Material* mat_edge = make_sprite_material(dev);
    Texture2D* tex_fill = make_1x1_texture(11);
    Texture2D* tex_edge = make_1x1_texture(22);
    Texture2D* tex_mpb = make_1x1_texture(33);
    auto* sp_edge = new Sprite();
    sp_edge->texture = tex_edge;

    auto* go = new GameObject();
    go->name = "TestShape";
    go->add_component(new Transform());
    auto* ss = new SpriteShapeRenderer();
    go->add_component(ss);
    go->set_active_self(true);
    ss->set_shared_material(0, mat_fill);
    ss->set_shared_material(1, mat_edge);
    const intptr_t self = reinterpret_cast<intptr_t>(ss);

    // Build 2 segments:
    // - Segment 0 (fill): 3 vertices (odd count -> 60 bytes, tests 16-byte alignment padding for segment 1), 3 indices.
    // - Segment 1 (edge): 4 vertices, 6 local 0-based indices, spriteIndex 0.
    set_mesh_count(self, 7, 9);
    ShapeChannelInfo idx_i{}, pos_i{}, uv_i{}, seg_i{};
    get_data(self, 0, &idx_i);
    get_data(self, 3, &pos_i);
    get_data(self, 4, &uv_i);
    set_seg_count(self, 2);
    get_data(self, 1, &seg_i);
    auto* P = static_cast<Vector3*>(pos_i.buffer);
    auto* U = static_cast<Vector2*>(uv_i.buffer);
    auto* I = static_cast<uint16_t*>(idx_i.buffer);
    auto* S = static_cast<SpriteShapeRenderer::Segment*>(seg_i.buffer);
    P[0] = {-2, -2, 0}; P[1] = {0, 2, 0}; P[2] = {2, -2, 0};
    U[0] = {0, 0}; U[1] = {0.5f, 1}; U[2] = {1, 0};
    I[0] = 0; I[1] = 1; I[2] = 2;
    S[0] = {0, 3, 3, -1};

    P[3] = {-3, -1, 0}; P[4] = {-3, 1, 0}; P[5] = {3, 1, 0}; P[6] = {3, -1, 0};
    U[3] = {0, 0}; U[4] = {0, 1}; U[5] = {1, 1}; U[6] = {1, 0};
    I[3] = 0; I[4] = 1; I[5] = 2; I[6] = 0; I[7] = 2; I[8] = 3;
    S[1] = {1, 6, 4, 0};

    // Prepare commits geometry; supply fill_texture and edge sprite.
    prepare(self, nullptr, nullptr, nullptr);
    ss->fill_texture = tex_fill;
    ss->sprites = {sp_edge};

    expect(ss->prepared, "Prepare marks SpriteShapeRenderer as prepared");

    // 1. First render uploads VB + IB once into geometry_pool (plus persistent white color span) and draws both segments.
    const size_t vspans0 = geometry::stats(gfx::BufferKind::Vertex).spans;
    const size_t ispans0 = geometry::stats(gfx::BufferKind::Index).spans;
    dev.draws.clear();
    render_camera_scene_components(cam);
    gfx::Buffer* white_buf = nullptr;
    uint32_t white_off = 0;
    expect(constant_white_color_buffer(white_buf, white_off) && white_buf != nullptr,
           "persistent white color span is cached in geometry_pool");
    expect_eq(dev.draws.size(), size_t(2), "2-segment prepared shape emits 2 draw calls");
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 2,
              "first draw allocates 1 shape VB span + 1 pooled white color span");
    expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ispans0 + 1, "first draw allocates 1 geometry_pool IB span");
    expect(ss->gpu_geo_.ready && ss->gpu_geo_.vb.valid() && ss->gpu_geo_.ib.valid(),
           "gpu_geo_ is populated after first draw");
    if (dev.draws.size() == 2) {
        expect_eq(dev.draws[0].stream_count, 2, "white fill segment uses unified 2-stream layout (PosUv + white Color)");
        expect_eq(dev.draws[0].vb0_stride, uint32_t(20), "white fill segment stride is 20 bytes (pos+uv)");
        expect_eq(dev.draws[0].vb1_stride, uint32_t(0), "white fill segment constant color stream has stride 0");
        expect(dev.draws[0].vb1 == white_buf && dev.draws[0].vb1_offset == white_off,
               "white fill segment binds pooled white color buffer at its suballocated offset");
        expect(dev.draws[0].vb1 == dev.draws[0].vb0,
               "white fill segment shares geometry_pool vertex page with shape VB");
        expect_eq(dev.draws[0].vb0_offset % 16u, 0u, "fill segment VB offset is 16-byte aligned");
        expect_eq(dev.draws[0].index_count, 3u, "fill segment draws 3 indices");
        expect(dev.draws[0].ps_tex0 == tex_fill->gpu(), "fill segment binds fill_texture");

        expect_eq(dev.draws[1].stream_count, 2, "white edge segment uses unified 2-stream layout");
        expect(dev.draws[1].vb1 == dev.draws[0].vb1 && dev.draws[1].vb1_offset == dev.draws[0].vb1_offset &&
                   dev.draws[1].vb1_stride == 0u,
               "white edge segment shares pooled white color buffer and offset");
        expect_eq(dev.draws[1].vb0_stride, uint32_t(20), "edge segment stride is 20 bytes (pos+uv)");
        expect_eq(dev.draws[1].vb0_offset % 16u, 0u, "edge segment VB offset is 16-byte aligned after odd-vertex fill");
        expect_eq(dev.draws[1].vb0_offset - dev.draws[0].vb0_offset, 64u, "3x20=60 bytes padded to 64 for segment 1");
        expect_eq(dev.draws[1].index_count, 6u, "edge segment draws 6 indices");
        expect_eq(dev.draws[1].first_index - dev.draws[0].first_index, 3u, "edge segment starts at index 3");
        expect(dev.draws[1].ps_tex0 == tex_edge->gpu(), "edge segment binds sprite texture");
    }

    if (dev.draws.size() != 2) {
        // The rest reads these draws: stop with the failures above rather than index past them.
        set_device_for_test(nullptr);
        return radical::test::summary("sprite_shape_cache");
    }

    // 2. Second render reuses cached VB/IB with ZERO buffer writes.
    const int writes_before = dev.write_buffer_calls;
    const auto first_vb0 = dev.draws[0].vb0;
    const auto first_ib = dev.draws[0].ib;
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.draws.size(), size_t(2), "cached 2nd draw emits 2 draw calls");
    expect_eq(dev.write_buffer_calls, writes_before, "cached white shape performs 0 buffer writes on steady frames");
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 2, "steady frame adds 0 VB spans");
    expect(dev.draws[0].vb0 == first_vb0 && dev.draws[0].ib == first_ib, "steady frame binds exact same VB and IB");

    // 3. Changing ss->color on !has_colors shape does NOT rebuild VB/IB; uses stride-0 constant color stream.
    const Color tint{0.5f, 0.25f, 0.75f, 0.8f};
    set_color(self, &tint);
    dev.draws.clear();
    const int writes_before_tint = dev.write_buffer_calls;
    render_camera_scene_components(cam);
    expect_eq(dev.draws.size(), size_t(2), "tinted cached shape emits 2 draw calls");
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 2, "tint change does not rebuild geometry_pool VB");
    expect(dev.draws[0].vb0 == first_vb0 && dev.draws[0].ib == first_ib, "tint change reuses exact same VB and IB");
    expect_eq(dev.draws[0].stream_count, 2, "tinted !has_colors shape binds 2 streams (pos+uv + constant color)");
    expect_eq(dev.draws[0].vb1_stride, 0u, "constant color stream has stride 0");
    expect(dev.draws[0].vb1 != nullptr, "constant color stream has valid buffer");
    expect_eq(dev.write_buffer_calls, writes_before_tint + 1, "tint writes only 16-byte constant color once");
    if (dev.draws[0].vb1) {
        auto* cb = static_cast<RecordingBuffer*>(dev.draws[0].vb1);
        Color uploaded{};
        std::memcpy(&uploaded, cb->data.data() + dev.draws[0].vb1_offset, sizeof(Color));
        expect(uploaded.r == tint.r && uploaded.g == tint.g && uploaded.b == tint.b && uploaded.a == tint.a,
               "constant color stream holds updated ss->color");
    }
    // Drawing again in the same frame reuses the constant color entry too (0 writes).
    const int writes_same_tint = dev.write_buffer_calls;
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.write_buffer_calls, writes_same_tint, "second draw with same tint performs 0 buffer writes");

    // 4. MaterialPropertyBlock overrides _MainTex while keeping cached VB/IB.
    ss->edit_property_block().set_texture(property_id("_MainTex"), tex_mpb);
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.draws.size(), size_t(2), "MPB cached shape emits 2 draw calls");
    expect(dev.draws[0].vb0 == first_vb0 && dev.draws[0].ps_tex0 == tex_mpb->gpu(),
           "MPB cached shape binds cached VB and MPB _MainTex override");
    ss->clear_property_block();

    // 5. GetDataInfo(BoundingBox == 2) does NOT invalidate the cache.
    ShapeChannelInfo bb{};
    get_data(self, 2, &bb);
    expect(ss->prepared && ss->gpu_geo_.ready, "GetDataInfo(BoundingBox) preserves prepared and cached GPU geometry");

    // 6. GetDataInfo(Index == 0) invalidates cache and clears prepared; raw writes stay live without Prepare.
    get_data(self, 0, &idx_i);
    expect(!ss->prepared && !ss->gpu_geo_.ready && !ss->gpu_geo_.vb.valid(),
           "GetDataInfo(Index) invalidates cache and clears prepared");
    geometry::end_frame(1);
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 1,
              "invalidation releases shape VB span after end_frame (persistent white span kept)");
    expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ispans0, "invalidation releases IB span after end_frame");

    // Unprepared draw runs transient path and sees in-place index mutation (out-of-range index skips segment 0).
    auto* raw_idx = static_cast<uint16_t*>(idx_i.buffer);
    raw_idx[0] = 99;  // past segment 0's 3 vertices
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.draws.size(), size_t(1), "unprepared draw skips segment with out-of-range index");
    expect(!ss->gpu_geo_.ready, "unprepared draw does not populate static cache");

    // Calling Prepare with segment 0 still invalid caches only the valid segment 1.
    prepare(self, nullptr, nullptr, nullptr);
    ss->fill_texture = tex_fill;
    ss->sprites = {sp_edge};
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.draws.size(), size_t(1), "prepared draw skips invalid segment 0 and caches valid segment 1");
    expect_eq(ss->gpu_geo_.segments.size(), size_t(1), "cached segment list contains only the valid segment");
    expect_eq(ss->gpu_geo_.segments[0].geom_index, 1, "cached valid segment is segment 1");

    // 7. Vertex-colored (has_colors) shape caches interleaved pos+uv+color and rebuilds when color changes.
    set_mesh_chan(self, 4, 6, 1 << 3);  // VertexAttribute.Color
    get_data(self, 0, &idx_i);
    get_chan(self, 0, &pos_i);
    get_chan(self, 4, &uv_i);
    get_chan(self, 3, &bb);  // color channel
    set_seg_count(self, 1);
    get_data(self, 1, &seg_i);
    P = static_cast<Vector3*>(pos_i.buffer);
    U = static_cast<Vector2*>(uv_i.buffer);
    I = static_cast<uint16_t*>(idx_i.buffer);
    auto* C = static_cast<SpriteShapeRenderer::Rgba8*>(bb.buffer);
    S = static_cast<SpriteShapeRenderer::Segment*>(seg_i.buffer);
    P[0] = {-1, -1, 0}; P[1] = {-1, 1, 0}; P[2] = {1, 1, 0}; P[3] = {1, -1, 0};
    U[0] = {0, 0}; U[1] = {0, 1}; U[2] = {1, 1}; U[3] = {1, 0};
    for (int k = 0; k < 4; ++k) C[k] = {255, 128, 0, 255};
    I[0] = 0; I[1] = 1; I[2] = 2; I[3] = 0; I[4] = 2; I[5] = 3;
    S[0] = {0, 6, 4, -1};
    const Color white{1, 1, 1, 1};
    set_color(self, &white);
    prepare(self, nullptr, nullptr, nullptr);
    ss->fill_texture = tex_fill;
    geometry::end_frame(2);

    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.draws.size(), size_t(1), "vertex-colored prepared shape emits 1 draw");
    expect_eq(dev.draws[0].stream_count, 1, "vertex-colored shape binds single interleaved stream");
    expect_eq(dev.draws[0].vb0_stride, uint32_t(36), "vertex-colored shape stride is 36 bytes (pos+uv+col)");
    const int writes_vcol_steady = dev.write_buffer_calls;
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.write_buffer_calls, writes_vcol_steady, "vertex-colored steady frame performs 0 buffer writes");

    const Color half_red{0.5f, 1.0f, 1.0f, 1.0f};
    set_color(self, &half_red);
    dev.draws.clear();
    render_camera_scene_components(cam);
    expect(dev.write_buffer_calls > writes_vcol_steady, "vertex-colored shape rebuilds cache when ss->color changes");
    if (!dev.draws.empty() && dev.draws[0].vb0) {
        auto* vb = static_cast<RecordingBuffer*>(dev.draws[0].vb0);
        float r = 0.0f;
        std::memcpy(&r, vb->data.data() + dev.draws[0].vb0_offset + 20, sizeof(float));
        expect(r == 0.5f, "rebuilt vertex-colored VB modulates vertex color by new ss->color");
    }
    const int writes_vcol_after = dev.write_buffer_calls;
    render_camera_scene_components(cam);
    expect_eq(dev.write_buffer_calls, writes_vcol_after, "vertex-colored steady frame after rebuild performs 0 writes");

    // 8. Destroying the GameObject releases geometry_pool spans cleanly.
    player::destroy_immediate(go);
    player::destroy_immediate(cam_go);
    geometry::end_frame(3);
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 1,
              "destroying shape releases shape VB span (persistent white span kept)");
    expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ispans0, "destroying shape releases IB span");

    set_device_for_test(nullptr);
    return radical::test::summary("sprite_shape_cache");
}
