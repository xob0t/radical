// Unit tests for generic render-submission hot-path optimizations:
// 1. PropertySheet::texture_version() split: scalar/vector/matrix/array writes leave texture_version()
//    unchanged while set_texture, set_texture_st, forget_texture(s), erase, clear, and slot type changes
//    bump it; PassDrawPlan's TexPlan::Global cache stays hot across global scalar/vector writes.
// 2. MaterialPropertyBlock (override_props) on PassDrawPlan fast path (Forward Unlit, ForwardBase/Add,
//    Legacy PrePass) produces identical CB bytes, textures, samplers, and pipeline state compared to
//    the uncached slow path (detail::draw_pass).
// 3. Lightmapped Forward meshes (LIGHTMAP_ON, DIRLIGHTMAP_COMBINED, SHADOWS_SHADOWMASK, RGBM vs HDR,
//    Gamma vs Linear, static-batched batch_count, with and without MPB overrides and ForwardAdd lights)
//    on PassDrawPlan fast path match the expected uniforms, textures, variants, and CB versioning.
#include "draw_bench.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "animation/objects.h"
#include "assets/settings.h"
#include "core/animation_curve.h"
#include "core/object.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm_secondary.h"
#include "gfx/gxm/gxm_uniform_cache.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "render/visibility.h"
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

struct SlotProg final : gfx::Program {
    bool reads_slots = true;
    bool reads_texture_slot(int) const override { return reads_slots; }
};

struct RecordedDraw {
    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    gfx::PipelineState state{};
    std::map<std::pair<int, int>, std::vector<uint8_t>> cbs;
    std::map<std::pair<int, int>, uint64_t> cb_versions;
    std::map<std::pair<int, int>, gfx::Texture*> textures;
    std::map<std::pair<int, int>, gfx::Sampler> samplers;
    size_t range_count = 0;
};

struct SpyDevice final : gfx::Device {
    std::map<std::pair<int, int>, std::vector<uint8_t>> cur_cbs;
    std::map<std::pair<int, int>, uint64_t> cur_cb_vers;
    std::map<std::pair<int, int>, gfx::Texture*> cur_tex;
    std::map<std::pair<int, int>, gfx::Sampler> cur_smp;
    std::vector<RecordedDraw> draws;
    std::function<void(const gfx::DrawCall&)> inspect;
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

    uint64_t tex_batch_calls = 0;
    uint64_t tex_batch_items = 0;
    uint64_t cb_batch_calls = 0;
    uint64_t cb_batch_items = 0;
    uint64_t cb_frag_items = 0;

    void reset_recording() {
        cur_cbs.clear();
        cur_cb_vers.clear();
        cur_tex.clear();
        cur_smp.clear();
        draws.clear();
        tex_batch_calls = 0;
        tex_batch_items = 0;
        cb_batch_calls = 0;
        cb_batch_items = 0;
        cb_frag_items = 0;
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
        const auto* bytes = static_cast<const uint8_t*>(data);
        cur_cbs[{int(stage), slot}].assign(bytes, bytes + size);
        cur_cb_vers[{int(stage), slot}] = 0;
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size,
                                 uint64_t content_version) override {
        const auto* bytes = static_cast<const uint8_t*>(data);
        cur_cbs[{int(stage), slot}].assign(bytes, bytes + size);
        cur_cb_vers[{int(stage), slot}] = content_version;
    }
    bool bench = false;
    unsigned submitted = 0;
    void set_constants_borrowed(gfx::Stage stage, int slot, const void* data, size_t size,
                                uint64_t content_version) override {
        if (!bench) set_constants_versioned(stage, slot, data, size, content_version);
    }
    void set_constants_borrowed_batch(const BorrowedCB* cbs, size_t count) override {
        ++cb_batch_calls;
        cb_batch_items += count;
        for (size_t i = 0; i < count; ++i) {
            if (cbs[i].stage == gfx::Stage::Fragment) ++cb_frag_items;
        }
        gfx::Device::set_constants_borrowed_batch(cbs, count);
    }
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override {
        cur_tex[{int(stage), slot}] = t;
    }
    void set_sampler(gfx::Stage stage, int slot, const gfx::Sampler& s) override {
        cur_smp[{int(stage), slot}] = s;
    }
    void set_textures_and_samplers_batch(const BoundTexture* items, size_t count) override {
        ++tex_batch_calls;
        tex_batch_items += count;
        gfx::Device::set_textures_and_samplers_batch(items, count);
    }
    void record_draw(const gfx::DrawCall& c, size_t range_count) {
        RecordedDraw rd;
        rd.vs = c.vs;
        rd.ps = c.ps;
        rd.state = c.state;
        rd.cbs = cur_cbs;
        rd.cb_versions = cur_cb_vers;
        rd.textures = cur_tex;
        rd.samplers = cur_smp;
        rd.range_count = range_count;
        draws.push_back(std::move(rd));
    }
    void draw(const gfx::DrawCall& c) override {
        if (inspect) inspect(c);
        if (bench) ++submitted;
        else record_draw(c, 0);
    }
    bool draw_indexed_ranges(const gfx::DrawCall& c, const gfx::DrawIndexRange*, size_t count) override {
        record_draw(c, count);
        return count > 0;
    }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

void init_tex2d(Texture2D& t, int w, int h, int format = fmt::tex::RGBA32) {
    t.width = w;
    t.height = h;
    t.texture_format = format;
    t.mip_count = 1;
    t.pixels.assign(size_t(w) * size_t(h) * 4u, 255u);
    t.dirty = true;
    t.gpu();  // upload once on SpyDevice
}

void init_mesh(Mesh& mesh) {
    const Vector3 pos[3] = {{0.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 1.0f}};
    const Vector3 nrm[3] = {{0.0f, 0.0f, -1.0f}, {0.0f, 0.0f, -1.0f}, {0.0f, 0.0f, -1.0f}};
    const uint32_t idx[3] = {0, 1, 2};
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
    mesh.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 3, true);
    mesh.set_indices(-1, 0, idx, 3, true, 0);
}

bool same_pipeline_state(const gfx::PipelineState& a, const gfx::PipelineState& b) {
    return a.blend.src == b.blend.src && a.blend.dst == b.blend.dst && a.blend.src_alpha == b.blend.src_alpha &&
           a.blend.dst_alpha == b.blend.dst_alpha && a.blend.op == b.blend.op &&
           a.blend.op_alpha == b.blend.op_alpha && a.blend.write_mask == b.blend.write_mask &&
           a.ztest == b.ztest && a.zwrite == b.zwrite && a.cull == b.cull && a.front_ccw == b.front_ccw &&
           a.depth_clip == b.depth_clip && a.scissor == b.scissor && a.stencil.enabled == b.stencil.enabled;
}

bool same_recorded_draw(const RecordedDraw& a, const RecordedDraw& b, const char* label) {
    if (a.vs != b.vs || a.ps != b.ps) {
        std::printf("  [%s] program mismatch\n", label);
        return false;
    }
    if (!same_pipeline_state(a.state, b.state)) {
        std::printf("  [%s] pipeline state mismatch\n", label);
        return false;
    }
    if (a.cbs != b.cbs) {
        std::printf("  [%s] CB bytes mismatch (a=%zu cbs, b=%zu cbs)\n", label, a.cbs.size(), b.cbs.size());
        return false;
    }
    if (a.textures != b.textures) {
        std::printf("  [%s] texture bindings mismatch\n", label);
        return false;
    }
    if (a.samplers != b.samplers) {
        std::printf("  [%s] sampler bindings mismatch\n", label);
        return false;
    }
    return true;
}

float read_f32(const std::vector<uint8_t>& buf, size_t off) {
    float v = 0.0f;
    if (off + 4 <= buf.size()) std::memcpy(&v, buf.data() + off, 4);
    return v;
}

// 1. PropertySheet::texture_version() unit tests + TexPlan::Global cache hit across scalar/vector writes.
void test_property_sheet_texture_version(SpyDevice& spy) {
    PropertySheet ps;
    const int32_t p_f = property_id("_TexVerTestFloat");
    const int32_t p_v = property_id("_TexVerTestVec");
    const int32_t p_m = property_id("_TexVerTestMat");
    const int32_t p_a = property_id("_TexVerTestArr");
    const int32_t p_t = property_id("_TexVerTestTex");
    const int32_t p_val = property_id("_TexVerTestVal");

    expect_eq(ps.texture_version(), uint64_t(1), "texver: starts at 1");
    const uint64_t tv0 = ps.texture_version();

    // Pure scalar/vector/matrix/array inserts and updates must NOT bump texture_version().
    ps.set_float(p_f, 1.0f);
    ps.set_float(p_f, 2.0f);
    const float v1[4] = {1, 2, 3, 4}, v2[4] = {5, 6, 7, 8};
    ps.set_vector(p_v, v1);
    ps.set_vector(p_v, v2);
    float m1[16]{}, m2[16]{};
    m1[0] = 1.0f;
    m2[0] = 2.0f;
    ps.set_matrix(p_m, m1);
    ps.set_matrix(p_m, m2);
    const float a1[4] = {1, 2, 3, 4}, a2[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    ps.set_array(p_a, a1, 4);
    ps.set_array(p_a, a2, 8);
    PropValue pv_f;
    pv_f.set_float(9.0f);
    ps.set_value(p_val, pv_f);
    pv_f.set_float(10.0f);
    ps.set_value(p_val, pv_f);
    expect_eq(ps.texture_version(), tv0, "texver: scalar/vector/matrix/array/non-tex set_value do not bump");
    expect(ps.version() > tv0, "texver: version() did bump on non-texture writes");

    // set_texture bumps on insert and change, NOT on idempotent repeat.
    Texture2D tex1, tex2;
    ps.set_texture(p_t, &tex1);
    const uint64_t tv1 = ps.texture_version();
    expect(tv1 > tv0, "texver: set_texture insert bumps");
    ps.set_texture(p_t, &tex1);
    expect_eq(ps.texture_version(), tv1, "texver: idempotent set_texture does not bump");
    ps.set_texture(p_t, &tex2);
    const uint64_t tv2 = ps.texture_version();
    expect(tv2 > tv1, "texver: set_texture pointer change bumps");

    // set_texture_st bumps on change, NOT on idempotent repeat.
    const float st1[4] = {2, 2, 0.5f, 0.5f};
    ps.set_texture_st(p_t, st1);
    const uint64_t tv3 = ps.texture_version();
    expect(tv3 > tv2, "texver: set_texture_st bumps");
    ps.set_texture_st(p_t, st1);
    expect_eq(ps.texture_version(), tv3, "texver: idempotent set_texture_st does not bump");

    // forget_texture bumps only when matching texture was present.
    ps.forget_texture(&tex1);
    expect_eq(ps.texture_version(), tv3, "texver: forget_texture miss does not bump");
    ps.forget_texture(&tex2);
    const uint64_t tv4 = ps.texture_version();
    expect(tv4 > tv3, "texver: forget_texture hit bumps");

    // forget_textures bumps when matching texture is cleared.
    ps.set_texture(p_t, &tex1);
    const uint64_t tv5 = ps.texture_version();
    std::vector<const Texture*> sorted = {&tex1};
    ps.forget_textures(sorted);
    const uint64_t tv6 = ps.texture_version();
    expect(tv6 > tv5, "texver: forget_textures hit bumps");

    // Slot type changes bump texture_version() (Texture -> Float, Float -> Vector, Float -> Texture, set_value).
    ps.set_float(p_t, 3.0f);
    const uint64_t tv7 = ps.texture_version();
    expect(tv7 > tv6, "texver: Texture -> Float type change bumps");
    ps.set_vector(p_f, v1);
    const uint64_t tv8 = ps.texture_version();
    expect(tv8 > tv7, "texver: Float -> Vector type change bumps");
    PropValue pv_tex;
    pv_tex.set_texture(&tex1, st1);
    ps.set_value(p_val, pv_tex);
    const uint64_t tv9 = ps.texture_version();
    expect(tv9 > tv8, "texver: set_value Float -> Texture bumps");

    // erase bumps only when key existed.
    expect(!ps.erase(property_id("_NonExistentKeyForTexVer")), "texver: erase missing returns false");
    expect_eq(ps.texture_version(), tv9, "texver: erase missing does not bump");
    expect(ps.erase(p_val), "texver: erase existing returns true");
    const uint64_t tv10 = ps.texture_version();
    expect(tv10 > tv9, "texver: erase existing bumps");

    // clear bumps only when non-empty.
    ps.clear();
    const uint64_t tv11 = ps.texture_version();
    expect(tv11 > tv10, "texver: clear non-empty bumps");
    ps.clear();
    expect_eq(ps.texture_version(), tv11, "texver: clear empty does not bump");

    // Verify PassDrawPlan TexPlan::Global cache stays hot across global scalar/vector writes!
    const int32_t p_gtex = property_id("_HotpathGlobalTex");
    const int32_t p_gflt = property_id("_HotpathGlobalScalar");
    const int32_t p_gvec = property_id("_HotpathGlobalVec");
    Texture2D gtex;
    gtex.filter = 1;  // Bilinear
    init_tex2d(gtex, 8, 8);
    global_properties().set_texture(p_gtex, &gtex);

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps_prog = std::make_shared<SlotProg>();
    ps_prog->stage = gfx::Stage::Fragment;
    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.state.cull.value = 0.0f;
    pass.vs.variants.emplace_back().program = vs;
    auto& pv = pass.ps.variants.emplace_back();
    pv.program = ps_prog;
    pv.textures.push_back({p_gtex, "_HotpathGlobalTex", 0, 0});

    Material mat;
    mat.shader = &sh;
    Mesh mesh;
    init_mesh(mesh);

    // Draw 1 populates TexPlan::Global cache with Bilinear sampler.
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect(spy.draws.size() == 1 && spy.draws[0].samplers[{int(gfx::Stage::Fragment), 0}].filter == gfx::Filter::Bilinear,
           "texver plan: first draw caches Bilinear global sampler");

    // Mutate filter_mode directly without bumping texture_state_generation(), then bump
    // global_properties().version() via scalar/vector writes (texture_version() stays unchanged).
    // A cache hit must return the cached Bilinear sampler without re-calling virtual sampler().
    gtex.filter = 0;  // Point
    global_properties().set_float(p_gflt, 1.25f);
    const float gv[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    global_properties().set_vector(p_gvec, gv);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect(spy.draws.size() == 1 && spy.draws[0].samplers[{int(gfx::Stage::Fragment), 0}].filter == gfx::Filter::Bilinear,
           "texver plan: global scalar/vector writes keep TexPlan::Global cache hot");

    // Now bump global_properties().texture_version() via set_texture_st -> cache misses and re-queries sampler!
    const float gst[4] = {2.0f, 2.0f, 0.0f, 0.0f};
    global_properties().set_texture_st(p_gtex, gst);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect(spy.draws.size() == 1 && spy.draws[0].samplers[{int(gfx::Stage::Fragment), 0}].filter == gfx::Filter::Point,
           "texver plan: set_texture_st invalidates TexPlan::Global cache");

    // Changing global texture binds the new GPU texture.
    Texture2D gtex2;
    init_tex2d(gtex2, 4, 4);
    global_properties().set_texture(p_gtex, &gtex2);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect(spy.draws.size() == 1 && spy.draws[0].textures[{int(gfx::Stage::Fragment), 0}] == gtex2.tex.get(),
           "texver plan: set_texture invalidates TexPlan::Global cache and binds new texture");

    global_properties().erase(p_gtex);
    global_properties().erase(p_gflt);
    global_properties().erase(p_gvec);
}

// Helper: execute reference slow path via detail::draw_pass.
RecordedDraw run_slow_unlit_ref(SpyDevice& spy, const ShaderData& sd, const ShaderPass& pass, Material& mat,
                                const PropertySheet* mpb, const std::vector<std::string>& kws, const Matrix4& world,
                                const gfx::DrawCall& call) {
    spy.reset_recording();
    detail::Props props{mpb, &mat.props, &sd, nullptr};
    detail::DrawEnv env = detail::make_env(world);
    detail::draw_pass(sd, pass, props, kws, env, call);
    expect_eq(spy.draws.size(), size_t(1), "slow ref: emitted 1 draw");
    return spy.draws[0];
}

void test_draw_matrix_scratch(SpyDevice& spy) {
    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    auto& pass = sh.data->subshaders.emplace_back().passes.emplace_back();
    auto& vv = pass.vs.variants.emplace_back();
    vv.program = std::make_shared<SlotProg>();
    vv.program->stage = gfx::Stage::Vertex;
    auto& pv = pass.ps.variants.emplace_back();
    pv.program = std::make_shared<SlotProg>();
    pv.program->stage = gfx::Stage::Fragment;
    vv.cbs.push_back({-1, "", 0, 256,
                      {{property_id("unity_ObjectToWorld"), "unity_ObjectToWorld", 0, 0, 4, 4, true},
                       {property_id("unity_WorldToObject"), "unity_WorldToObject", 64, 0, 4, 4, true},
                       {property_id("unity_MatrixMV"), "unity_MatrixMV", 128, 0, 4, 4, true},
                       {property_id("unity_MatrixMVP"), "unity_MatrixMVP", 192, 0, 4, 4, true}}});
    pv.cbs = vv.cbs;
    Material mat;
    mat.shader = &sh;
    Mesh mesh;
    init_mesh(mesh);
    gfx::DrawCall mc_call;
    gfx::VertexAttrib attrs[Mesh::kChannels]{};
    expect(mesh.geometry(0, mc_call, attrs), "matrix test geometry");
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    const auto identity = spy.draws.at(0);

    // The camera loop shares one MeshCall across unrelated renderers. Alternate
    // a warm two-stream mesh with a cold one-stream mesh and a failed submission.
    {
        detail::MeshCall scratch;
        Mesh positions, empty;
        init_mesh(positions);
        positions.set_channel(1, gfx::AttribFormat::Float32, 3, nullptr, 0);
        const gfx::UniformBufferBinding previous{};
        int seen = 0;
        spy.inspect = [&](const gfx::DrawCall& c) {
            const int channels = seen++ == 1 ? 1 : 2;
            expect(c.attrib_count == channels && c.stream_count == channels && c.index_count == 3 &&
                       c.attribs[0].semantic == gfx::Semantic::Position && !c.uniform_buffers,
                   "reused mesh scratch only submits the current streams and bindings");
        };
        for (Mesh* m : {&mesh, &empty, &positions, &mesh}) {
            // Simulate a binding left by a resolved pass before the next draw.
            scratch.call.uniform_buffers = &previous;
            detail::submit_mesh_draw_cached(scratch, m, 0, Matrix4::identity(), &mat, nullptr, nullptr, nullptr,
                                            nullptr, detail::TransformWorldCache::kInvalid);
        }
        spy.inspect = {};
        expect(seen == 3, "empty mesh cannot replay the previous submission");
    }

    // Scratch matrices must be filled on demand even when the previous draw used identity.
    for (float x : {1.f, -2.f, 3.f}) {
        const Matrix4 world = Matrix4::trs({x, 2, 3}, {0, 0, 0, 1}, {x, .5f, 2});
        const auto ref = run_slow_unlit_ref(spy, *sh.data, pass, mat, nullptr, {}, world, mc_call);
        spy.reset_recording();
        submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
        expect(spy.draws.size() == 1 && same_recorded_draw(spy.draws[0], ref, "draw matrices"),
               "world inverse, MV, MVP and winding follow each transform on a warm plan");
    }

    Matrix4 world = Matrix4::scale(2, 3, 4);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    expect(spy.draws.at(0).cb_versions == spy.draws.at(1).cb_versions,
           "same unversioned world preserves matrix CB versions across stages");
    world.m[12] = 7;
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    expect(spy.draws.at(1).cb_versions != spy.draws.at(2).cb_versions && spy.draws[1].cbs != spy.draws[2].cbs,
           "in-place world change updates the plan");
    gl_push_matrix();
    gl_load_pixel_matrix(0, 32, 0, 64);
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    expect(spy.draws.at(2).cb_versions != spy.draws.at(3).cb_versions && spy.draws[2].cbs != spy.draws[3].cbs,
           "same world under a new projection refreshes MVP");
    gl_pop_matrix();
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    expect(spy.draws.at(2).cbs == spy.draws.at(4).cbs, "restoring projection restores MVP");

    spy.bench = true;
    Matrix4 repeated = Matrix4::scale(2, 3, 4);
    for (bool moving : {false, true}) {
        radical::test::draw_bench(moving ? "matrix changing" : "matrix repeated", 200000, [&](int i) {
            if (moving) repeated.m[12] = float(i);
            submit_mesh_draw(&mesh, 0, repeated, &mat, nullptr);
            return spy.submitted;
        });
    }
    spy.bench = false;

    // The identity shortcut preserves positive zeros, including the inverse translation.
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect(spy.draws.size() == 1 && same_recorded_draw(spy.draws[0], identity, "restored identity"),
           "identity after a non-identity transform restores both stages");

    // Rebuild a world-only variant, then change the camera without changing the world.
    vv.cbs[0].params.resize(2);
    pv.cbs = vv.cbs;
    mat.touch_keywords();
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    gl_push_matrix();
    gl_load_pixel_matrix(0, 128, 0, 128);
    submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
    gl_pop_matrix();
    expect(spy.draws.at(0).cb_versions == spy.draws.at(1).cb_versions,
           "world-only variant keeps both CB versions through projection changes");
}

// Use the device's actual source-range test without depending on Vita SDK types.
struct ReflectedProg final : gfx::Program {
    struct Fallback { int slot, offset; unsigned floats, elements; };
    struct Cross { std::string name; };
    std::vector<gfx::gxm::DirectUniform> direct_uniforms;
    std::vector<gfx::gxm::DirectF16Uniform> direct_f16_uniforms;
    std::vector<Fallback> fallback_uniforms;
    std::vector<gfx::gxm::CameraCopy> camera_copies;
    std::vector<Cross> cross_uniforms;
    std::vector<gfx::ProgramLayout::Constant> constants;
    bool reflect = true;
    bool reads_constant_range(int slot, uint32_t offset, uint32_t bytes, const Program* paired_vs) const override {
        return !reflect || gfx::gxm::reads_constant_range(*this, slot, offset, bytes,
                                                         static_cast<const ReflectedProg*>(paired_vs));
    }
};

void test_gxm_constant_reads(SpyDevice& spy) {
    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    auto& pass = sh.data->subshaders.emplace_back().passes.emplace_back();
    pass.tags["LightMode"] = "ForwardBase";
    auto vs = std::make_shared<ReflectedProg>();
    auto ps = std::make_shared<ReflectedProg>();
    ps->stage = gfx::Stage::Fragment;
    auto& vv = pass.vs.variants.emplace_back();
    auto& pv = pass.ps.variants.emplace_back();
    vv.program = vs;
    pv.program = ps;
    const auto tint = property_id("_Tint"), cross = property_id("_Cross");
    vv.cbs.push_back({-1, "", 0, 128,
                      {{property_id("unity_ObjectToWorld"), "unity_ObjectToWorld", 0, 0, 4, 4, true},
                       {property_id("unity_WorldToObject"), "unity_WorldToObject", 64, 0, 4, 4, true}}});
    vv.cbs.push_back({-1, "", 1, 64, {{property_id("unity_MatrixVP"), "unity_MatrixVP", 0, 0, 4, 4, true}}});
    pv.cbs.push_back({-1, "", 0, 80, {{tint, "_Tint", 0, 0, 4},
                                       {property_id("unity_WorldToObject"), "unity_WorldToObject", 16, 0, 4, 4, true}}});
    pv.cbs.push_back({-1, "", 1, 16, {{cross, "_Cross", 0, 0, 4}}});
    pv.cbs.push_back(vv.cbs[0]);
    pv.cbs.back().slot = 2;
    vs->direct_uniforms.push_back({0, 0, 64, 0});
    vs->camera_copies.push_back({1, 0, 0, 64});
    vs->cross_uniforms.push_back({"_Cross"});
    ps->constants.push_back({"_Cross", 1, 0, 16});
    ps->direct_f16_uniforms.push_back({0, 0, 4, 0});
    ps->fallback_uniforms.push_back({3, 32, 2, 3});
    expect(ps->reads_constant_range(3, 68, 4, vs.get()) && !ps->reads_constant_range(3, 72, 4, vs.get()),
           "fallback arrays use 16-byte source strides");
    expect(ps->reads_constant_range(0, 12, 8, vs.get()) && !ps->reads_constant_range(0, 16, 64, vs.get()),
           "half uniform reads four F32 source components, excluding the next field");
    expect(!ps->reads_constant_range(1, 0, 16, nullptr), "cross-stage interest belongs to the paired VS");

    Material mat;
    mat.shader = &sh;
    Mesh mesh;
    init_mesh(mesh);
    const float color[] = {1, 2, 3, 4};
    mat.props.set_vector(tint, color);
    PropertySheet mpb;
    mpb.set_vector(cross, color);
    RecordedDraw ref;
    for (bool reflect : {false, true}) {
        vs->reflect = ps->reflect = reflect;
        mat.touch_keywords();
        Matrix4 world = Matrix4::scale(2, 3, 4);
        spy.reset_recording();
        submit_mesh_draw(&mesh, 0, world, &mat, &mpb);
        const auto& draw = spy.draws.at(0);
        if (!reflect) {
            ref = draw;
            expect(ref.cbs.size() == 5, "unknown reflection retains every buffer");
        } else {
            expect(draw.cbs.size() == 4 && !draw.cbs.count({1, 2}), "unused fragment slot omitted");
            expect(!std::memcmp(draw.cbs.at({1, 1}).data(), color, sizeof color),
                   "vertex shader receives the fragment-only property block override");
            for (auto [stage, slot, bytes] : {std::array{0, 0, 64}, std::array{0, 1, 64},
                                             std::array{1, 0, 16}, std::array{1, 1, 16}}) {
                const auto key = std::make_pair(stage, slot);
                expect(!std::memcmp(draw.cbs.at(key).data(), ref.cbs.at(key).data(), bytes),
                       "direct, camera, half and cross-stage override sources match full plan");
            }
            world.m[12] = 7;
            submit_mesh_draw(&mesh, 0, world, &mat, &mpb);
            expect(spy.draws[0].cb_versions.at({1, 0}) == spy.draws[1].cb_versions.at({1, 0}) &&
                   spy.draws[0].cb_versions.at({0, 0}) != spy.draws[1].cb_versions.at({0, 0}),
                   "unused inverse no longer invalidates the fragment uniform buffer on every object");
        }
        spy.bench = true;
        spy.submitted = 0;
        radical::test::draw_bench(reflect ? "forward reflected" : "forward full", 300000, [&](int i) {
            world.m[12] = float(i);
            submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
            return spy.submitted;
        });
        spy.bench = false;
    }
    spy.reset_recording();
    gfx::DrawCall call;
    call.index_count = 3;
    expect(submit_plain_sprite_draw(&mat, nullptr, Matrix4::identity(), call) && spy.draws.at(0).cbs.size() == 5,
           "sprite plans retain all slots for replay with alternate programs");
}

// 2. MaterialPropertyBlock overrides on PassDrawPlan fast path vs slow path.
void test_mpb_pass_draw_plan_parity(SpyDevice& spy) {
    const int32_t p_col = property_id("_Color");
    const int32_t p_scale = property_id("_SpawnScale");
    const int32_t p_tex = property_id("_MainTex");
    const int32_t p_tex_st = property_id("_MainTex_ST");
    const int32_t p_tex_ts = property_id("_MainTex_TexelSize");
    const int32_t p_mat = property_id("_ExtraMat");
    const int32_t p_cull = property_id("_TestMpbCull");
    const int32_t p_unused = property_id("_UnusedMpbProp");

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<SlotProg>();
    ps->stage = gfx::Stage::Fragment;

    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.state.cull.prop = p_cull;
    pass.state.cull.value = 2.0f;
    auto& vv = pass.vs.variants.emplace_back();
    vv.program = vs;
    vv.cbs.push_back({-1, "", 0, 64, {{property_id("unity_ObjectToWorld"), "unity_ObjectToWorld", 0, 0, 4, 4, true}}});

    auto& pv = pass.ps.variants.emplace_back();
    pv.program = ps;
    pv.cbs.push_back(
        {-1,
         "",
         0,
         128,
         {{p_col, "_Color", 0, 0, 4},
          {p_scale, "_SpawnScale", 16, 0, 1},
          {p_tex_st, "_MainTex_ST", 32, 0, 4},
          {p_tex_ts, "_MainTex_TexelSize", 48, 0, 4},
          {p_mat, "_ExtraMat", 64, 0, 4, 4, true}}});
    pv.textures.push_back({p_tex, "_MainTex", 0, 0});

    Texture2D mat_tex, mpb_tex;
    init_tex2d(mat_tex, 16, 8);
    init_tex2d(mpb_tex, 32, 64);

    Material mat;
    mat.shader = &sh;
    const float base_col[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    mat.props.set_vector(p_col, base_col);
    mat.props.set_float(p_scale, 1.0f);
    mat.props.set_texture(p_tex, &mat_tex);
    const float base_st[4] = {2.0f, 3.0f, 0.1f, 0.2f};
    mat.props.set_texture_st(p_tex, base_st);

    Mesh mesh;
    init_mesh(mesh);
    gfx::DrawCall mc_call{};
    gfx::VertexAttrib mc_attribs[Mesh::kChannels]{};
    expect(mesh.geometry(0, mc_call, mc_attribs), "mpb test: mesh geometry");

    // Warm the PassDrawPlan with a plain draw.
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    const uint64_t builds_after_warm = detail::pass_draw_plan_builds_for_test();

    // Case A: MPB overrides scalar + color + matrix + texture (with custom ST and 32x64 TexelSize) + PassState cull!
    PropertySheet mpb;
    const float ovr_col[4] = {0.2f, 0.8f, 0.4f, 0.9f};
    mpb.set_vector(p_col, ovr_col);
    mpb.set_float(p_scale, 0.375f);
    mpb.set_texture(p_tex, &mpb_tex);
    const float ovr_st[4] = {4.0f, 5.0f, 0.25f, 0.75f};
    mpb.set_texture_st(p_tex, ovr_st);
    float ovr_mat[16]{};
    for (int i = 0; i < 16; ++i) ovr_mat[i] = float(i + 1);
    mpb.set_matrix(p_mat, ovr_mat);
    mpb.set_float(p_cull, 0.0f);

    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb);
    expect_eq(detail::pass_draw_plan_builds_for_test(), builds_after_warm,
              "mpb test: MPB draw reuses cached PassDrawPlan without rebuild");
    expect_eq(spy.draws.size(), size_t(1), "mpb test: Case A emitted 1 draw");
    const RecordedDraw fast_a = spy.draws[0];
    // VS CB0 was NOT touched by MPB -> must remain versioned (> 0) for UbPackCache hits!
    expect(fast_a.cb_versions.at({int(gfx::Stage::Vertex), 0}) != 0,
           "mpb test: untouched VS CB0 stays versioned on PassDrawPlan fast path");
    const RecordedDraw slow_a =
        run_slow_unlit_ref(spy, *sh.data, pass, mat, &mpb, mat.keywords, Matrix4::identity(), mc_call);
    expect(same_recorded_draw(fast_a, slow_a, "MPB scalar+vec+mat+tex+ST+TexelSize+state"),
           "mpb test: Case A fast path matches slow path bit-for-bit");

    // Case B: MPB overrides texture with nullptr (must shadow material texture -> default_gpu & 4x4 texel size).
    PropertySheet mpb_null_tex;
    mpb_null_tex.set_texture(p_tex, nullptr);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_null_tex);
    const RecordedDraw fast_b = spy.draws[0];
    const RecordedDraw slow_b =
        run_slow_unlit_ref(spy, *sh.data, pass, mat, &mpb_null_tex, mat.keywords, Matrix4::identity(), mc_call);
    expect(same_recorded_draw(fast_b, slow_b, "MPB null texture shadows material texture"),
           "mpb test: Case B fast path matches slow path bit-for-bit");

    // Case C: MPB overrides BOTH _MainTex and explicit _MainTex_ST -> explicit _MainTex_ST wins!
    PropertySheet mpb_both_st;
    mpb_both_st.set_texture(p_tex, &mpb_tex);
    mpb_both_st.set_texture_st(p_tex, ovr_st);
    const float explicit_st[4] = {9.0f, 8.0f, 7.0f, 6.0f};
    mpb_both_st.set_vector(p_tex_st, explicit_st);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_both_st);
    const RecordedDraw fast_c = spy.draws[0];
    const RecordedDraw slow_c =
        run_slow_unlit_ref(spy, *sh.data, pass, mat, &mpb_both_st, mat.keywords, Matrix4::identity(), mc_call);
    expect(same_recorded_draw(fast_c, slow_c, "MPB explicit _ST wins over texture ST"),
           "mpb test: Case C fast path matches slow path bit-for-bit");

    // Case D: MPB contains only an unread property -> ALL CBs stay versioned!
    PropertySheet mpb_unused;
    mpb_unused.set_float(p_unused, 123.0f);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_unused);
    const RecordedDraw fast_d = spy.draws[0];
    expect(fast_d.cb_versions.at({int(gfx::Stage::Vertex), 0}) != 0 &&
               fast_d.cb_versions.at({int(gfx::Stage::Fragment), 0}) != 0,
           "mpb test: unread MPB property keeps ALL CBs versioned");
    const RecordedDraw slow_d =
        run_slow_unlit_ref(spy, *sh.data, pass, mat, &mpb_unused, mat.keywords, Matrix4::identity(), mc_call);
    expect(same_recorded_draw(fast_d, slow_d, "MPB unread property"),
           "mpb test: Case D fast path matches slow path bit-for-bit");

    // Case E: Plain draw AFTER MPB draws must NOT retain any MPB values (plan CBs were never mutated)!
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    const RecordedDraw fast_e = spy.draws[0];
    const RecordedDraw slow_e =
        run_slow_unlit_ref(spy, *sh.data, pass, mat, nullptr, mat.keywords, Matrix4::identity(), mc_call);
    expect(same_recorded_draw(fast_e, slow_e, "plain draw after MPB draws"),
           "mpb test: Case E plain draw unaffected by prior MPB draws");

    // Case F: Legacy PrePass (DeferredLighting) with MPB override on PrePassFinal!
    {
        Shader lsh;
        lsh.data = std::make_shared<ShaderData>();
        lsh.data->ok = true;
        lsh.data->subshaders.resize(1);
        auto lvs = std::make_shared<SlotProg>();
        lvs->stage = gfx::Stage::Vertex;
        auto lbase_ps = std::make_shared<SlotProg>();
        lbase_ps->stage = gfx::Stage::Fragment;
        auto lfin_ps = std::make_shared<SlotProg>();
        lfin_ps->stage = gfx::Stage::Fragment;
        lfin_ps->reads_slots = false;  // single-pass eligible

        auto& passes = lsh.data->subshaders[0].passes;
        passes.resize(2);
        auto& bp = passes[0];
        bp.tags["LightMode"] = "PrePassBase";
        bp.state.cull.value = 0.0f;
        bp.state.zwrite.value = 1.0f;
        bp.state.ztest.value = 4.0f;
        bp.vs.variants.emplace_back().program = lvs;
        auto& bpv = bp.ps.variants.emplace_back();
        bpv.program = lbase_ps;
        bpv.cbs.push_back({-1, "", 0, 16, {{p_scale, "_SpawnScale", 0, 0, 1}}});

        auto& fp = passes[1];
        fp.tags["LightMode"] = "PrePassFinal";
        fp.state.cull.value = 0.0f;
        fp.state.zwrite.value = 0.0f;
        fp.state.ztest.value = 3.0f;
        fp.vs.variants.emplace_back().program = lvs;
        auto& fpv = fp.ps.variants.emplace_back();
        fpv.program = lfin_ps;
        fpv.cbs.push_back({-1, "", 0, 32, {{p_col, "_Color", 0, 0, 4}, {p_scale, "_SpawnScale", 16, 0, 1}}});

        Material lmat;
        lmat.shader = &lsh;
        lmat.props.set_vector(p_col, base_col);
        lmat.props.set_float(p_scale, 1.0f);

        RenderTexture rt;
        rt.width = 64;
        rt.height = 64;
        rt.color_format = fmt::R8G8B8A8_UNorm;
        rt.depth_format = fmt::D24_UNorm_S8_UInt;
        expect(rt.create(), "mpb legacy: RT created");

        Camera cam;
        cam.target_texture = &rt;
        cam.rendering_path = Camera::DeferredLighting;
        cam.orthographic = false;
        GameObject cam_go;
        Transform cam_tr;
        cam_go.add_component(&cam_tr);
        cam_go.add_component(&cam);

        // Warm cached PrePass plan via render_camera_scene.
        queue_mesh(&mesh, 0, Matrix4::identity(), &lmat, 0, &cam, nullptr);
        render_camera_scene(&cam);
        const uint64_t pre_builds = detail::pass_draw_plan_builds_for_test();

        // Draw with MPB on Legacy Deferred cached path.
        MaterialPropertyBlock lmpb;
        lmpb.props.set_vector(p_col, ovr_col);
        lmpb.props.set_float(p_scale, 0.75f);
        spy.reset_recording();
        queue_mesh(&mesh, 0, Matrix4::identity(), &lmat, 0, &cam, &lmpb);
        render_camera_scene(&cam);
        expect_eq(detail::pass_draw_plan_builds_for_test(), pre_builds,
                  "mpb legacy: MPB draw reuses cached LegacyPrepass PassDrawPlan");
        expect_eq(spy.draws.size(), size_t(1), "mpb legacy: single-pass PrePassFinal emitted 1 draw");
        const auto& cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(cb0, 0) - 0.2f) < 1e-6f && std::fabs(read_f32(cb0, 4) - 0.8f) < 1e-6f &&
                   std::fabs(read_f32(cb0, 16) - 0.75f) < 1e-6f,
               "mpb legacy: PrePassFinal received MPB _Color and _SpawnScale");

        // Follow-up draw without MPB must see material's original values!
        spy.reset_recording();
        queue_mesh(&mesh, 0, Matrix4::identity(), &lmat, 0, &cam, nullptr);
        render_camera_scene(&cam);
        const auto& cb0_plain = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(cb0_plain, 0) - 1.0f) < 1e-6f &&
                   std::fabs(read_f32(cb0_plain, 16) - 1.0f) < 1e-6f,
               "mpb legacy: plain draw after MPB retains original material CB values");

        // Case F2: PrePassBase PassState property (_Cull / _ZWrite) overridden via MPB stays on cached path!
        const int32_t p_bp_cull = property_id("_TestLegacyBaseCull");
        const int32_t p_bp_zwrite = property_id("_TestLegacyBaseZWrite");
        bp.state.cull.prop = p_bp_cull;
        bp.state.cull.value = 2.0f;    // Back
        bp.state.zwrite.prop = p_bp_zwrite;
        bp.state.zwrite.value = 1.0f;  // On
        fp.state.cull.value = 2.0f;
        // Make PrePassFinal read _LightBuffer so PrePassBase actually runs and receives &base_state.
        lfin_ps->reads_slots = true;
        fpv.textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
        fp.ps.cache = std::make_shared<VariantCache>();
        // Warm cache with default cull=2, zwrite=1.
        spy.reset_recording();
        queue_mesh(&mesh, 0, Matrix4::identity(), &lmat, 0, &cam, nullptr);
        render_camera_scene(&cam);
        expect_eq(spy.draws.size(), size_t(2), "mpb legacy base state: baseline emits base + final");
        expect_eq(int(spy.draws[0].state.cull), 2, "mpb legacy base state: baseline base cull=2");

        // Override PrePassBase _Cull -> 0 (Off) via MPB without rebuilding plan.
        const uint64_t builds_before_bp_state = detail::pass_draw_plan_builds_for_test();
        MaterialPropertyBlock bp_cull_mpb;
        bp_cull_mpb.props.set_float(p_bp_cull, 0.0f);
        spy.reset_recording();
        queue_mesh(&mesh, 0, Matrix4::identity(), &lmat, 0, &cam, &bp_cull_mpb);
        render_camera_scene(&cam);
        expect_eq(detail::pass_draw_plan_builds_for_test(), builds_before_bp_state,
                  "mpb legacy base state: MPB base state override stays on cached PassDrawPlan");
        expect_eq(spy.draws.size(), size_t(2), "mpb legacy base state: cull=0 override emits base + final");
        expect_eq(int(spy.draws[0].state.cull), 0, "mpb legacy base state: PrePassBase received MPB cull=0");

        // Override PrePassBase _ZWrite -> 0 via MPB -> rejected from Legacy Deferred (NotLegacy, 0 draws).
        MaterialPropertyBlock bp_zw_mpb;
        bp_zw_mpb.props.set_float(p_bp_zwrite, 0.0f);
        spy.reset_recording();
        queue_mesh(&mesh, 0, Matrix4::identity(), &lmat, 0, &cam, &bp_zw_mpb);
        render_camera_scene(&cam);
        expect_eq(spy.draws.size(), size_t(0), "mpb legacy base state: MPB zwrite=0 rejects deferred prepass");

        rt.release();
    }
}

// 4. Regression test: clone_material_pass_caches remaps TexPlan::MatProp::cached_props_ver so
//    mutating a cloned Material's texture cannot falsely match src's texture_version().
void test_clone_draw_plan_remaps_tex_version(SpyDevice& spy) {
    const int32_t p_tex = property_id("_MainTex");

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
    pass.vs.variants.emplace_back().program = vs;
    auto& pv = pass.ps.variants.emplace_back();
    pv.program = ps;
    pv.textures.push_back({p_tex, "_MainTex", 0, 0});

    Texture2D t1, t2, t3;
    init_tex2d(t1, 4, 4);
    init_tex2d(t2, 4, 4);
    init_tex2d(t3, 4, 4);

    Mesh mesh;
    init_mesh(mesh);

    // Advance src.props.texture_version() to 3 (1 -> 2 -> 3) with final texture T2.
    Material src;
    src.shader = &sh;
    src.props.set_texture(p_tex, &t1);  // tex_ver = 2
    src.props.set_texture(p_tex, &t2);  // tex_ver = 3
    expect_eq(src.props.texture_version(), uint64_t(3), "clone texver: src starts at tex_ver=3");

    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &src, nullptr);
    expect(spy.draws.size() == 1 && spy.draws[0].textures[{int(gfx::Stage::Fragment), 0}] == t2.tex.get(),
           "clone texver: src binds T2 and populates MatProp cache at tex_ver=3");

    // Clone src -> dst: copy-assigning props sets dst.props.texture_version() to 2.
    Material dst;
    dst.shader = src.shader;
    dst.props = src.props;
    dst.keywords = src.keywords;
    expect_eq(dst.props.texture_version(), uint64_t(2), "clone texver: cloned dst starts at tex_ver=2");
    clone_material_pass_caches(src, dst);

    // Now set_texture(T3) bumps dst.props.texture_version() from 2 -> 3 (matching src's old tex_ver=3!).
    dst.props.set_texture(p_tex, &t3);
    expect_eq(dst.props.texture_version(), uint64_t(3), "clone texver: dst set_texture(T3) reaches tex_ver=3");
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &dst, nullptr);
    expect(spy.draws.size() == 1 && spy.draws[0].textures[{int(gfx::Stage::Fragment), 0}] == t3.tex.get(),
           "clone texver: dst binds T3 (no stale T2 hit from unremapped cached_props_ver)");
}

// 3. Lightmapped Forward meshes (ForwardBase + ForwardAdd + MPB + static batch) on PassDrawPlan fast path.
void test_lightmapped_forward_pass_draw_plan(SpyDevice& spy) {
    const int32_t p_lm = property_id("unity_Lightmap");
    const int32_t p_lmdir = property_id("unity_LightmapInd");
    const int32_t p_lmmask = property_id("unity_ShadowMask");
    const int32_t p_lmst = property_id("unity_LightmapST");
    const int32_t p_lmhdr = property_id("unity_Lightmap_HDR");
    const int32_t p_col = property_id("_Color");
    const int32_t p_albedo = property_id("_MainTex");

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->keyword_names = {"DIRECTIONAL", "LIGHTMAP_ON", "DIRLIGHTMAP_COMBINED", "SHADOWS_SHADOWMASK", "POINT"};
    sh.data->subshaders.resize(1);

    auto vs_base = std::make_shared<SlotProg>();
    vs_base->stage = gfx::Stage::Vertex;
    auto ps_unbaked = std::make_shared<SlotProg>();
    ps_unbaked->stage = gfx::Stage::Fragment;
    auto ps_lm = std::make_shared<SlotProg>();
    ps_lm->stage = gfx::Stage::Fragment;
    auto ps_lm_dir = std::make_shared<SlotProg>();
    ps_lm_dir->stage = gfx::Stage::Fragment;
    auto ps_lm_dir_mask = std::make_shared<SlotProg>();
    ps_lm_dir_mask->stage = gfx::Stage::Fragment;
    auto vs_add = std::make_shared<SlotProg>();
    vs_add->stage = gfx::Stage::Vertex;
    auto ps_add = std::make_shared<SlotProg>();
    ps_add->stage = gfx::Stage::Fragment;

    // Pass 0: ForwardBase, Pass 1: ForwardAdd
    auto& lm_passes = sh.data->subshaders[0].passes;
    lm_passes.resize(2);
    auto& base = lm_passes[0];
    base.tags["LightMode"] = "ForwardBase";
    base.state.cull.value = 0.0f;
    {
        auto& vv = base.vs.variants.emplace_back();
        vv.program = vs_base;
        vv.cbs.push_back({-1, "", 0, 16, {{p_lmst, "unity_LightmapST", 0, 0, 4}}});
    }
    auto add_base_ps = [&](std::shared_ptr<gfx::Program> prog, std::vector<uint16_t> kws, bool has_dir, bool has_mask) {
        auto& pv = base.ps.variants.emplace_back();
        pv.program = std::move(prog);
        pv.keywords = std::move(kws);
        pv.cbs.push_back({-1, "", 0, 32, {{p_col, "_Color", 0, 0, 4}, {p_lmhdr, "unity_Lightmap_HDR", 16, 0, 4}}});
        pv.textures.push_back({p_albedo, "_MainTex", 0, 0});
        pv.textures.push_back({p_lm, "unity_Lightmap", 1, 1});
        if (has_dir) pv.textures.push_back({p_lmdir, "unity_LightmapInd", 2, 2});
        if (has_mask) pv.textures.push_back({p_lmmask, "unity_ShadowMask", 3, 3});
    };
    add_base_ps(ps_unbaked, {0}, false, false);
    add_base_ps(ps_lm, {0, 1}, false, false);
    add_base_ps(ps_lm_dir, {0, 1, 2}, true, false);
    add_base_ps(ps_lm_dir_mask, {0, 1, 2, 3}, true, true);

    // Pass 1: ForwardAdd (for realtime point light)
    auto& add = lm_passes[1];
    add.tags["LightMode"] = "ForwardAdd";
    add.state.cull.value = 0.0f;
    {
        auto& vv = add.vs.variants.emplace_back();
        vv.program = vs_add;
        vv.keywords = {4};
        auto& pv = add.ps.variants.emplace_back();
        pv.program = ps_add;
        pv.keywords = {4};
        pv.cbs.push_back({-1, "", 0, 16, {{p_col, "_Color", 0, 0, 4}}});
    }

    Texture2D albedo_tex, lm_color, lm_dir, lm_mask;
    init_tex2d(albedo_tex, 8, 8);
    init_tex2d(lm_color, 16, 16, fmt::tex::RGBA32);
    init_tex2d(lm_dir, 16, 16, fmt::tex::RGBA32);
    init_tex2d(lm_mask, 16, 16, fmt::tex::RGBA32);

    Material mat;
    mat.shader = &sh;
    const float base_col[4] = {0.9f, 0.8f, 0.7f, 1.0f};
    mat.props.set_vector(p_col, base_col);
    mat.props.set_texture(p_albedo, &albedo_tex);

    Mesh mesh;
    init_mesh(mesh);

    GameObject go;
    Transform tr;
    MeshFilter mf;
    MeshRenderer mr;
    mf.shared_mesh = &mesh;
    mr.push_shared_material(&mat);
    go.add_component(&tr);
    go.add_component(&mf);
    go.add_component(&mr);
    mr.set_lightmap({0, {0.5f, 0.25f, 0.125f, 0.75f}});

    RenderTexture rt;
    rt.width = 64;
    rt.height = 64;
    rt.color_format = fmt::R8G8B8A8_UNorm;
    rt.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(rt.create(), "lm forward: RT created");

    Camera cam;
    cam.target_texture = &rt;
    cam.rendering_path = 1;  // Forward
    GameObject cam_go;
    Transform cam_tr;
    cam_go.add_component(&cam_tr);
    cam_go.add_component(&cam);

    auto& settings = const_cast<assets::Settings&>(assets::settings());
    const int saved_cs = settings.active_color_space;
    settings.active_color_space = 0;  // Gamma -> RGBM decode (5.0, 1.0, 0, 0)

    set_lightmaps_mode(1);
    set_lightmaps({{lm_color.instance_id, lm_dir.instance_id, lm_mask.instance_id}});

    // Also set unity_Lightmap_HDR in global_properties() to verify LmIndex still overrides it directly!
    const float bogus_global_hdr[4] = {99.0f, 99.0f, 0.0f, 0.0f};
    global_properties().set_vector(p_lmhdr, bogus_global_hdr);

    // Draw 1: Full baked lightmap (color + dir + shadow_mask) via render_camera_scene.
    const uint64_t builds_before = detail::pass_draw_plan_builds_for_test();
    spy.reset_recording();
    render_camera_scene(&cam);
    const uint64_t builds_after_first = detail::pass_draw_plan_builds_for_test();
    expect_eq(builds_after_first, builds_before + 1, "lm forward: built ForwardLightmap PassDrawPlan once");
    expect_eq(spy.draws.size(), size_t(1), "lm forward: emitted 1 ForwardBase draw");
    expect(spy.draws[0].ps == ps_lm_dir_mask.get(),
           "lm forward: selected LIGHTMAP_ON + DIRLIGHTMAP_COMBINED + SHADOWS_SHADOWMASK variant");
    expect(spy.draws[0].textures[{int(gfx::Stage::Fragment), 1}] == lm_color.tex.get(),
           "lm forward: bound unity_Lightmap");
    expect(spy.draws[0].textures[{int(gfx::Stage::Fragment), 2}] == lm_dir.tex.get(),
           "lm forward: bound unity_LightmapInd");
    expect(spy.draws[0].textures[{int(gfx::Stage::Fragment), 3}] == lm_mask.tex.get(),
           "lm forward: bound unity_ShadowMask");
    {
        const auto& vs_cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Vertex), 0});
        expect(std::fabs(read_f32(vs_cb0, 0) - 0.5f) < 1e-6f && std::fabs(read_f32(vs_cb0, 4) - 0.25f) < 1e-6f &&
                   std::fabs(read_f32(vs_cb0, 8) - 0.125f) < 1e-6f && std::fabs(read_f32(vs_cb0, 12) - 0.75f) < 1e-6f,
               "lm forward: unity_LightmapST matches renderer scale_offset");
        const auto& ps_cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(ps_cb0, 16) - 5.0f) < 1e-6f && std::fabs(read_f32(ps_cb0, 20) - 1.0f) < 1e-6f,
               "lm forward: unity_Lightmap_HDR matches Gamma RGBM (5.0, 1.0) despite global override");
        expect(spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0}) != 0 &&
                   spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0}) != 0,
               "lm forward: CBs remain versioned");
    }

    // Draw 2: Same renderer again -> zero plan rebuilds AND identical CB versions (UbPackCache hit!).
    const uint64_t ver_vs_1 = spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0});
    const uint64_t ver_ps_1 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    spy.reset_recording();
    render_camera_scene(&cam);
    expect_eq(detail::pass_draw_plan_builds_for_test(), builds_after_first,
              "lm forward: second draw reuses PassDrawPlan");
    expect_eq(spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0}), ver_vs_1,
              "lm forward: steady lightmap ST keeps VS CB version unchanged");
    expect_eq(spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0}), ver_ps_1,
              "lm forward: steady lightmap HDR keeps PS CB version unchanged");

    // Draw 3: Static-batched MeshRenderer (batch_count > 0) -> unity_LightmapST forced to (1,1,0,0), HDR Linear!
    mr.batch_count = 1;
    settings.active_color_space = 1;  // Linear -> RGBM decode (34.493242, 2.2)
    spy.reset_recording();
    render_camera_scene(&cam);
    {
        const auto& vs_cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Vertex), 0});
        expect(std::fabs(read_f32(vs_cb0, 0) - 1.0f) < 1e-6f && std::fabs(read_f32(vs_cb0, 4) - 1.0f) < 1e-6f &&
                   std::fabs(read_f32(vs_cb0, 8) - 0.0f) < 1e-6f && std::fabs(read_f32(vs_cb0, 12) - 0.0f) < 1e-6f,
               "lm forward: static batch forces unity_LightmapST to (1,1,0,0)");
        const auto& ps_cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(ps_cb0, 16) - 34.493242f) < 1e-4f && std::fabs(read_f32(ps_cb0, 20) - 2.2f) < 1e-6f,
               "lm forward: Linear RGBM decode (34.493242, 2.2)");
    }

    // Draw 4: Lightmapped Forward mesh + MPB override (_Color + shadowed unity_LightmapST) + realtime Point light!
    mr.batch_count = 0;
    PropertySheet lm_mpb;
    const float mpb_col[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    const float bogus_st[4] = {77.0f, 77.0f, 77.0f, 77.0f};
    lm_mpb.set_vector(p_col, mpb_col);
    lm_mpb.set_vector(p_lmst, bogus_st);  // must be shadowed by bind_lightmap!
    mr.edit_property_block() = lm_mpb;

    GameObject light_go;
    Transform light_tr;
    Light pt_light;
    light_go.add_component(&light_tr);
    light_go.add_component(&pt_light);
    pt_light.type = Light::Point;
    pt_light.range = 20.0f;
    pt_light.intensity = 1.0f;
    pt_light.culling_mask = ~0u;
    light_tr.local_position = {0.0f, 0.0f, 1.0f};

    spy.reset_recording();
    render_camera_scene(&cam);
    expect_eq(spy.draws.size(), size_t(2), "lm forward + point: emitted ForwardBase + ForwardAdd");
    expect(spy.draws[0].ps == ps_lm_dir_mask.get(), "lm forward + point: draw 0 is baked ForwardBase");
    expect(spy.draws[1].ps == ps_add.get(), "lm forward + point: draw 1 is ForwardAdd POINT");
    {
        const auto& vs_cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Vertex), 0});
        expect(std::fabs(read_f32(vs_cb0, 0) - 0.5f) < 1e-6f,
               "lm forward + mpb: baked unity_LightmapST shadows MPB unity_LightmapST");
        const auto& ps_cb0 = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(ps_cb0, 0) - 0.1f) < 1e-6f && std::fabs(read_f32(ps_cb0, 4) - 0.2f) < 1e-6f,
               "lm forward + mpb: ForwardBase received MPB _Color");
        const auto& add_cb0 = spy.draws[1].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(add_cb0, 0) - 0.1f) < 1e-6f && std::fabs(read_f32(add_cb0, 4) - 0.2f) < 1e-6f,
               "lm forward + mpb: ForwardAdd received MPB _Color");
    }

    // Draw 5: Variant mutation / program swap on ForwardLightmapCache invalidates cleanly.
    {
        auto ps_lm_dir_mask_v2 = std::make_shared<SlotProg>();
        ps_lm_dir_mask_v2->stage = gfx::Stage::Fragment;
        base.ps.variants[3].program = ps_lm_dir_mask_v2;
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 2 && spy.draws[0].ps == ps_lm_dir_mask_v2.get(),
               "lm forward: swapping ProgramVariant::program invalidates ForwardLightmapCache slot");

        // Clearing program to null skips ForwardBase without using stale pointer.
        base.ps.variants[3].program.reset();
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 1 && spy.draws[0].ps == ps_add.get(),
               "lm forward: nulling ProgramVariant::program cleanly skips ForwardBase");
        base.ps.variants[3].program = ps_lm_dir_mask;
    }

    rt.release();
    global_properties().erase(p_lmhdr);
    reset_lightmaps();
    settings.active_color_space = saved_cs;
}

void test_mpb_cb_version_cache_and_sintime(SpyDevice& spy) {
    const int32_t p_col = property_id("_Color");
    const int32_t p_sin = property_id("_SinTime");
    const int32_t p_cos = property_id("_CosTime");

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<SlotProg>();
    ps->stage = gfx::Stage::Fragment;

    const int32_t p_o2w = property_id("unity_ObjectToWorld");
    auto& pass = sh.data->subshaders[0].passes.emplace_back();
    pass.state.cull.value = 0.0f;
    auto& vv = pass.vs.variants.emplace_back();
    vv.program = vs;
    vv.cbs.push_back({-1, "", 0, 80, {{p_o2w, "unity_ObjectToWorld", 0, 4, 4}, {p_col, "_Color", 64, 0, 4}}});
    auto& pv = pass.ps.variants.emplace_back();
    pv.program = ps;
    pv.cbs.push_back({-1,
                      "",
                      0,
                      48,
                      {{p_col, "_Color", 0, 0, 4},
                       {p_sin, "_SinTime", 16, 0, 4},
                       {p_cos, "_CosTime", 32, 0, 4}}});

    Material mat;
    mat.shader = &sh;
    const float base_col[4] = {0.2f, 0.3f, 0.4f, 1.0f};
    mat.props.set_vector(p_col, base_col);
    Mesh mesh;
    init_mesh(mesh);

    const double saved_time = player::state.time;
    const double saved_load = player::state.level_load_time;
    player::state.level_load_time = 0.0;
    player::state.time = 2.5;

    // 1. Base draw establishes base PS CB version and evaluates _SinTime / _CosTime.
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect_eq(spy.draws.size(), size_t(1), "mpb cb cache: base draw ran");
    const uint64_t base_ver = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    expect(base_ver != 0, "mpb cb cache: base CB has non-zero version");
    {
        const auto& cb = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        const float t = 2.5f;
        expect(std::fabs(read_f32(cb, 16) - std::sin(t / 8.0f)) < 1e-6f &&
                   std::fabs(read_f32(cb, 28) - std::sin(t)) < 1e-6f &&
                   std::fabs(read_f32(cb, 32) - std::cos(t / 8.0f)) < 1e-6f &&
                   std::fabs(read_f32(cb, 44) - std::cos(t)) < 1e-6f,
               "sintime/costime: cached values match std::sin / std::cos at t=2.5");
    }

    // 2. MPB overriding _Color to the exact same value as material reuses base_ver directly!
    PropertySheet mpb_same;
    mpb_same.set_vector(p_col, base_col);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_same);
    expect_eq(spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0}), base_ver,
              "mpb cb cache: no-op override matching material value reuses base CB version");

    // 3. Alternating MPB A -> B -> A reuses cached non-zero CB versions on repeat!
    PropertySheet mpb_a, mpb_b;
    const float col_a[4] = {0.9f, 0.1f, 0.2f, 1.0f};
    const float col_b[4] = {0.1f, 0.8f, 0.7f, 1.0f};
    mpb_a.set_vector(p_col, col_a);
    mpb_b.set_vector(p_col, col_b);

    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_a);
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_b);
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_a);
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_b);
    expect_eq(spy.draws.size(), size_t(4), "mpb cb cache: 4 alternating draws emitted");
    const uint64_t ver_a0 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    const uint64_t ver_b0 = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 0});
    const uint64_t ver_a1 = spy.draws[2].cb_versions.at({int(gfx::Stage::Fragment), 0});
    const uint64_t ver_b1 = spy.draws[3].cb_versions.at({int(gfx::Stage::Fragment), 0});
    expect(ver_a0 != 0 && ver_b0 != 0 && ver_a0 != ver_b0 && ver_a0 != base_ver,
           "mpb cb cache: distinct MPBs receive distinct non-zero CB versions");
    expect(ver_a1 == ver_a0 && ver_b1 == ver_b0,
           "mpb cb cache: A -> B -> A -> B hits cached versions without re-versioning");

    // 4. Reusing the exact same PropertySheet address with a new value gets a fresh version & updated bytes!
    const float col_c[4] = {0.4f, 0.5f, 0.6f, 0.7f};
    mpb_a.set_vector(p_col, col_c);
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_a);
    const uint64_t ver_c = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    expect(ver_c != 0 && ver_c != ver_a0 &&
               std::fabs(read_f32(spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0}), 0) - 0.4f) < 1e-6f,
           "mpb cb cache: mutated PropertySheet at same address receives fresh version and new bytes");

    // 5. Advancing shader_time() updates _SinTime / _CosTime immediately and invalidates cached MPB bytes.
    player::state.time = 6.0;
    spy.reset_recording();
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_b);
    const uint64_t ver_b_t6 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    expect(ver_b_t6 != 0 && ver_b_t6 != ver_b0, "mpb cb cache: time change produces fresh version for MPB draw");
    {
        const auto& cb = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        const float t = 6.0f;
        expect(std::fabs(read_f32(cb, 16) - std::sin(t / 8.0f)) < 1e-6f &&
                   std::fabs(read_f32(cb, 28) - std::sin(t)) < 1e-6f &&
                   std::fabs(read_f32(cb, 32) - std::cos(t / 8.0f)) < 1e-6f &&
                   std::fabs(read_f32(cb, 44) - std::cos(t)) < 1e-6f,
               "sintime/costime: advancing time immediately updates cached _SinTime / _CosTime");
    }

    // 6. Per-draw VS matrix CB bypasses OvrCache when !world_is_identity (avoids thrash), while
    //    PS CB still hits OvrCache and world_is_identity batched draws still cache VS CB.
    {
        spy.reset_recording();
        submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_b);
        submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, &mpb_b);
        const uint64_t vs_id0 = spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0});
        const uint64_t vs_id1 = spy.draws[1].cb_versions.at({int(gfx::Stage::Vertex), 0});
        expect(vs_id0 != 0 && vs_id0 == vs_id1,
               "mpb cb cache: world_is_identity VS CB caches and reuses non-zero version");

        spy.reset_recording();
        Matrix4 moved = Matrix4::identity();
        moved.m[12] = 3.0f;
        submit_mesh_draw(&mesh, 0, moved, &mat, &mpb_b);
        expect_eq(spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0}), uint64_t(0),
                  "mpb cb cache: non-identity per-draw VS matrix CB bypasses OvrCache (version 0)");
        expect_eq(spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0}), ver_b_t6,
                  "mpb cb cache: fragment CB still hits OvrCache during non-identity draw");
    }

    player::state.time = saved_time;
    player::state.level_load_time = saved_load;
}

// 6. ActiveRendererTable excludes disabled (!enabled) and force_rendering_off renderers across
//    MeshRenderer, SpriteRenderer, and SkinnedMeshRenderer via C++ setters, icalls, animation,
//    attach/copy, and GameObject activity toggles.
void test_active_renderer_table_enabled_and_force_off() {
    auto contains_r = [](detail::ActiveRendererTable& tbl, uint32_t mask, const Renderer* target) {
        std::vector<Renderer*> out;
        tbl.collect_in_mask(mask, out);
        return std::find(out.begin(), out.end(), target) != out.end();
    };

    // Isolate onto a dedicated layer so unrelated test objects cannot pollute empty_in_mask checks.
    constexpr int kTestLayer = 27;
    constexpr uint32_t kTestMask = 1u << kTestLayer;

    auto* go_mr = new GameObject();
    go_mr->layer = kTestLayer;
    auto* tf_mr = new Transform();
    go_mr->add_component(tf_mr);
    auto* mr = new MeshRenderer();
    go_mr->add_component(mr);

    auto* go_sr = new GameObject();
    go_sr->layer = kTestLayer;
    auto* tf_sr = new Transform();
    go_sr->add_component(tf_sr);
    auto* sr = new SpriteRenderer();
    go_sr->add_component(sr);

    auto* go_skin = new GameObject();
    go_skin->layer = kTestLayer;
    auto* tf_skin = new Transform();
    go_skin->add_component(tf_skin);
    auto* skin = new SkinnedMeshRenderer();
    go_skin->add_component(skin);

    expect(contains_r(detail::g_active_meshes, kTestMask, mr),
           "active table: enabled MeshRenderer is listed");
    expect(contains_r(detail::g_active_meshes, kTestMask, skin),
           "active table: enabled SkinnedMeshRenderer is listed");
    expect(contains_r(detail::g_active_sprites, kTestMask, sr),
           "active table: enabled SpriteRenderer is listed");

    // ShadowsOnly (shadow_casting_mode == 3) with enabled && !force_rendering_off stays listed.
    mr->shadow_casting_mode = 3;
    expect(contains_r(detail::g_active_meshes, kTestMask, mr),
           "active table: ShadowsOnly MeshRenderer remains listed while enabled");

    // set_renderer_enabled(false) excludes all three; empty_in_mask turns true on layer 27.
    set_renderer_enabled(mr, false);
    set_renderer_enabled(skin, false);
    set_renderer_enabled(sr, false);
    expect(!contains_r(detail::g_active_meshes, kTestMask, mr) &&
               !contains_r(detail::g_active_meshes, kTestMask, skin) &&
               detail::g_active_meshes.empty_in_mask(kTestMask),
           "active table: disabled MeshRenderer and SkinnedMeshRenderer are excluded");
    expect(!contains_r(detail::g_active_sprites, kTestMask, sr) &&
               detail::g_active_sprites.empty_in_mask(kTestMask),
           "active table: disabled SpriteRenderer is excluded");

    // GameObject deactivate + reactivate while renderer is disabled must NOT re-insert it.
    go_mr->set_active_self(false);
    go_mr->set_active_self(true);
    expect(!contains_r(detail::g_active_meshes, kTestMask, mr),
           "active table: reactivating GameObject keeps disabled MeshRenderer excluded");

    // Re-enabling while GameObject is inactive keeps it excluded until GameObject activates.
    go_sr->set_active_self(false);
    set_renderer_enabled(sr, true);
    expect(!contains_r(detail::g_active_sprites, kTestMask, sr),
           "active table: enabling SpriteRenderer on inactive GameObject keeps it excluded");
    go_sr->set_active_self(true);
    expect(contains_r(detail::g_active_sprites, kTestMask, sr),
           "active table: activating GameObject re-inserts enabled SpriteRenderer");

    // Re-enable mr and skin via C++ setter.
    set_renderer_enabled(mr, true);
    set_renderer_enabled(skin, true);
    expect(contains_r(detail::g_active_meshes, kTestMask, mr) &&
               contains_r(detail::g_active_meshes, kTestMask, skin),
           "active table: re-enabling MeshRenderer and SkinnedMeshRenderer re-inserts them");

    // force_rendering_off via icall path (UnityEngine.Renderer::set_forceRenderingOff_Injected) and
    // enabled via icall path (UnityEngine.Renderer::set_enabled_Injected).
    using SetBoolIcall = void (*)(intptr_t, bool);
    auto set_enabled_icall = reinterpret_cast<SetBoolIcall>(
        icalls::registered_for_test("UnityEngine.Renderer::set_enabled_Injected(System.IntPtr,System.Boolean)"));
    auto set_force_off_icall = reinterpret_cast<SetBoolIcall>(icalls::registered_for_test(
        "UnityEngine.Renderer::set_forceRenderingOff_Injected(System.IntPtr,System.Boolean)"));
    expect(set_enabled_icall != nullptr && set_force_off_icall != nullptr,
           "active table: Renderer enabled and forceRenderingOff icalls registered");
    if (set_enabled_icall && set_force_off_icall) {
        set_force_off_icall(reinterpret_cast<intptr_t>(mr), true);
        set_force_off_icall(reinterpret_cast<intptr_t>(sr), true);
        set_force_off_icall(reinterpret_cast<intptr_t>(skin), true);
        expect(!contains_r(detail::g_active_meshes, kTestMask, mr) &&
                   !contains_r(detail::g_active_meshes, kTestMask, skin) &&
                   !contains_r(detail::g_active_sprites, kTestMask, sr),
               "active table: forceRenderingOff=true icall excludes all renderers");

        set_force_off_icall(reinterpret_cast<intptr_t>(mr), false);
        set_force_off_icall(reinterpret_cast<intptr_t>(sr), false);
        set_force_off_icall(reinterpret_cast<intptr_t>(skin), false);
        expect(contains_r(detail::g_active_meshes, kTestMask, mr) &&
                   contains_r(detail::g_active_meshes, kTestMask, skin) &&
                   contains_r(detail::g_active_sprites, kTestMask, sr),
               "active table: forceRenderingOff=false icall re-includes all renderers");

        set_enabled_icall(reinterpret_cast<intptr_t>(mr), false);
        expect(!contains_r(detail::g_active_meshes, kTestMask, mr),
               "active table: set_enabled_Injected(false) excludes MeshRenderer");
        set_enabled_icall(reinterpret_cast<intptr_t>(mr), true);
        expect(contains_r(detail::g_active_meshes, kTestMask, mr),
               "active table: set_enabled_Injected(true) re-includes MeshRenderer");
    }

    // AnimationClip::sample_animation driving m_Enabled (Kind::RendererEnabled -> set_renderer_enabled).
    {
        AnimationClip clip;
        clip.legacy = true;
        NativeAnimationCurve curve;
        curve.keys = {{0.0f, 0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f, 0.0f}};
        clip.length = 1.0f;
        expect(clip.set_curve("", int32_t(ClassID::SpriteRenderer), nullptr, "m_Enabled", &curve),
               "active table: AnimationClip m_Enabled curve created");
        clip.sample_animation(go_sr, 0.0f, 8);
        expect(!sr->enabled && !contains_r(detail::g_active_sprites, kTestMask, sr),
               "active table: animation sampling m_Enabled=0 removes SpriteRenderer from active table");
        clip.sample_animation(go_sr, 1.0f, 8);
        expect(sr->enabled && contains_r(detail::g_active_sprites, kTestMask, sr),
               "active table: animation sampling m_Enabled=1 re-inserts SpriteRenderer into active table");
    }

    // Attaching an already-disabled renderer or copy_renderer_fields from a disabled/force_off source.
    {
        auto* go_pre = new GameObject();
        go_pre->layer = kTestLayer;
        auto* tf_pre = new Transform();
        go_pre->add_component(tf_pre);
        auto* mr_pre = new MeshRenderer();
        mr_pre->enabled = false;
        go_pre->add_component(mr_pre);
        expect(!contains_r(detail::g_active_meshes, kTestMask, mr_pre),
               "active table: attaching pre-disabled MeshRenderer keeps it excluded");

        auto* go_copy = new GameObject();
        go_copy->layer = kTestLayer;
        auto* tf_copy = new Transform();
        go_copy->add_component(tf_copy);
        auto* mr_copy = new MeshRenderer();
        go_copy->add_component(mr_copy);
        expect(contains_r(detail::g_active_meshes, kTestMask, mr_copy),
               "active table: fresh attached MeshRenderer starts listed");
        copy_renderer_fields(mr_pre, mr_copy);
        expect(!contains_r(detail::g_active_meshes, kTestMask, mr_copy),
               "active table: copy_renderer_fields syncs attached destination when disabled");

        for (Object* o : std::initializer_list<Object*>{mr_pre, tf_pre, go_pre, mr_copy, tf_copy, go_copy})
            retire_object(o);
    }

    for (Object* o : std::initializer_list<Object*>{mr, tf_mr, go_mr, sr, tf_sr, go_sr, skin, tf_skin, go_skin})
        retire_object(o);
    flush_graveyard();
}

// 7. TransformWorldCache per-Transform local_ver fast path, parent propagation, chain_unchanged_since_cull,
//    and destroy/recreate pointer-reuse (ABA) safety in both inline-slot and fallback-slot modes.
void test_transform_world_cache_local_ver_and_aba() {
    auto near_f = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };

    for (bool inline_slots : {true, false}) {
        detail::TransformWorldCache tc(inline_slots);
        auto* parent = new Transform();
        auto* child = new Transform();
        auto* unrelated = new Transform();
        parent->set_local_position({2.0f, 3.0f, 4.0f});
        child->set_parent(parent, false);
        child->set_local_position({1.0f, 0.0f, 0.0f});

        // Pass 1: initial population.
        tc.begin_pass(true, 1);
        const uint32_t pslot1 = tc.resolve_idx(parent);
        const uint32_t cslot1 = tc.resolve_idx(child);
        const uint32_t pver1 = tc.world_ver_at(pslot1);
        const uint32_t cver1 = tc.world_ver_at(cslot1);
        const Matrix4 cw1 = tc.world_at(cslot1);
        expect(near_f(cw1.m[12], 3.0f) && near_f(cw1.m[13], 3.0f) && near_f(cw1.m[14], 4.0f),
               "tcache local_ver: initial child world position matches parent + child");
        expect(tc.hot[cslot1].local_ver == child->transform_version &&
                   tc.hot[pslot1].local_ver == parent->transform_version,
               "tcache local_ver: HotEntry records Transform::transform_version");
        expect(tc.chain_unchanged_since_cull(child),
               "tcache local_ver: chain_unchanged_since_cull true right after resolve");

        // Pass 2: unrelated transform moves (bumping global transform_change_generation and pass_stamp);
        // static parent & child must hit the local_ver fast path and keep identical world_ver.
        unrelated->set_local_position({99.0f, 0.0f, 0.0f});
        tc.begin_pass(true, 2);
        const uint32_t cslot2 = tc.resolve_idx(child);
        expect_eq(cslot2, cslot1, "tcache local_ver: static child keeps same slot");
        expect_eq(tc.world_ver_at(cslot2), cver1, "tcache local_ver: static child skips recompute and keeps world_ver");
        expect_eq(tc.world_ver_at(tc.lookup_slot(parent)), pver1,
                  "tcache local_ver: static parent skips recompute and keeps world_ver");
        expect(tc.chain_unchanged_since_cull(child),
               "tcache local_ver: chain_unchanged_since_cull stays true on static hit");

        // Mutating child local TRS immediately invalidates chain_unchanged_since_cull and updates world matrix.
        child->set_local_position({5.0f, 1.0f, 0.0f});
        expect(!tc.chain_unchanged_since_cull(child),
               "tcache local_ver: child local move invalidates chain_unchanged_since_cull");
        tc.begin_pass(true, 3);
        const uint32_t cslot3 = tc.resolve_idx(child);
        const uint32_t cver3 = tc.world_ver_at(cslot3);
        const Matrix4 cw3 = tc.world_at(cslot3);
        expect(cver3 != cver1 && near_f(cw3.m[12], 7.0f) && near_f(cw3.m[13], 4.0f) && near_f(cw3.m[14], 4.0f),
               "tcache local_ver: child local move updates world matrix and bumps world_ver");

        // Mutating child local_scale + mark_transform_changed updates world matrix.
        child->local_scale = {2.0f, 3.0f, 4.0f};
        child->mark_transform_changed();
        tc.begin_pass(true, 4);
        const uint32_t cslot4 = tc.resolve_idx(child);
        expect(tc.world_ver_at(cslot4) != cver3 && near_f(tc.world_at(cslot4).m[0], 2.0f) &&
                   near_f(tc.world_at(cslot4).m[5], 3.0f),
               "tcache local_ver: child local scale change updates world matrix");

        // Mutating parent moves both parent and child even while child's local_ver is unchanged.
        const uint64_t child_lver_before = child->transform_version;
        const uint32_t cver4 = tc.world_ver_at(cslot4);
        parent->set_local_position({10.0f, 0.0f, 0.0f});
        expect(!tc.chain_unchanged_since_cull(child),
               "tcache local_ver: parent move invalidates child chain_unchanged_since_cull");
        tc.begin_pass(true, 5);
        const uint32_t cslot5 = tc.resolve_idx(child);
        const Matrix4 cw5 = tc.world_at(cslot5);
        expect_eq(child->transform_version, child_lver_before,
                  "tcache local_ver: parent move leaves child local transform_version unchanged");
        expect(tc.world_ver_at(cslot5) != cver4 && near_f(cw5.m[12], 15.0f) && near_f(cw5.m[13], 1.0f),
               "tcache local_ver: parent move propagates through parent_ver to child world matrix");

        // Destroy + recreate Transform at the EXACT same address via placement new so both inline-slot
        // and fallback_slots modes deterministically exercise ABA collision and sweep_stale() preservation.
        alignas(Transform) unsigned char aba_buf[sizeof(Transform)];
        auto* ephemeral = new (aba_buf) Transform();
        ephemeral->set_local_position({12.0f, -6.0f, 0.0f});
        tc.begin_pass(true, 6);
        const uint32_t eslot1 = tc.resolve_idx(ephemeral);
        const uint32_t ever1 = tc.world_ver_at(eslot1);
        const uint32_t ecreate1 = ephemeral->creation;
        const uintptr_t ephemeral_addr = reinterpret_cast<uintptr_t>(ephemeral);
        expect(near_f(tc.world_at(eslot1).m[12], 12.0f), "tcache ABA: initial ephemeral position cached");
        ephemeral->~Transform();

        // Construct replacement Transform at the exact freed address `aba_buf`.
        auto* replacement = new (aba_buf) Transform();
        replacement->set_local_position({-8.0f, 7.0f, 0.0f});
        tc.begin_pass(true, 7);
        const uint32_t rslot = tc.resolve_idx(replacement);
        const uint32_t rver = tc.world_ver_at(rslot);
        expect(reinterpret_cast<uintptr_t>(replacement) == ephemeral_addr && rslot != eslot1 &&
                   replacement->creation != ecreate1 && rver != ever1 &&
                   near_f(tc.world_at(rslot).m[12], -8.0f) && near_f(tc.world_at(rslot).m[13], 7.0f),
               "tcache ABA: same-address replacement allocates distinct slot and never collides with stale HotEntry");

        // Advance pass_stamp past the 256-pass stale threshold and refresh `replacement` BEFORE sweeping
        // so `eslot1` is stale while `rslot` (and fallback_slots[replacement] -> rslot) is live.
        // sweep_stale() must recycle `eslot1` WITHOUT erasing the live replacement mapping or slot!
        tc.pass_stamp += 300u;
        const uint32_t rslot_refreshed = tc.resolve_idx(replacement);
        expect_eq(rslot_refreshed, rslot, "tcache ABA: refreshing replacement before sweep keeps original slot");
        expect_eq(tc.world_ver_at(rslot_refreshed), rver,
                  "tcache ABA: refreshing unmoved replacement preserves world_ver");

        tc.sweep_stale();
        expect(tc.hot[eslot1].key == nullptr && tc.hot[eslot1].local_ver == 0 &&
                   std::find(tc.free_slots.begin(), tc.free_slots.end(), eslot1) != tc.free_slots.end(),
               "tcache ABA: sweep_stale recycles stale same-address old slot and zeroes local_ver");
        expect_eq(tc.lookup_slot(replacement), rslot,
                  "tcache ABA: sweep_stale preserves live same-address replacement slot mapping");
        expect_eq(tc.world_ver_at(rslot), rver,
                  "tcache ABA: sweep_stale preserves live same-address replacement world_ver");

        // Subsequent resolve after sweep reuses the preserved slot and world_ver with exact matrix.
        tc.begin_pass(true, 8);
        const uint32_t rslot2 = tc.resolve_idx(replacement);
        expect_eq(rslot2, rslot, "tcache ABA: resolve after sweep_stale reuses preserved replacement slot");
        expect_eq(tc.world_ver_at(rslot2), rver,
                  "tcache ABA: resolve after sweep_stale keeps replacement world_ver without recompute");
        expect(near_f(tc.world_at(rslot2).m[12], -8.0f) && near_f(tc.world_at(rslot2).m[13], 7.0f),
               "tcache ABA: preserved replacement slot retains accurate matrix");

        replacement->~Transform();
        for (Object* o : std::initializer_list<Object*>{child, parent, unrelated}) retire_object(o);
        flush_graveyard();
    }
}

void test_shared_world_hints() {
    using Cache = detail::TransformWorldCache;
    Transform root, parent, child, replacement;
    RectTransform rect;
    parent.set_parent(&root, false);
    child.set_parent(&parent, false);
    Cache shared(true), nested(false);
    shared.begin_pass(true, 1);
    const auto slot = shared.resolve_idx(&child);
    auto valid = [&] { return (child.world_cache_flags_ & Transform::kTcacheWorldValid) != 0; };
    expect(valid() && root.subtree_has_cached_world_pose() && parent.subtree_has_cached_world_pose(),
           "shared cache marks the whole dirty chain");
    child.ensure_world_basis();
    expect(valid() && shared.hot[slot].kind == Cache::HotEntry::WorldKind::Unknown &&
               shared.is_identity_at(slot) && !shared.neg_det_at(slot) && shared.invertible_at(slot),
           "classification is lazy and survives pose reads");
    root.set_local_position({2, 0, 0});
    expect(!valid(), "ancestor movement revokes shared world");
    nested.begin_pass(true, 1);
    expect(nested.world_of(&child).m[12] == 2 && !valid(), "nested resolve cannot republish a shared world");
    shared.begin_pass(true, 1);
    expect(shared.world_of(&child).m[12] == 2 && valid() && !shared.is_identity_at(slot),
           "second camera sees the updated world");
    parent.set_parent(&rect, false);
    expect(!valid(), "reparent revokes descendant validity");
    shared.begin_pass(true, 2);
    shared.resolve_idx(&child);
    expect(!valid() && !(rect.world_cache_flags_ & Transform::kTcacheWorldValid),
           "layout-dependent descendants never publish a world hint");
    parent.set_parent(&root, false);
    child.local_scale.x = -1;
    child.mark_transform_changed();
    shared.begin_pass(true, 3);
    expect(shared.invertible_at(shared.resolve_idx(&child)) && shared.neg_det_at(slot) && valid(),
           "skin root classification preserves mirrored winding after reparent");
    child.local_scale.x = 0;
    child.mark_transform_changed();
    shared.begin_pass(true, 3);
    expect(!shared.invertible_at(shared.resolve_idx(&child)) && !shared.neg_det_at(slot),
           "zero scale invalidates both invertibility and mirrored winding");
    const auto epoch = shared.tcache_epoch;
    shared.reset_all();
    expect(shared.tcache_epoch != epoch && shared.lookup_slot(&child) == Cache::kInvalid,
           "reset retires all shared hints without visiting keys");
    shared.begin_pass(true, 4);
    shared.resolve_idx(&replacement);
    expect(shared.world_of(&child).m[12] == 2, "reset and slot reuse preserve the correct world");
    shared.pass_stamp += 300;
    shared.sweep_stale();
    shared.resolve_idx(&replacement);
    expect(shared.lookup_slot(&child) == Cache::kInvalid && shared.world_of(&child).m[12] == 2,
           "stale sweep cannot alias the replacement slot");
    Cache second(true);
    root.set_local_position({5, 0, 0});
    second.begin_pass(true, 5);
    second.resolve_idx(&child);
    shared.begin_pass(true, 5);
    expect(shared.world_of(&child).m[12] == 5, "another inline cache cannot validate stale ancestors");

    parent.set_local_position({1.5f, -.5f, 0});
    parent.set_local_rotation({0, 0, .3007058f, .9537169f});
    parent.local_scale = {1.5f, -.75f, 1};
    parent.mark_transform_changed();
    child.set_local_position({.8f, .4f, 0});
    child.set_local_rotation({0, 0, -.1736482f, .9848077f});
    child.local_scale = {-1.2f, 1.3f, 1};
    child.mark_transform_changed();
    shared.begin_pass(true, 6);
    const auto reference = transform_local_matrix(&root) * transform_local_matrix(&parent) * transform_local_matrix(&child);
    const auto composed = shared.world_of(&child);
    expect(std::equal(reference.m, reference.m + 16, composed.m),
           "rotated mirrored hierarchy retains left-to-right matrix rounding");
}

void test_ordinary_mesh_cameras_and_depth() {
    using namespace radical::render::detail;
    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    shader.data->render_queue = 2000;
    auto& pass = shader.data->subshaders.emplace_back().passes.emplace_back();
    pass.tags["LightMode"] = "ShadowCaster";
    pass.vs.variants.emplace_back().program = std::make_shared<SlotProg>();
    pass.ps.variants.emplace_back().program = std::make_shared<SlotProg>();
    Material mat;
    mat.shader = &shader;
    Mesh mesh;
    init_mesh(mesh);
    mesh.center = {};
    mesh.extents = {.5f, .5f, .5f};
    GameObject go;
    go.layer = 26;
    Transform tf;
    MeshFilter mf;
    MeshRenderer mr;
    go.add_component(&tf);
    go.add_component(&mf);
    go.add_component(&mr);
    mf.shared_mesh = &mesh;
    mr.set_shared_material(0, &mat);
    GameObject camera_go;
    Transform eye;
    Camera first, second;
    camera_go.add_component(&eye);
    camera_go.add_component(&first);
    camera_go.add_component(&second);
    for (auto* cam : {&first, &second}) {
        cam->culling_mask = 1u << 26;
        cam->orthographic = true;
        cam->orthographic_size = 5;
        cam->aspect = 1;
    }
    auto visible = [&](Camera* cam) {
        bool found = false;
        const std::function<bool()> inspect = [&] {
            if (g_cull_visible_list)
                for (auto& d : *g_cull_visible_list) found |= d.obj == &mr;
            return false;
        };
        render_camera_scene_components(cam, 42, &inspect);
        return found;
    };
    tf.set_local_position({100, 0, 5});
    expect(!visible(&first), "ordinary mesh outside first frustum");
    const auto stamp = mr.cull_cache.validated_pass_stamp;
    expect(stamp && !visible(&second) && mr.cull_cache.validated_pass_stamp == stamp,
           "ordinary mesh shares validated AABB across cameras");
    second.orthographic_size = 150;
    expect(visible(&second), "same cached AABB is tested against each camera frustum");
    tf.set_local_position({0, 0, 5});
    expect(visible(&first) && mr.cull_cache.validated_pass_stamp != stamp,
           "same-frame movement invalidates the ordinary mesh cull stamp");

    mesh.center.x = 100;
    mesh.changed();
    expect(!visible(&first) && mr.cull_cache.mesh_is_dynamic, "mesh revision revokes a same-frame stamp");
    mesh.center.x = 0;
    mesh.changed();
    expect(visible(&first), "subsequent dynamic bounds changes bypass the shared stamp");

    TransformWorldCache tc(true);
    tc.begin_pass(true, 43);
    const uint32_t idx = tc.resolve_idx(&tf);
    std::vector<Drawable> list;
    std::vector<CameraDepthMesh> depth;
    g_cull_visible_cam = &first;
    g_cull_visible_tcache = &tc;
    g_cull_visible_list = &list;
    collect_camera_depth_meshes(&first, depth);
    expect(depth.empty(), "clean depth collector honors an empty visible list");
    collect_camera_depth_meshes(&second, depth);
    expect(depth.size() == 1, "different camera falls back to independent depth cull");
    list.push_back({Drawable::MeshR, false, &mr, idx});
    collect_camera_depth_meshes(&first, depth);
    expect(depth.size() == 1 && depth.front().world.m[12] == 0, "depth collector reads the visible slot");
    list.emplace_back(Drawable::MeshR, true, &mr, idx, 3000, true);
    collect_camera_depth_meshes(&first, depth);
    expect(depth.size() == 1, "a secondary material queue does not duplicate the visible depth mesh");
    tf.set_local_position({2, 0, 5});
    for (bool invalidate : {false, true}) {
        if (invalidate) tc.invalidate_checked_stamp();
        collect_camera_depth_meshes(&first, depth);
        expect(depth.size() == 1 && depth.front().world.m[12] == 2 && tc.world_at(idx).m[12] == 0,
               "OnPreRender depth re-query sees the move without overwriting the color slot");
    }
    g_cull_visible_cam = nullptr;
    g_cull_visible_tcache = nullptr;
    g_cull_visible_list = nullptr;

    // A camera snap in OnPreRender must leave its child geometry camera-relative.
    // Check the actual visible slots before depth, and restore the camera after drawing.
    tf.set_parent(&eye, false);
    mesh.set_submesh_count(2);
    Material overlay;
    overlay.shader = &shader;
    overlay.render_queue = 3000;
    mr.set_shared_material(1, &overlay);
    Sprite sprite;
    sprite.rect = {0, 0, 1, 1};
    sprite.pixels_per_unit = 1;
    sprite.build_fallback_quad();
    GameObject sprite_go;
    sprite_go.layer = go.layer;
    Transform sprite_tf;
    SpriteRenderer sr;
    sprite_go.add_component(&sprite_tf);
    sprite_tf.set_parent(&eye, false);
    sprite_tf.set_local_position({-2, 0, 5});
    sr.sprite = &sprite;
    sr.set_shared_material(0, &mat);
    sprite_go.add_component(&sr);
    GameObject fixed_go;
    fixed_go.layer = go.layer;
    Transform fixed_tf;
    SpriteRenderer fixed_sr;
    fixed_go.add_component(&fixed_tf);
    fixed_tf.set_local_position({1, 0, 5});
    fixed_sr.sprite = &sprite;
    fixed_sr.set_shared_material(0, &mat);
    fixed_go.add_component(&fixed_sr);

    CameraHooks hooks;
    hooks.pre_render = [&](Camera*) { eye.set_local_position({.125f, 0, 0}); };
    hooks.post_render = [&](Camera*) { eye.set_local_position({0, 0, 0}); };
    int matching_queues = 0, depth_entries = 0;
    bool sprite_ok = false, fixed_ok = false;
    hooks.image_effect_count = [&](Camera* c) {
        if (g_cull_visible_cam != c || !g_cull_visible_list || !g_cull_visible_tcache) return 0;
        collect_camera_depth_meshes(c, depth);
        for (const auto& d : *g_cull_visible_list) {
            const float x = g_cull_visible_tcache->mesh_world_at(d.world_idx).m[12];
            if (d.obj == &mr && d.primary_mesh()) ++depth_entries;
            if (d.obj == &mr && x == 2.125f && depth.size() == 1 && depth.front().world.m[12] == x)
                ++matching_queues;
            if (d.obj == &sr) sprite_ok = x == -1.875f;
            if (d.obj == &fixed_sr) fixed_ok = x == 1;
        }
        return 0;
    };
    render_frame({&first}, hooks, "prerender-camera-snap");
    expect(depth_entries == 1, "mixed material queues submit a single renderer to camera depth");
    expect(matching_queues == 2, "OnPreRender updates both child mesh queues to match camera depth");
    expect(fixed_ok, "OnPreRender camera movement leaves a world-space sprite in place");
    expect(sprite_ok, "OnPreRender camera movement updates a sprite sharing the camera parent");
    mr.set_shared_material(1, nullptr);
    sprite_tf.set_parent(nullptr, false);
    tf.set_parent(nullptr, false);
}

// 8. Mid-pass invalidate_checked_stamp() must not prevent TransformWorldCache::begin_pass() from
//    periodically running sweep_stale() and reclaiming stale slots.
void test_transform_world_cache_sweep_with_mid_pass_invalidation() {
    for (bool inline_slots : {true, false}) {
        for (int inv_per_frame : {1, 2}) {
            detail::TransformWorldCache tc(inline_slots);
            Transform churn;
            tc.begin_pass(true, 1);
            for (int j = 0; j < 4097; ++j) {
                Transform tmp;
                tc.resolve_idx(&tmp);
            }
            const size_t initial_slots = tc.hot.size();
            expect(initial_slots == 4097, "tcache sweep: initial pass populated 4097 slots");

            // Run 1024 frames (> 512) with 1 or 2 mid-pass invalidations per frame.
            // Previously `(pass_stamp & 255u) == 0u` was skipped indefinitely when 1 mid-pass
            // invalidation per frame kept begin_pass() landing on odd pass_stamp values.
            for (int f = 2; f <= 1025; ++f) {
                Transform tmp;
                tc.begin_pass(true, f);
                tc.resolve_idx(&tmp);
                for (int k = 0; k < inv_per_frame; ++k) {
                    churn.set_local_position({float(f * 4 + k), 0.0f, 0.0f});
                    tc.invalidate_checked_stamp();
                }
            }
            expect(!tc.free_slots.empty(),
                   "tcache sweep: stale slots are reclaimed despite per-frame mid-pass invalidation");
            expect(tc.hot.size() < initial_slots + 512u,
                   "tcache sweep: hot slot table stays bounded under per-frame mid-pass invalidation");
            if (!inline_slots) {
                expect(tc.fallback_slots.size() < 512u,
                       "tcache sweep: fallback_slots map shrinks as stale entries are reclaimed");
            }
        }
    }
}

void test_pass_draw_plan_noop_cb_version_suppression(SpyDevice& spy) {
    const int32_t p_o2w = property_id("unity_ObjectToWorld");
    const int32_t p_shar = property_id("unity_SHAr");
    const int32_t p_lpos = property_id("_WorldSpaceLightPos0");
    const int32_t p_lcol = property_id("_LightColor0");

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->keyword_names = {"DIRECTIONAL"};
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<SlotProg>();
    ps->stage = gfx::Stage::Fragment;

    auto& base = sh.data->subshaders[0].passes.emplace_back();
    base.tags["LightMode"] = "ForwardBase";
    base.state.cull.value = 0.0f;
    {
        auto& vv = base.vs.variants.emplace_back();
        vv.program = vs;
        vv.keywords = {0};
        vv.cbs.push_back({-1, "", 0, 80, {{p_o2w, "unity_ObjectToWorld", 0, 4, 4}, {p_shar, "unity_SHAr", 64, 0, 4}}});
        auto& pv = base.ps.variants.emplace_back();
        pv.program = ps;
        pv.keywords = {0};
        pv.cbs.push_back(
            {-1, "", 0, 32, {{p_lpos, "_WorldSpaceLightPos0", 0, 0, 4}, {p_lcol, "_LightColor0", 16, 0, 4}}});
    }

    Material mat;
    mat.shader = &sh;
    Mesh mesh;
    init_mesh(mesh);

    RenderTexture rt;
    rt.width = 64;
    rt.height = 64;
    rt.color_format = fmt::R8G8B8A8_UNorm;
    rt.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(rt.create(), "noop cb suppress: RT created");

    GameObject cam_go;
    Transform cam_tr;
    Camera cam;
    cam.target_texture = &rt;
    cam.rendering_path = 1;  // Forward
    cam.orthographic = true;
    cam.orthographic_size = 10.0f;
    cam.near_clip = -20.0f;
    cam.far_clip = 20.0f;
    cam_go.add_component(&cam_tr);
    cam_go.add_component(&cam);

    GameObject dir_go;
    Transform dir_tr;
    Light dir_light;
    dir_go.add_component(&dir_tr);
    dir_go.add_component(&dir_light);
    dir_light.type = Light::Directional;
    dir_light.color = {1.0f, 0.8f, 0.6f, 1.0f};
    dir_light.intensity = 1.0f;

    GameObject pt_go;
    Transform pt_tr;
    pt_tr.local_position = {0.0f, 0.0f, 2.0f};
    Light pt_light;
    pt_go.add_component(&pt_tr);
    pt_go.add_component(&pt_light);
    pt_light.type = Light::Point;
    pt_light.range = 10.0f;
    pt_light.color = {0.2f, 0.4f, 0.9f, 1.0f};
    pt_light.intensity = 2.0f;

    GameObject go_a, go_b;
    Transform tr_a, tr_b;
    tr_a.local_position = {-2.0f, 0.0f, 2.0f};
    tr_b.local_position = {3.0f, 0.0f, 2.0f};
    MeshFilter mf_a, mf_b;
    mf_a.shared_mesh = &mesh;
    mf_b.shared_mesh = &mesh;
    MeshRenderer mr_a, mr_b;
    mr_a.push_shared_material(&mat);
    mr_b.push_shared_material(&mat);
    go_a.add_component(&tr_a);
    go_a.add_component(&mf_a);
    go_a.add_component(&mr_a);
    go_b.add_component(&tr_b);
    go_b.add_component(&mf_b);
    go_b.add_component(&mr_b);

    const int32_t saved_plc = pixel_light_count();
    set_pixel_light_count(1);  // Directional = main pixel light; Point light folds into per-object SH.
    detail::set_dynamic_batching_3d_for_test(0);

    note_light_changed();
    spy.reset_recording();
    render_camera_scene(&cam);
    expect_eq(spy.draws.size(), size_t(2), "noop cb suppress: emitted 2 separate ForwardBase draws");
    if (spy.draws.size() == 2) {
        const uint64_t vs_v0 = spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0});
        const uint64_t vs_v1 = spy.draws[1].cb_versions.at({int(gfx::Stage::Vertex), 0});
        const uint64_t ps_v0 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
        const uint64_t ps_v1 = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 0});
        expect(vs_v0 != 0 && vs_v1 != 0 && vs_v0 != vs_v1,
               "noop cb suppress: distinct object world/SH changes VS CB version");
        expect(ps_v0 != 0 && ps_v0 == ps_v1,
               "noop cb suppress: unchanged main light keeps PS CB version identical across distinct SH blocks");

        // Now change the directional light color -> PS CB version MUST advance with the new bytes.
        dir_light.color = {0.25f, 0.5f, 0.75f, 1.0f};
        note_light_changed();
        spy.reset_recording();
            render_camera_scene(&cam);
        expect_eq(spy.draws.size(), size_t(2), "noop cb suppress: emitted 2 draws after light color change");
        if (spy.draws.size() == 2) {
            const uint64_t ps_v2 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
            const uint64_t ps_v3 = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 0});
            expect(ps_v2 != ps_v0 && ps_v2 == ps_v3,
                   "noop cb suppress: directional light color update bumps PS CB version once and reuses it");
            const auto& ps_cb = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
            expect(std::fabs(read_f32(ps_cb, 16) - 0.25f) < 1e-5f &&
                       std::fabs(read_f32(ps_cb, 20) - 0.5f) < 1e-5f &&
                       std::fabs(read_f32(ps_cb, 24) - 0.75f) < 1e-5f,
                   "noop cb suppress: updated PS CB bytes carry new _LightColor0");
        }
    }

    detail::set_dynamic_batching_3d_for_test(-1);
    set_pixel_light_count(saved_plc);
    note_light_changed();
}

void test_cross_material_cb_version_interning_and_tex_cache(SpyDevice& spy) {
    const int32_t p_o2w = property_id("unity_ObjectToWorld");
    const int32_t p_col = property_id("_Color");
    const int32_t p_proj = property_id("_ProjectionParams");
    const int32_t p_scr = property_id("_ScreenParams");
    const int32_t p_tex = property_id("_MainTex");
    const int32_t p_bump = property_id("_BumpMap");

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    sh.data->keyword_names = {"DIRECTIONAL"};
    sh.data->subshaders.resize(1);
    auto vs = std::make_shared<SlotProg>();
    vs->stage = gfx::Stage::Vertex;
    auto ps = std::make_shared<SlotProg>();
    ps->stage = gfx::Stage::Fragment;

    auto& base = sh.data->subshaders[0].passes.emplace_back();
    base.tags["LightMode"] = "ForwardBase";
    base.state.cull.value = 0.0f;
    {
        auto& vv = base.vs.variants.emplace_back();
        vv.program = vs;
        vv.keywords = {0};
        vv.cbs.push_back({-1, "", 0, 64, {{p_o2w, "unity_ObjectToWorld", 0, 4, 4}}});
        auto& pv = base.ps.variants.emplace_back();
        pv.program = ps;
        pv.keywords = {0};
        pv.cbs.push_back({-1, "", 0, 16, {{p_col, "_Color", 0, 0, 4}}});
        pv.cbs.push_back(
            {-1, "", 1, 32, {{p_proj, "_ProjectionParams", 0, 0, 4}, {p_scr, "_ScreenParams", 16, 0, 4}}});
        pv.textures.push_back({p_tex, "_MainTex", 0, 0});
        pv.textures.push_back({p_bump, "_BumpMap", 1, 1});
    }

    auto* t2d = new Texture2D();
    t2d->width = 4;
    t2d->height = 4;
    t2d->filter = 0;  // Point
    t2d->pixels.assign(4 * 4 * 4, 255);
    t2d->apply(false, false);

    Material mat_a, mat_b;
    mat_a.shader = &sh;
    mat_b.shader = &sh;
    const float col_a[4] = {1.0f, 0.1f, 0.2f, 1.0f};
    const float col_b[4] = {0.1f, 0.2f, 1.0f, 1.0f};
    mat_a.props.set_vector(p_col, col_a);
    mat_b.props.set_vector(p_col, col_b);
    mat_a.props.set_texture(p_tex, t2d);
    mat_b.props.set_texture(p_tex, t2d);

    Mesh mesh;
    init_mesh(mesh);

    RenderTexture rt;
    rt.width = 64;
    rt.height = 64;
    rt.color_format = fmt::R8G8B8A8_UNorm;
    rt.depth_format = fmt::D24_UNorm_S8_UInt;
    expect(rt.create(), "shared cb intern: RT created");

    GameObject cam_go;
    Transform cam_tr;
    Camera cam;
    cam.target_texture = &rt;
    cam.rendering_path = 1;
    cam.orthographic = true;
    cam.orthographic_size = 10.0f;
    cam.near_clip = -20.0f;
    cam.far_clip = 20.0f;
    cam_go.add_component(&cam_tr);
    cam_go.add_component(&cam);

    GameObject dir_go;
    Transform dir_tr;
    Light dir_light;
    dir_go.add_component(&dir_tr);
    dir_go.add_component(&dir_light);
    dir_light.type = Light::Directional;
    dir_light.color = {0.9f, 0.7f, 0.5f, 1.0f};
    dir_light.intensity = 1.0f;

    GameObject go_a, go_b;
    Transform tr_a, tr_b;
    tr_a.local_position = {-2.0f, 0.0f, 2.0f};
    tr_b.local_position = {2.0f, 0.0f, 2.0f};
    MeshFilter mf_a, mf_b;
    mf_a.shared_mesh = &mesh;
    mf_b.shared_mesh = &mesh;
    MeshRenderer mr_a, mr_b;
    mr_a.push_shared_material(&mat_a);
    mr_b.push_shared_material(&mat_b);
    go_a.add_component(&tr_a);
    go_a.add_component(&mf_a);
    go_a.add_component(&mr_a);
    go_b.add_component(&tr_b);
    go_b.add_component(&mf_b);
    go_b.add_component(&mr_b);

    detail::set_dynamic_batching_3d_for_test(0);
    note_light_changed();
    spy.reset_recording();
    render_camera_scene(&cam);
    expect_eq(spy.draws.size(), size_t(2), "shared cb intern: emitted 2 draws for distinct materials");
    if (spy.draws.size() == 2) {
        const uint64_t ps0_a = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
        const uint64_t ps0_b = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 0});
        const uint64_t ps1_a = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 1});
        const uint64_t ps1_b = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 1});
        expect(ps0_a != 0 && ps0_b != 0 && ps0_a != ps0_b,
               "shared cb intern: distinct _Color CBs receive distinct versions");
        expect(ps1_a != 0 && ps1_b != 0,
               "batch cb bind: multi-CB fragment slots receive non-zero versions via set_constants_borrowed_batch");

        // Mutate camera clip plane -> both materials must advance their PS CB 1 versions with updated bytes.
        cam.far_clip = 50.0f;
        spy.reset_recording();
        render_camera_scene(&cam);
        expect_eq(spy.draws.size(), size_t(2), "batch cb bind: emitted 2 draws after camera clip update");
        if (spy.draws.size() == 2) {
            const uint64_t ps1_a2 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 1});
            const uint64_t ps1_b2 = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 1});
            expect(ps1_a2 != ps1_a && ps1_b2 != ps1_b,
                   "batch cb bind: updated camera CB advances both materials' PS CB 1 versions");
            expect(std::fabs(read_f32(spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 1}), 8) - 50.0f) < 1e-4f,
                   "batch cb bind: updated _ProjectionParams.z carries far=50");
        }

        // Unrelated texture_state_generation() bump preserves Texture2D & null DefaultOnly bindings,
        // and sampler mutation refreshes sampler on the next draw.
        gfx::Texture* orig_gpu = t2d->tex.get();
        bump_texture_state_generation();
        spy.reset_recording();
        render_camera_scene(&cam);
        expect_eq(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}), orig_gpu,
                  "tex cache: Texture2D survives unrelated texture_state_generation bump");
        expect(spy.draws[0].samplers.at({int(gfx::Stage::Fragment), 0}).filter == gfx::Filter::Point,
               "tex cache: Texture2D keeps Point sampler after unrelated tex_gen bump");

        t2d->filter = 1;  // Bilinear
        bump_texture_state_generation();
        spy.reset_recording();
        render_camera_scene(&cam);
        expect_eq(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}), orig_gpu,
                  "tex cache: Texture2D GPU pointer preserved after sampler change");
        expect(spy.draws[0].samplers.at({int(gfx::Stage::Fragment), 0}).filter == gfx::Filter::Bilinear,
               "tex cache: Texture2D refreshes sampler to Bilinear after filter change + tex_gen bump");

        // Retiring the Texture2D invalidates the cached texture cleanly on next draw.
        retire_object(t2d);
        flush_graveyard();
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}) != orig_gpu,
               "tex cache: retired Texture2D falls back to default texture cleanly");
    } else {
        retire_object(t2d);
        flush_graveyard();
    }

    detail::set_dynamic_batching_3d_for_test(-1);
    note_light_changed();
}

void test_gl_multitexcoord(SpyDevice& spy) {
    using MultiTexCoord = void (*)(int32_t, float, float, float);
    auto multi = reinterpret_cast<MultiTexCoord>(
        icalls::registered_for_test("UnityEngine.GL::MultiTexCoord3(System.Int32,System.Single,System.Single,System.Single)"));
    expect(multi != nullptr, "GL.MultiTexCoord3 binding");
    if (!multi) return;

    Shader sh;
    sh.data = std::make_shared<ShaderData>();
    sh.data->ok = true;
    auto& pass = sh.data->subshaders.emplace_back().passes.emplace_back();
    pass.vs.variants.emplace_back().program = spy.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
    pass.ps.variants.emplace_back().program = spy.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
    Material mat;
    mat.shader = &sh;
    expect(set_pass(&mat, 0), "GL test pass");
    int seen = 0;
    spy.inspect = [&](const gfx::DrawCall& c) {
        expect(c.index_count == 6, "GL quad emitted as two triangles");
        if (c.index_count != 6) return;
        for (int i = 0; i < c.attrib_count; ++i) {
            const auto& attr = c.attribs[i];
            if (attr.semantic != gfx::Semantic::TexCoord || attr.index > 7) continue;
            seen |= 1 << attr.index;
            const auto& stream = c.streams[attr.stream];
            const auto& bytes = static_cast<TestBuffer*>(stream.buffer)->data;
            int v = 0;
            for (int corner : {0, 1, 2, 0, 2, 3}) {
                float uv[3];
                const auto offset = stream.offset + v++ * stream.stride + attr.offset;
                if (offset + sizeof(uv) > bytes.size()) {
                    expect(false, "GL UV stream in bounds");
                    return;
                }
                std::memcpy(uv, bytes.data() + offset, sizeof(uv));
                const float x = attr.index == 0 ? float(corner) : attr.index == 1 ? 10.0f + corner : 20.0f;
                expect(uv[0] == x && uv[1] == x + 1 && uv[2] == x + 2, "GL latches each UV at Vertex");
            }
        }
    };
    gl_begin(7);
    gl_texcoord(20, 21, 22);
    for (int i = 0; i < 4; ++i) {
        multi(0, float(i), i + 1.0f, i + 2.0f);
        multi(1, i + 10.0f, i + 11.0f, i + 12.0f);
        multi(-1, 99, 99, 99);
        multi(8, 99, 99, 99);
        gl_vertex(float(i & 1), float(i >> 1), 0);
    }
    gl_end();
    spy.inspect = {};
    expect(seen == 255, "GL.TexCoord initializes all eight coordinates");
    gl_texcoord(0, 0, 0);
    set_pass(nullptr, 0);
}


void test_cull_nested_camera_and_scoped_graveyard_epoch() {
    using namespace radical::render::detail;
    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    shader.data->render_queue = 2000;
    auto& pass = shader.data->subshaders.emplace_back().passes.emplace_back();
    pass.tags["LightMode"] = "ForwardBase";
    pass.vs.variants.emplace_back().program = std::make_shared<SlotProg>();
    pass.ps.variants.emplace_back().program = std::make_shared<SlotProg>();
    Material mat;
    mat.shader = &shader;

    auto* mesh = new Mesh();
    init_mesh(*mesh);
    mesh->center = {};
    mesh->extents = {0.5f, 0.5f, 0.5f};

    auto* sp = new Sprite();
    sp->bounds_center = {};
    sp->bounds_extents = {0.5f, 0.5f, 0.1f};

    GameObject go;
    go.layer = 27;
    Transform tf;
    MeshFilter mf;
    MeshRenderer mr;
    go.add_component(&tf);
    go.add_component(&mf);
    go.add_component(&mr);
    mf.shared_mesh = mesh;
    mr.set_shared_material(0, &mat);
    tf.set_local_position({0.0f, 0.0f, 5.0f});

    GameObject sp_go;
    sp_go.layer = 27;
    Transform sp_tf;
    SpriteRenderer sr;
    sp_go.add_component(&sp_tf);
    sp_go.add_component(&sr);
    sr.sprite = sp;
    sr.set_shared_material(0, &mat);
    sp_tf.set_local_position({1.0f, 0.0f, 5.0f});

    GameObject cam_go;
    Transform cam_tf;
    Camera outer_cam, mirror_cam;
    cam_go.add_component(&cam_tf);
    cam_go.add_component(&outer_cam);
    cam_go.add_component(&mirror_cam);
    for (Camera* c : {&outer_cam, &mirror_cam}) {
        c->culling_mask = 1u << 27;
        c->orthographic = true;
        c->orthographic_size = 10.0f;
        c->aspect = 1.0f;
    }

    // 1. Prime CullCaches via outer camera on frame stamp 100.
    bool outer_saw_both = false;
    const std::function<bool()> prime_cb = [&] {
        bool saw_mr = false, saw_sr = false;
        if (g_cull_visible_list) {
            for (const auto& d : *g_cull_visible_list) {
                saw_mr |= (d.obj == &mr);
                saw_sr |= (d.obj == &sr);
            }
        }
        outer_saw_both = saw_mr && saw_sr;
        return false;
    };
    render_camera_scene_components(&outer_cam, 100, &prime_cb);
    expect(outer_saw_both, "cull59: outer camera primes mesh + sprite CullCaches");
    const uint64_t stamp0 = mr.cull_cache.validated_pass_stamp;
    const uint32_t mver0 = mr.cull_cache.world_ver;
    const uint64_t sp_stamp0 = sr.cull_cache.validated_pass_stamp;
    const uint32_t sp_ver0 = sr.cull_cache.world_ver;
    const uint64_t gy0 = cull_graveyard_epoch();
    const uint64_t ggy0 = graveyard_flush_epoch();
    expect(stamp0 != 0 && sp_stamp0 != 0, "cull59: initial validated_pass_stamp non-zero");

    // 2. Retiring unrelated objects (RenderTexture, Material) bumps global graveyard_flush_epoch
    //    but MUST NOT bump cull_graveyard_epoch(), keeping CullCaches warm.
    auto* temp_rt = new RenderTexture();
    auto* temp_mat = new Material();
    retire_object(temp_rt);
    retire_object(temp_mat);
    flush_graveyard();
    expect(graveyard_flush_epoch() > ggy0, "cull59: global graveyard_flush_epoch bumped for RenderTexture/Material");
    expect(cull_graveyard_epoch() == gy0, "cull59: cull_graveyard_epoch unchanged for unrelated RenderTexture/Material");
    expect(mr.cull_cache.graveyard_epoch == cull_graveyard_epoch() &&
               sr.cull_cache.graveyard_epoch == cull_graveyard_epoch(),
           "cull59: mesh & sprite CullCaches stay on fast_epoch after RenderTexture/Material flush");

    // 3. Nested camera (MirrorCamera pattern) shares shared_tcache without zeroing validated_pass_stamp
    //    or clobbering world_ver when no Transform moved.
    bool nested_saw_both = false;
    bool nested_kept_stamps = false;
    const std::function<bool()> nested_same_cb = [&] {
        const std::function<bool()> mirror_inspect = [&] {
            bool saw_mr = false, saw_sr = false;
            if (g_cull_visible_list) {
                for (const auto& d : *g_cull_visible_list) {
                    saw_mr |= (d.obj == &mr);
                    saw_sr |= (d.obj == &sr);
                }
            }
            nested_saw_both = saw_mr && saw_sr;
            return false;
        };
        render_camera_scene_components(&mirror_cam, 100, &mirror_inspect);
        nested_kept_stamps = (mr.cull_cache.validated_pass_stamp == stamp0 && mr.cull_cache.world_ver == mver0 &&
                              sr.cull_cache.validated_pass_stamp == sp_stamp0 && sr.cull_cache.world_ver == sp_ver0);
        return false;
    };
    render_camera_scene_components(&outer_cam, 100, &nested_same_cb);
    expect(nested_saw_both, "cull59: nested camera sees mesh + sprite");
    expect(nested_kept_stamps, "cull59: nested camera preserves validated_pass_stamp and world_ver (no val0 thrash)");

    // 4. Nested camera after a Transform move recomputes moved bounds, preserves non-zero token,
    //    and preserves outer camera's tcache->invalidated_in_pass = true.
    bool nested_moved_ok = false;
    bool outer_kept_invalidated = false;
    const std::function<bool()> nested_move_cb = [&] {
        tf.set_local_position({2.5f, -1.0f, 5.0f});
        const std::function<bool()> mirror_inspect = [&] {
            nested_moved_ok = (std::fabs(mr.cull_cache.wc.x - 2.5f) < 1e-4f &&
                               std::fabs(mr.cull_cache.wc.y + 1.0f) < 1e-4f &&
                               mr.cull_cache.validated_pass_stamp != 0 &&
                               mr.cull_cache.validated_pass_stamp != stamp0 &&
                               sr.cull_cache.world_ver == sp_ver0 &&
                               sr.cull_cache.validated_pass_stamp != 0);
            return false;
        };
        render_camera_scene_components(&mirror_cam, 100, &mirror_inspect);
        outer_kept_invalidated = (g_cull_visible_tcache != nullptr && g_cull_visible_tcache->invalidated_in_pass);
        return false;
    };
    render_camera_scene_components(&outer_cam, 100, &nested_move_cb);
    expect(nested_moved_ok, "cull59: nested camera recomputes moved mesh bounds & preserves static sprite world_ver");
    expect(outer_kept_invalidated, "cull59: nested camera preserves outer invalidated_in_pass after Transform move");

    // 5. Retiring a Transform or Mesh MUST bump cull_graveyard_epoch().
    const uint64_t gy_before_tf = cull_graveyard_epoch();
    auto* temp_tf = new Transform();
    retire_object(temp_tf);
    flush_graveyard();
    expect(cull_graveyard_epoch() > gy_before_tf, "cull59: retiring Transform bumps cull_graveyard_epoch");

    const uint64_t gy_before_mesh = cull_graveyard_epoch();
    const uint64_t mce_before = mesh_cull_epoch();
    mf.shared_mesh = nullptr;
    retire_object(mesh);
    flush_graveyard();
    expect(cull_graveyard_epoch() > gy_before_mesh && mesh_cull_epoch() > mce_before,
           "cull59: retiring Mesh bumps both cull_graveyard_epoch and mesh_cull_epoch");

    const uint64_t gy_before_sp = cull_graveyard_epoch();
    sr.sprite = nullptr;
    retire_object(sp);
    flush_graveyard();
    expect(cull_graveyard_epoch() > gy_before_sp, "cull59: retiring Sprite bumps cull_graveyard_epoch");
}


// 9. PropertySheet::value_version() split & global_properties() 64-entry GlobalChangeTracker:
//    - PropertySheet stays compact (<= 40 bytes) so Material stays <= 192 bytes.
//    - Pure Texture* swaps on existing texture slots leave value_version() unchanged.
//    - GlobalChangeTracker handles 64 disjoint writes, memoized bloom, overflow fallback,
//      and per-slot value versions across updates/inserts/erases.
void test_property_sheet_value_version_and_global_tracker() {
    static_assert(sizeof(PropertySheet) <= 40, "PropertySheet must stay compact (<= 40 bytes)");

    Texture2D tex_a, tex_b;
    init_tex2d(tex_a, 8, 8);
    init_tex2d(tex_b, 16, 16);

    const int32_t p_tex = property_id("_HotTestTexSwap");
    const int32_t p_f1 = property_id("_HotTestFloatA");
    const int32_t p_v = property_id("_HotTestVec");
    const int32_t p_m = property_id("_HotTestMat");

    PropertySheet local;
    local.set_texture(p_tex, &tex_a);
    const uint64_t v0 = local.version();
    const uint64_t vv0 = local.value_version();
    const uint64_t tv0 = local.texture_version();
    const uint64_t lv0 = local.layout_version();

    // Pure texture pointer swap on an existing Texture slot: bumps version & texture_version, NOT value_version.
    local.set_texture(p_tex, &tex_b);
    expect(local.version() != v0 && local.texture_version() != tv0,
           "props value_version: texture pointer swap bumps version and texture_version");
    expect_eq(local.value_version(), vv0,
              "props value_version: pure texture pointer swap keeps value_version unchanged");
    expect_eq(local.layout_version(), lv0,
              "props value_version: pure texture pointer swap keeps layout_version unchanged");

    // set_texture_st DOES bump value_version (shader CBs read _ST).
    const float st2[4] = {2.0f, 3.0f, 0.5f, 0.25f};
    local.set_texture_st(p_tex, st2);
    expect(local.value_version() != vv0, "props value_version: set_texture_st bumps value_version");

    // set_value with same _ST and different Texture* leaves value_version unchanged.
    const uint64_t vv_st = local.value_version();
    PropValue pv_tex;
    pv_tex.set_texture(&tex_a, st2);
    local.set_value(p_tex, pv_tex);
    expect_eq(local.value_version(), vv_st,
              "props value_version: set_value texture swap with identical _ST keeps value_version unchanged");

    // Scalar/vector/matrix/type-change/erase/clear all bump value_version.
    local.set_float(p_f1, 1.25f);
    expect(local.value_version() != vv_st, "props value_version: set_float bumps value_version");
    const uint64_t vv_f = local.value_version();
    const float vec4[4] = {1, 2, 3, 4};
    local.set_vector(p_v, vec4);
    expect(local.value_version() != vv_f, "props value_version: set_vector bumps value_version");
    const uint64_t vv_v = local.value_version();
    const float mat16[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    local.set_matrix(p_m, mat16);
    expect(local.value_version() != vv_v, "props value_version: set_matrix bumps value_version");
    const uint64_t vv_m = local.value_version();
    local.set_float(p_tex, 3.0f);  // type change Texture -> Float
    expect(local.value_version() != vv_m, "props value_version: Texture->Float type change bumps value_version");
    const uint64_t vv_tc = local.value_version();
    local.erase(p_f1);
    expect(local.value_version() != vv_tc, "props value_version: erase bumps value_version");
    const uint64_t vv_er = local.value_version();
    local.clear();
    expect(local.value_version() != vv_er, "props value_version: clear bumps value_version");

    // GlobalChangeTracker (only active on global_properties()):
    PropertySheet& gp = global_properties();
    const int32_t g_watched = property_id("_HotGlobalWatchedProp");
    const int32_t g_other = property_id("_HotGlobalUnrelatedChurn");
    const int32_t g_tex = property_id("_HotGlobalTexOnly");
    gp.set_float(g_watched, 10.0f);
    gp.set_float(g_other, 0.0f);
    gp.set_texture(g_tex, &tex_a);

    const uint64_t watched_bloom = PropertySheet::prop_bloom_bit(g_watched);
    const size_t watched_idx = gp.find_index(g_watched);
    expect(watched_idx != SIZE_MAX, "global tracker: watched slot exists");
    const uint64_t watched_sv0 = gp.slot_value_version(watched_idx);
    const uint64_t gvv0 = gp.value_version();

    // Pure global texture swap does not bump global value_version.
    gp.set_texture(g_tex, &tex_b);
    expect_eq(gp.value_version(), gvv0, "global tracker: pure texture swap keeps global value_version unchanged");

    // 40 unrelated scalar writes (< 64-entry ring): disjoint check must return true (twice to exercise memo cache).
    // Note: choose an unrelated prop whose bloom bit differs from watched_bloom.
    int32_t g_disjoint = g_other;
    for (int k = 0; k < 256 && (PropertySheet::prop_bloom_bit(g_disjoint) & watched_bloom) != 0; ++k) {
        char buf[48];
        std::snprintf(buf, sizeof buf, "_HotGlobalDisjoint_%d", k);
        g_disjoint = property_id(buf);
    }
    gp.set_float(g_disjoint, 1.0f);
    const uint64_t gvv_base = gp.value_version();
    for (int k = 0; k < 40; ++k) gp.set_float(g_disjoint, float(k + 2));
    expect(gp.recent_value_changes_disjoint(gvv_base, watched_bloom),
           "global tracker: 40 disjoint writes report disjoint (first query)");
    expect(gp.recent_value_changes_disjoint(gvv_base, watched_bloom),
           "global tracker: 40 disjoint writes report disjoint (memoized query)");
    expect_eq(gp.slot_value_version(gp.find_index(g_watched)), watched_sv0,
              "global tracker: untouched slot_value_version stays constant under unrelated churn");

    // Overflowing the 64-entry ring (> 64 writes) must conservatively report false, while slot_value_version
    // still proves the watched slot did not change.
    for (int k = 0; k < 30; ++k) gp.set_float(g_disjoint, float(k + 100));
    expect(!gp.recent_value_changes_disjoint(gvv_base, watched_bloom),
           "global tracker: >64 writes conservatively falls back (not disjoint)");
    expect_eq(gp.slot_value_version(gp.find_index(g_watched)), watched_sv0,
              "global tracker: untouched slot_value_version still constant after ring overflow");

    // Writing the watched prop itself makes disjoint false and advances its slot_value_version.
    const uint64_t gvv_pre_hit = gp.value_version();
    gp.set_float(g_watched, 20.0f);
    expect(!gp.recent_value_changes_disjoint(gvv_pre_hit, watched_bloom),
           "global tracker: write to watched prop is detected as non-disjoint");
    expect(gp.slot_value_version(gp.find_index(g_watched)) != watched_sv0,
           "global tracker: write to watched prop advances its slot_value_version");

    gp.erase(g_watched);
    gp.erase(g_other);
    gp.erase(g_tex);
    if (g_disjoint != g_other) gp.erase(g_disjoint);
}

// 10. MaterialEquivTable single-rep eviction & lazy stale-rep validation:
//     Animated materials mutating every frame must NOT reset the table or invalidate static materials,
//     and mutating a bucket representative before its own lookup must not cause false matches.
void test_material_draw_equiv_single_rep_eviction() {
    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    const int32_t p_val = property_id("_EquivTestVal");

    auto* static_a1 = new Material();
    auto* static_a2 = new Material();
    auto* static_a3 = new Material();
    auto* animated = new Material();
    for (Material* m : {static_a1, static_a2, static_a3, animated}) {
        m->shader = &shader;
        m->render_queue = 2000;
    }
    static_a1->props.set_float(p_val, 1.0f);
    static_a2->props.set_float(p_val, 1.0f);
    static_a3->props.set_float(p_val, 1.0f);
    animated->props.set_float(p_val, 100.0f);

    const uint32_t id_a1 = material_draw_equiv_id(static_a1);
    const uint32_t id_a2 = material_draw_equiv_id(static_a2);
    const uint32_t id_anim0 = material_draw_equiv_id(animated);
    expect(id_a1 != 0 && id_a1 == id_a2 && id_anim0 != 0 && id_anim0 != id_a1,
           "equiv table: equivalent static materials share id, distinct animated material differs");

    // Mutate `animated` 100 times: static_a1/a2 must keep exact cached equiv_id (no table reset!).
    for (int i = 1; i <= 100; ++i) {
        animated->props.set_float(p_val, 100.0f + float(i));
        const uint32_t id_i = material_draw_equiv_id(animated);
        expect(id_i != 0 && id_i != id_a1, "equiv table: animated mutation gets distinct id");
    }
    expect_eq(material_draw_equiv_id(static_a1), id_a1,
              "equiv table: static_a1 preserves equiv_id across 100 animated material mutations");
    expect_eq(material_draw_equiv_id(static_a2), id_a2,
              "equiv table: static_a2 preserves equiv_id across 100 animated material mutations");

    // Mutate representative `static_a1` WITHOUT re-querying `static_a1` first.
    // Querying `static_a3` (which still has val=1.0f) must lazily evict stale `static_a1` and NOT
    // match `static_a1`'s new value; querying `static_a1` later must give a brand-new id != static_a3.
    static_a1->props.set_float(p_val, 2.0f);
    const uint32_t id_a3 = material_draw_equiv_id(static_a3);
    const uint32_t id_a1_new = material_draw_equiv_id(static_a1);
    expect(id_a3 != 0 && id_a1_new != 0 && id_a1_new != id_a3,
           "equiv table: lazy stale-rep eviction prevents false match after rep mutates");

    // Retiring a representative (`static_a3`) must not break unrelated cached materials (`static_a1`).
    retire_object(static_a3);
    expect_eq(material_draw_equiv_id(static_a1), id_a1_new,
              "equiv table: retiring another representative preserves static_a1 equiv_id");

    for (Object* o : std::initializer_list<Object*>{static_a1, static_a2, animated}) retire_object(o);
    flush_graveyard();
}

// 11. LegacyPrepassCache single-pass split lightmap ST/HDR patching + global churn invariance:
//     Changing unity_LightmapST across meshes (VS CB 0) and churning unrelated global floats must
//     leave PS CB 0's version untouched so Vita GXM's fragment UB skip & UbPackCache stay hot.
void test_legacy_prepass_split_lm_patching_and_global_churn(SpyDevice& spy) {
    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    shader.data->render_queue = 2000;
    shader.data->keyword_names = {"LIGHTMAP_ON"};
    auto& sub = shader.data->subshaders.emplace_back();

    const int32_t p_mvp = property_id("unity_MatrixMVP");
    const int32_t p_lm_st = property_id("unity_LightmapST");
    const int32_t p_lm_hdr = property_id("unity_Lightmap_HDR");
    const int32_t p_lm_tex = property_id("unity_Lightmap");
    const int32_t p_col = property_id("_Color");

    // Pass 0: PrePassBase (opaque ZWrite On, LessEqual)
    {
        auto& base = sub.passes.emplace_back();
        base.tags["LightMode"] = "PrePassBase";
        base.state.zwrite.value = 1.0f;
        base.state.ztest.value = 4.0f;  // LessEqual
        base.state.cull.value = 2.0f;
        auto& bvs = base.vs.variants.emplace_back();
        bvs.program = std::make_shared<SlotProg>();
        bvs.program->stage = gfx::Stage::Vertex;
        bvs.cbs.push_back({-1, "", 0, 64, {{p_mvp, "unity_MatrixMVP", 0, 0, 4, 4, true}}});
        auto& bps = base.ps.variants.emplace_back();
        bps.program = std::make_shared<SlotProg>();
        bps.program->stage = gfx::Stage::Fragment;
    }
    // Pass 1: PrePassFinal (single-pass eligible: does not sample _LightBuffer or _CameraNormalsTexture)
    {
        auto& fin = sub.passes.emplace_back();
        fin.tags["LightMode"] = "PrePassFinal";
        fin.state.zwrite.value = 0.0f;
        fin.state.ztest.value = 3.0f;  // Equal (single-pass folds PrePassBase LessEqual + ZWrite)
        fin.state.cull.value = 2.0f;
        auto make_final_var = [&](bool lm_on) {
            auto& fvs = fin.vs.variants.emplace_back();
            fvs.program = std::make_shared<SlotProg>();
            fvs.program->stage = gfx::Stage::Vertex;
            if (lm_on) fvs.keywords.push_back(0);
            CBLayout vcb{-1, "", 0, 80, {{p_mvp, "unity_MatrixMVP", 0, 0, 4, 4, true}}};
            if (lm_on) vcb.params.push_back({p_lm_st, "unity_LightmapST", 64, 0, 4});
            fvs.cbs.push_back(std::move(vcb));

            auto& fps = fin.ps.variants.emplace_back();
            fps.program = std::make_shared<SlotProg>();
            fps.program->stage = gfx::Stage::Fragment;
            if (lm_on) fps.keywords.push_back(0);
            CBLayout pcb{-1, "", 0, 32, {{p_col, "_Color", 0, 0, 4}}};
            if (lm_on) {
                pcb.params.push_back({p_lm_hdr, "unity_Lightmap_HDR", 16, 0, 4});
                fps.textures.push_back({p_lm_tex, "unity_Lightmap", 0, 0});
            }
            fps.cbs.push_back(std::move(pcb));
        };
        make_final_var(false);
        make_final_var(true);
    }

    Material mat;
    mat.shader = &shader;
    mat.render_queue = 2000;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    mat.props.set_vector(p_col, white);

    Mesh mesh;
    init_mesh(mesh);

    Texture2D lm_tex;
    init_tex2d(lm_tex, 32, 32);
    const std::vector<LightmapData> saved_lms = lightmaps();
    const int saved_lm_mode = lightmaps_mode();
    set_lightmaps({{lm_tex.instance_id, 0, 0}});
    set_lightmaps_mode(0);

    Camera cam;
    cam.rendering_path = Camera::DeferredLighting;
    cam.orthographic = false;
    cam.allow_hdr = false;
    GameObject cam_go;
    Transform cam_tf;
    cam_go.add_component(&cam_tf);
    cam_go.add_component(&cam);

    GameObject go1, go2;
    Transform tf1, tf2;
    MeshFilter mf1, mf2;
    MeshRenderer mr1, mr2;
    go1.add_component(&tf1);
    go1.add_component(&mf1);
    go1.add_component(&mr1);
    go2.add_component(&tf2);
    go2.add_component(&mf2);
    go2.add_component(&mr2);
    mf1.shared_mesh = &mesh;
    mf2.shared_mesh = &mesh;
    mr1.set_shared_material(0, &mat);
    mr2.set_shared_material(0, &mat);
    mr1.set_lightmap({0, {0.5f, 0.5f, 0.0f, 0.0f}});
    mr2.set_lightmap({0, {0.25f, 0.25f, 0.5f, 0.75f}});

    const int32_t g_unrelated = property_id("_LegacyPrepassUnrelatedGlobal");
    Camera* saved_cur = detail::g_current;
    detail::g_current = &cam;
    set_render_matrices(Matrix4::identity(), Matrix4::identity(), Matrix4::identity());

    LightTarget lt;
    ScopedLightTarget scoped_lt(&lt);
    spy.reset_recording();
    lt.renderer = &mr1;
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect_eq(spy.draws.size(), size_t(1), "legacy prepass split lm: single-pass emits 1 draw for mr1");
    const uint64_t ps_ver1 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    const uint64_t vs_ver1 = spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0});
    expect(ps_ver1 != 0 && vs_ver1 != 0, "legacy prepass split lm: mr1 has non-zero VS and PS CB versions");
    expect_eq(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}), lm_tex.gpu(),
              "legacy prepass split lm: mr1 binds lightmap texture");
    {
        const auto& vcb = spy.draws[0].cbs.at({int(gfx::Stage::Vertex), 0});
        expect(std::fabs(read_f32(vcb, 64) - 0.5f) < 1e-6f && std::fabs(read_f32(vcb, 72) - 0.0f) < 1e-6f,
               "legacy prepass split lm: mr1 unity_LightmapST matches");
    }

    // Churn 30 unrelated global floats between draws (typical frame global churn).
    for (int k = 0; k < 30; ++k) global_properties().set_float(g_unrelated, float(k + 1));

    // Draw mr2 with DIFFERENT unity_LightmapST, SAME lightmap texture & HDR params!
    spy.reset_recording();
    lt.renderer = &mr2;
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
    expect_eq(spy.draws.size(), size_t(1), "legacy prepass split lm: single-pass emits 1 draw for mr2");
    const uint64_t ps_ver2 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
    const uint64_t vs_ver2 = spy.draws[0].cb_versions.at({int(gfx::Stage::Vertex), 0});
    expect(vs_ver2 != vs_ver1, "legacy prepass split lm: different unity_LightmapST bumps VS CB version");
    expect_eq(ps_ver2, ps_ver1,
              "legacy prepass split lm: PS CB 0 version stays IDENTICAL across ST change + 30 global float writes");
    {
        const auto& vcb = spy.draws[0].cbs.at({int(gfx::Stage::Vertex), 0});
        expect(std::fabs(read_f32(vcb, 64) - 0.25f) < 1e-6f && std::fabs(read_f32(vcb, 72) - 0.5f) < 1e-6f &&
                   std::fabs(read_f32(vcb, 76) - 0.75f) < 1e-6f,
               "legacy prepass split lm: mr2 unity_LightmapST updated accurately");
    }

    // Verify clone_material_pass_caches preserves LegacyPrepassCache + opaque_coalesce_state_dynamic cleanly.
    expect(detail::material_is_opaque_coalesceable(&mat), "legacy prepass: opaque material is coalesceable");
    Material cloned;
    cloned.shader = &shader;
    cloned.render_queue = 2000;
    cloned.props = mat.props;
    clone_material_pass_caches(mat, cloned);
    expect(detail::material_is_opaque_coalesceable(&cloned),
           "legacy prepass: cloned material preserves opaque_coalesceable cache");
    spy.reset_recording();
    lt.renderer = &mr1;
    submit_mesh_draw(&mesh, 0, Matrix4::identity(), &cloned, nullptr);
    expect_eq(spy.draws.size(), size_t(1), "legacy prepass: cloned material draws cleanly on cached path");

    // Clean up global & camera state.
    global_properties().erase(g_unrelated);
    detail::g_current = saved_cur;
    set_render_matrices(Matrix4::identity(), Matrix4::identity(), Matrix4::identity());
    set_lightmaps(saved_lms);
    set_lightmaps_mode(saved_lm_mode);
}

// 12. Graphics.Blit cached PassDrawPlan fast path (try_submit_blit_pass_plan):
//     - Full-rect blit hits fast path without mutating g_gl matrices or rebuilding PassDrawPlan.
//     - Swapping _MainTex resolution updates _MainTex_TexelSize and texture binding.
//     - Explicit pass selection & multi-pass (-1) match draw_immediate_raw slow path byte-for-byte.
//     - GrabPass cleanly falls back without incrementing blit_fast_path_hits_for_test().
void test_blit_pass_plan_fast_path(SpyDevice& spy) {
    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    auto& sub = shader.data->subshaders.emplace_back();

    const int32_t p_mvp = property_id("unity_MatrixMVP");
    const int32_t p_main = property_id("_MainTex");
    const int32_t p_main_ts = property_id("_MainTex_TexelSize");
    const int32_t p_tint = property_id("_Tint");

    for (int pi = 0; pi < 2; ++pi) {
        auto& pass = sub.passes.emplace_back();
        pass.type = 0;
        pass.state.zwrite.value = 0.0f;
        pass.state.ztest.value = 8.0f;
        pass.state.cull.value = 0.0f;
        auto& vs = pass.vs.variants.emplace_back();
        vs.program = std::make_shared<SlotProg>();
        vs.program->stage = gfx::Stage::Vertex;
        vs.cbs.push_back({-1, "", 0, 64, {{p_mvp, "unity_MatrixMVP", 0, 0, 4, 4, true}}});
        auto& ps = pass.ps.variants.emplace_back();
        ps.program = std::make_shared<SlotProg>();
        ps.program->stage = gfx::Stage::Fragment;
        ps.cbs.push_back({-1, "", 0, 32, {{p_main_ts, "_MainTex_TexelSize", 0, 0, 4}, {p_tint, "_Tint", 16, 0, 4}}});
        ps.textures.push_back({p_main, "_MainTex", 0, 0});
    }

    Material mat;
    mat.shader = &shader;
    const float tint[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    mat.props.set_vector(p_tint, tint);

    Texture2D src_a, src_b;
    init_tex2d(src_a, 64, 32);
    init_tex2d(src_b, 128, 64);

    RenderTexture dst;
    dst.width = 64;
    dst.height = 64;
    dst.color_format = fmt::R8G8B8A8_UNorm;
    dst.depth_format = fmt::None;
    expect(dst.create(), "blit fast path: dst RenderTexture created");

    // Sentinel g_gl matrices that fast-path blit must leave untouched!
    Matrix4 sent_v = Matrix4::identity(), sent_p = Matrix4::identity(), sent_w = Matrix4::identity();
    sent_v.m[12] = 7.0f;
    sent_p.m[13] = 8.0f;
    sent_w.m[14] = 9.0f;
    set_render_matrices(sent_v, sent_p, sent_w);

    const uint64_t hits0 = detail::blit_fast_path_hits_for_test();
    spy.reset_recording();
    blit(&src_a, &dst, &mat, 0);
    expect_eq(detail::blit_fast_path_hits_for_test(), hits0 + 1, "blit fast path: pass 0 hits fast path");
    expect_eq(spy.draws.size(), size_t(1), "blit fast path: pass 0 emits 1 draw");
    expect_eq(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}), src_a.gpu(),
              "blit fast path: pass 0 binds src_a");
    {
        const auto& pcb = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(pcb, 0) - 1.0f / 64.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 4) - 1.0f / 32.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 8) - 64.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 12) - 32.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 16) - 0.25f) < 1e-6f,
               "blit fast path: _MainTex_TexelSize and _Tint match src_a (64x32)");
    }

    // Verify g_gl was NOT clobbered.
    Matrix4 out_v, out_p, out_w;
    get_render_matrices(out_v, out_p, out_w);
    expect(std::memcmp(out_v.m, sent_v.m, 64) == 0 && std::memcmp(out_p.m, sent_p.m, 64) == 0 &&
               std::memcmp(out_w.m, sent_w.m, 64) == 0,
           "blit fast path: scene g_gl view/proj/world untouched");

    // Second blit with different resolution src_b (128x64): ZERO PassDrawPlan rebuilds, updated tex & texel size!
    const uint64_t builds_before = detail::pass_draw_plan_builds_for_test();
    spy.reset_recording();
    blit(&src_b, &dst, &mat, 0);
    expect_eq(detail::pass_draw_plan_builds_for_test(), builds_before,
              "blit fast path: swapping _MainTex resolution causes ZERO PassDrawPlan rebuilds");
    expect_eq(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}), src_b.gpu(),
              "blit fast path: pass 0 rebinds src_b");
    {
        const auto& pcb = spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0});
        expect(std::fabs(read_f32(pcb, 0) - 1.0f / 128.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 4) - 1.0f / 64.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 8) - 128.0f) < 1e-6f &&
                   std::fabs(read_f32(pcb, 12) - 64.0f) < 1e-6f,
               "blit fast path: _MainTex_TexelSize updates to src_b (128x64)");
    }

    // Multi-pass blit (pass = -1): emits both passes and matches reference draw_pass byte-for-byte.
    spy.reset_recording();
    blit(&src_a, &dst, &mat, -1);
    expect_eq(spy.draws.size(), size_t(2), "blit fast path: pass=-1 emits both passes");
    const std::vector<RecordedDraw> fast_draws = spy.draws;

    {
        // Reference slow path using detail::draw_pass under the exact ortho(0,1,0,1,-1,100) blit matrices.
        Matrix4 rv, rp, rw;
        get_render_matrices(rv, rp, rw);
        set_render_matrices(Matrix4::identity(), Matrix4::ortho(0, 1, 0, 1, -1, 100), Matrix4::identity());
        spy.reset_recording();
        gfx::DrawCall dummy_call;
        dummy_call.index_count = 6;
        detail::DrawEnv env = detail::make_env(Matrix4::identity());
        detail::Props ref_props{nullptr, &mat.props, mat.shader->data.get()};
        for (const ShaderPass& sp : mat.shader->data->subshaders[0].passes) {
            detail::draw_pass(*mat.shader->data, sp, ref_props, mat.keywords, env, dummy_call);
        }
        set_render_matrices(rv, rp, rw);
        expect_eq(spy.draws.size(), fast_draws.size(), "blit parity: reference draw_pass emits same draw count");
        if (spy.draws.size() == fast_draws.size()) {
            for (size_t i = 0; i < fast_draws.size(); ++i) {
                expect(same_recorded_draw(fast_draws[i], spy.draws[i], "blit parity"),
                       "blit parity: fast path matches reference draw_pass byte-for-byte");
            }
        }
    }

    // GrabPass shader falls back cleanly without incrementing blit_fast_path_hits_for_test().
    Shader grab_shader;
    grab_shader.data = std::make_shared<ShaderData>();
    grab_shader.data->ok = true;
    auto& gsub = grab_shader.data->subshaders.emplace_back();
    auto& gp = gsub.passes.emplace_back();
    gp.type = 2;  // GrabPass
    Material grab_mat;
    grab_mat.shader = &grab_shader;
    const uint64_t hits_before_grab = detail::blit_fast_path_hits_for_test();
    blit(&src_a, &dst, &grab_mat, -1);
    expect_eq(detail::blit_fast_path_hits_for_test(), hits_before_grab,
              "blit fast path: GrabPass shader falls back cleanly");
}

// 13. Rooted static-batched MeshRenderer (batch_count > 0 && batch_root_id != 0) shares validated_pass_stamp
//     across cameras when static and updates world bounds when the batch root Transform moves.
void test_rooted_static_batch_cull_cache() {
    using namespace radical::render::detail;
    Shader shader;
    shader.data = std::make_shared<ShaderData>();
    shader.data->ok = true;
    shader.data->render_queue = 2000;
    auto& pass = shader.data->subshaders.emplace_back().passes.emplace_back();
    pass.vs.variants.emplace_back().program = std::make_shared<SlotProg>();
    pass.ps.variants.emplace_back().program = std::make_shared<SlotProg>();
    Material mat;
    mat.shader = &shader;
    Mesh mesh;
    init_mesh(mesh);

    auto* root_go = new GameObject();
    auto* root_tf = new Transform();
    root_go->add_component(root_tf);

    GameObject go;
    go.layer = 25;
    Transform tf;
    MeshFilter mf;
    MeshRenderer mr;
    go.add_component(&tf);
    go.add_component(&mf);
    go.add_component(&mr);
    mf.shared_mesh = &mesh;
    mr.set_shared_material(0, &mat);
    mr.first_submesh = 0;
    mr.batch_count = 1;
    mr.batch_root_id = root_tf->instance_id;

    GameObject cam_go;
    Transform eye;
    Camera cam1, cam2;
    cam_go.add_component(&eye);
    cam_go.add_component(&cam1);
    cam_go.add_component(&cam2);
    for (auto* c : {&cam1, &cam2}) {
        c->culling_mask = 1u << 25;
        c->orthographic = true;
        c->orthographic_size = 5;
        c->aspect = 1;
    }
    auto visible = [&](Camera* c) {
        bool found = false;
        const std::function<bool()> inspect = [&] {
            if (g_cull_visible_list)
                for (auto& d : *g_cull_visible_list) found |= (d.obj == &mr);
            return false;
        };
        render_camera_scene_components(c, 77, &inspect);
        return found;
    };

    root_tf->set_local_position({100, 0, 5});
    expect(!visible(&cam1), "rooted static batch: culled outside cam1 frustum");
    const uint64_t stamp = mr.cull_cache.validated_pass_stamp;
    expect(stamp != 0 && !visible(&cam2) && mr.cull_cache.validated_pass_stamp == stamp,
           "rooted static batch: shares validated_pass_stamp across cameras");
    cam2.orthographic_size = 150;
    expect(visible(&cam2), "rooted static batch: wider cam2 frustum sees cached AABB");
    root_tf->set_local_position({0, 0, 5});
    expect(visible(&cam1) && mr.cull_cache.validated_pass_stamp != stamp,
           "rooted static batch: moving batch_root transform updates AABB and stamp");

    // Destroying a standalone batch_root between two cameras in the same frame must not cull
    // using the dead root's stale bounds; cam1 looking at origin should see the batch at identity.
    cam2.orthographic_size = 5;
    root_tf->set_local_position({100, 0, 5});
    expect(!visible(&cam2), "rooted static batch: culled outside cam2 before root destroy");
    retire_object(root_tf);
    expect(visible(&cam1),
           "rooted static batch: destroying batch_root mid-frame falls back to identity instead of stale AABB");
    retire_object(root_go);
    flush_graveyard();
}

// Optional microbenchmark (RADICAL_HOTPATH_BENCH=1) measuring CPU ns/call for key hot paths.
void maybe_run_hotpath_bench(SpyDevice& spy) {
    const char* env = std::getenv("RADICAL_HOTPATH_BENCH");
    if (!env || env[0] != '1') return;

    // 1. Graphics.Blit fast path vs slow path (RADICAL_DRAW_PLAN=0).
    {
        Shader shader;
        shader.data = std::make_shared<ShaderData>();
        shader.data->ok = true;
        auto& pass = shader.data->subshaders.emplace_back().passes.emplace_back();
        const int32_t p_mvp = property_id("unity_MatrixMVP");
        const int32_t p_main = property_id("_MainTex");
        const int32_t p_main_ts = property_id("_MainTex_TexelSize");
        const int32_t p_tint = property_id("_Tint");
        auto& vs = pass.vs.variants.emplace_back();
        vs.program = std::make_shared<SlotProg>();
        vs.program->stage = gfx::Stage::Vertex;
        vs.cbs.push_back({-1, "", 0, 64, {{p_mvp, "unity_MatrixMVP", 0, 0, 4, 4, true}}});
        auto& ps = pass.ps.variants.emplace_back();
        ps.program = std::make_shared<SlotProg>();
        ps.program->stage = gfx::Stage::Fragment;
        ps.cbs.push_back({-1, "", 0, 32, {{p_main_ts, "_MainTex_TexelSize", 0, 0, 4}, {p_tint, "_Tint", 16, 0, 4}}});
        ps.textures.push_back({p_main, "_MainTex", 0, 0});
        Material mat;
        mat.shader = &shader;
        const float tint[4] = {1, 1, 1, 1};
        mat.props.set_vector(p_tint, tint);
        Texture2D src_a, src_b;
        init_tex2d(src_a, 960, 544);
        init_tex2d(src_b, 480, 272);
        RenderTexture dst;
        dst.width = 960;
        dst.height = 544;
        dst.color_format = fmt::R8G8B8A8_UNorm;
        dst.depth_format = fmt::None;
        dst.create();

        spy.bench = true;
        constexpr int kIters = 20000;
        for (int i = 0; i < 64; ++i) blit((i & 1) ? &src_a : &src_b, &dst, &mat, 0);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) blit((i & 1) ? &src_a : &src_b, &dst, &mat, 0);
        const auto t1 = std::chrono::steady_clock::now();
        spy.bench = false;

        const double blit_ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / kIters;
        std::printf("[bench] Graphics.Blit: %.1f ns/call (fast_path_hits=%llu)\n",
                    blit_ns, static_cast<unsigned long long>(detail::blit_fast_path_hits_for_test()));
    }

    // 2. LegacyPrepassCache single-pass lightmapped draws under 30 global float writes/frame + varying ST.
    {
        Shader shader;
        shader.data = std::make_shared<ShaderData>();
        shader.data->ok = true;
        shader.data->render_queue = 2000;
        shader.data->keyword_names = {"LIGHTMAP_ON"};
        auto& sub = shader.data->subshaders.emplace_back();
        const int32_t p_mvp = property_id("unity_MatrixMVP");
        const int32_t p_lm_st = property_id("unity_LightmapST");
        const int32_t p_lm_hdr = property_id("unity_Lightmap_HDR");
        const int32_t p_lm_tex = property_id("unity_Lightmap");
        const int32_t p_col = property_id("_Color");
        const int32_t g_churn = property_id("_BenchGlobalChurn");
        {
            auto& base = sub.passes.emplace_back();
            base.tags["LightMode"] = "PrePassBase";
            base.state.zwrite.value = 1.0f;
            base.state.ztest.value = 4.0f;
            base.state.cull.value = 2.0f;
            base.vs.variants.emplace_back().program = std::make_shared<SlotProg>();
            base.ps.variants.emplace_back().program = std::make_shared<SlotProg>();
        }
        {
            auto& fin = sub.passes.emplace_back();
            fin.tags["LightMode"] = "PrePassFinal";
            fin.state.zwrite.value = 0.0f;
            fin.state.ztest.value = 3.0f;
            fin.state.cull.value = 2.0f;
            auto& fvs = fin.vs.variants.emplace_back();
            fvs.program = std::make_shared<SlotProg>();
            fvs.program->stage = gfx::Stage::Vertex;
            fvs.keywords.push_back(0);
            fvs.cbs.push_back({-1, "", 0, 80, {{p_mvp, "unity_MatrixMVP", 0, 0, 4, 4, true}, {p_lm_st, "unity_LightmapST", 64, 0, 4}}});
            auto& fps = fin.ps.variants.emplace_back();
            fps.program = std::make_shared<SlotProg>();
            fps.program->stage = gfx::Stage::Fragment;
            fps.keywords.push_back(0);
            fps.cbs.push_back({-1, "", 0, 32, {{p_col, "_Color", 0, 0, 4}, {p_lm_hdr, "unity_Lightmap_HDR", 16, 0, 4}}});
            fps.textures.push_back({p_lm_tex, "unity_Lightmap", 0, 0});
        }
        Material mat;
        mat.shader = &shader;
        mat.render_queue = 2000;
        const float white[4] = {1, 1, 1, 1};
        mat.props.set_vector(p_col, white);
        Mesh mesh;
        init_mesh(mesh);
        Texture2D lm_tex;
        init_tex2d(lm_tex, 64, 64);
        const auto saved_lms = lightmaps();
        set_lightmaps({{lm_tex.instance_id, 0, 0}});
        Camera cam;
        cam.rendering_path = Camera::DeferredLighting;
        GameObject cam_go;
        Transform cam_tf;
        cam_go.add_component(&cam_tf);
        cam_go.add_component(&cam);
        MeshRenderer mrs[8];
        for (int i = 0; i < 8; ++i) mrs[i].set_lightmap({0, {0.25f, 0.25f, 0.1f * i, 0.05f * i}});

        Camera* saved_cur = detail::g_current;
        detail::g_current = &cam;
        set_render_matrices(Matrix4::identity(), Matrix4::identity(), Matrix4::identity());
        LightTarget lt;
        ScopedLightTarget scoped_lt(&lt);
        spy.bench = true;
        constexpr int kFrames = 1000;
        constexpr int kDrawsPerFrame = 80;
        for (int i = 0; i < 16; ++i) {
            lt.renderer = &mrs[i & 7];
            submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
        }
        const auto t0 = std::chrono::steady_clock::now();
        for (int f = 0; f < kFrames; ++f) {
            for (int g = 0; g < 30; ++g) global_properties().set_float(g_churn, float(f * 30 + g));
            for (int d = 0; d < kDrawsPerFrame; ++d) {
                lt.renderer = &mrs[d & 7];
                submit_mesh_draw(&mesh, 0, Matrix4::identity(), &mat, nullptr);
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        spy.bench = false;
        global_properties().erase(g_churn);
        detail::g_current = saved_cur;
        set_render_matrices(Matrix4::identity(), Matrix4::identity(), Matrix4::identity());
        set_lightmaps(saved_lms);

        const double ns_per_draw = std::chrono::duration<double, std::nano>(t1 - t0).count() / (kFrames * kDrawsPerFrame);
        std::printf("[bench] LegacyPrepass single-pass (varying ST + 30 global writes/f): %.1f ns/draw\n", ns_per_draw);
    }

    // 3. material_draw_equiv_id static lookup under animated-material churn (38 animated + 100 static/frame).
    {
        Shader shader;
        shader.data = std::make_shared<ShaderData>();
        shader.data->ok = true;
        const int32_t p_val = property_id("_BenchEquivVal");
        std::vector<Material*> statics(100), anims(38);
        for (size_t i = 0; i < statics.size(); ++i) {
            statics[i] = new Material();
            statics[i]->shader = &shader;
            statics[i]->props.set_float(p_val, float(i % 10));
        }
        for (size_t i = 0; i < anims.size(); ++i) {
            anims[i] = new Material();
            anims[i]->shader = &shader;
            anims[i]->props.set_float(p_val, 1000.0f + float(i));
        }
        uint64_t sink = 0;
        for (Material* m : statics) sink += material_draw_equiv_id(m);
        for (Material* m : anims) sink += material_draw_equiv_id(m);

        constexpr int kFrames = 500;
        const auto t0 = std::chrono::steady_clock::now();
        for (int f = 0; f < kFrames; ++f) {
            for (size_t i = 0; i < anims.size(); ++i) {
                anims[i]->props.set_float(p_val, 2000.0f + float(f * 38 + i));
                sink += material_draw_equiv_id(anims[i]);
            }
            for (Material* m : statics) sink += material_draw_equiv_id(m);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double us_per_frame = std::chrono::duration<double, std::micro>(t1 - t0).count() / kFrames;
        std::printf("[bench] material_draw_equiv_id (38 animated + 100 static/f): %.2f us/frame (sink=%llu)\n",
                    us_per_frame, static_cast<unsigned long long>(sink));
        for (Material* m : statics) retire_object(m);
        for (Material* m : anims) retire_object(m);
        flush_graveyard();
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    SpyDevice spy;
    set_device_for_test(&spy);

    test_property_sheet_texture_version(spy);
    test_draw_matrix_scratch(spy);
    test_gxm_constant_reads(spy);
    test_mpb_pass_draw_plan_parity(spy);
    test_clone_draw_plan_remaps_tex_version(spy);
    test_lightmapped_forward_pass_draw_plan(spy);
    test_mpb_cb_version_cache_and_sintime(spy);
    test_active_renderer_table_enabled_and_force_off();
    test_transform_world_cache_local_ver_and_aba();
    test_shared_world_hints();
    test_ordinary_mesh_cameras_and_depth();
    test_transform_world_cache_sweep_with_mid_pass_invalidation();
    test_cull_nested_camera_and_scoped_graveyard_epoch();
    test_property_sheet_value_version_and_global_tracker();
    test_material_draw_equiv_single_rep_eviction();
    test_legacy_prepass_split_lm_patching_and_global_churn(spy);
    test_blit_pass_plan_fast_path(spy);
    test_rooted_static_batch_cull_cache();
    maybe_run_hotpath_bench(spy);

    test_pass_draw_plan_noop_cb_version_suppression(spy);
    test_cross_material_cb_version_interning_and_tex_cache(spy);
    test_gl_multitexcoord(spy);
    // Verify batched texture+sampler binding, clone borrowed_cbs isolation, and LitPasses opaque state cache.
    {
        const int32_t p_col = property_id("_Color");
        const int32_t p_main = property_id("_MainTex");
        const int32_t p_bump = property_id("_BumpMap");
        const int32_t p_zw = property_id("_TestOpaqueStateZW");
        const int32_t p_unrel = property_id("_TestUnrelatedGlobalFloat");

        Shader sh;
        sh.data = std::make_shared<ShaderData>();
        sh.data->ok = true;
        sh.data->keyword_names = {"DIRECTIONAL", "POINT"};
        sh.data->subshaders.resize(1);
        auto& passes = sh.data->subshaders[0].passes;
        passes.resize(2);

        auto vs_base = std::make_shared<SlotProg>();
        vs_base->stage = gfx::Stage::Vertex;
        auto ps_base = std::make_shared<SlotProg>();
        ps_base->stage = gfx::Stage::Fragment;
        auto vs_add = std::make_shared<SlotProg>();
        vs_add->stage = gfx::Stage::Vertex;
        auto ps_add = std::make_shared<SlotProg>();
        ps_add->stage = gfx::Stage::Fragment;

        passes[0].tags["LightMode"] = "ForwardBase";
        passes[0].state.cull.value = 0.0f;
        passes[0].state.zwrite.value = 1.0f;
        passes[0].state.zwrite.prop = p_zw;
        passes[0].state.ztest.value = 4.0f;  // LEqual
        passes[0].vs.variants.emplace_back().program = vs_base;
        {
            auto& pv = passes[0].ps.variants.emplace_back();
            pv.program = ps_base;
            pv.cbs.push_back({-1, "", 0, 16, {{p_col, "_Color", 0, 0, 4}}});
            pv.textures.push_back({p_main, "_MainTex", 0, 0});
            pv.textures.push_back({p_bump, "_BumpMap", 1, 1});
        }

        passes[1].tags["LightMode"] = "ForwardAdd";
        passes[1].state.cull.value = 0.0f;
        passes[1].state.zwrite.value = 0.0f;
        passes[1].state.ztest.value = 4.0f;
        passes[1].state.src.value = 1.0f;  // One
        passes[1].state.dst.value = 1.0f;  // One
        passes[1].state.src_alpha.value = 1.0f;  // One
        passes[1].state.dst_alpha.value = 1.0f;  // One
        {
            auto& vv = passes[1].vs.variants.emplace_back();
            vv.program = vs_add;
            vv.keywords = {1};
            auto& pv = passes[1].ps.variants.emplace_back();
            pv.program = ps_add;
            pv.keywords = {1};
            pv.cbs.push_back({-1, "", 0, 16, {{p_col, "_Color", 0, 0, 4}}});
            pv.textures.push_back({p_main, "_MainTex", 0, 0});
            pv.textures.push_back({property_id("_LightTexture0"), "_LightTexture0", 1, 1});
        }

        Texture2D t_main, t_bump;
        init_tex2d(t_main, 4, 4);
        init_tex2d(t_bump, 4, 4);
        t_bump.filter = 0;  // Point

        Mesh mesh;
        init_mesh(mesh);

        // (a) + (b): clone_material_pass_caches() keeps borrowed_cbs isolated from source material.
        Material src;
        src.shader = &sh;
        const float col_src[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        src.props.set_vector(p_col, col_src);
        src.props.set_texture(p_main, &t_main);
        src.props.set_texture(p_bump, &t_bump);
        src.props.set_float(p_zw, 1.0f);

        spy.reset_recording();
        submit_mesh_draw(&mesh, 0, Matrix4::identity(), &src, nullptr);
        expect_eq(spy.tex_batch_calls, uint64_t(1), "tex batch: single batched call binds all textures");
        expect_eq(spy.tex_batch_items, uint64_t(2), "tex batch: batch includes both _MainTex and _BumpMap");
        expect(spy.draws.size() == 1 && spy.draws[0].textures[{int(gfx::Stage::Fragment), 0}] == t_main.tex.get() &&
                   spy.draws[0].textures[{int(gfx::Stage::Fragment), 1}] == t_bump.tex.get() &&
                   spy.draws[0].samplers[{int(gfx::Stage::Fragment), 1}].filter == gfx::Filter::Point,
               "tex batch: textures and samplers arrive at expected slots");

        Material dst;
        dst.shader = src.shader;
        dst.props = src.props;
        dst.keywords = src.keywords;
        clone_material_pass_caches(src, dst);

        // Mutate src after cloning; dst's borrowed_cbs must still read dst's own CB bytes!
        const float col_src2[4] = {0.99f, 0.11f, 0.22f, 1.0f};
        src.props.set_vector(p_col, col_src2);
        spy.reset_recording();
        submit_mesh_draw(&mesh, 0, Matrix4::identity(), &src, nullptr);
        submit_mesh_draw(&mesh, 0, Matrix4::identity(), &dst, nullptr);
        expect_eq(spy.draws.size(), size_t(2), "clone borrowed_cbs: emitted src and dst draws");
        if (spy.draws.size() == 2) {
            const float dst_r = read_f32(spy.draws[1].cbs.at({int(gfx::Stage::Fragment), 0}), 0);
            expect(std::fabs(dst_r - 0.25f) < 1e-6f,
                   "clone borrowed_cbs: dst reads its own CB bytes after src mutation");
            const uint64_t dst_v1 = spy.draws[1].cb_versions.at({int(gfx::Stage::Fragment), 0});
            const float col_dst2[4] = {0.42f, 0.5f, 0.75f, 1.0f};
            dst.props.set_vector(p_col, col_dst2);
            spy.reset_recording();
            submit_mesh_draw(&mesh, 0, Matrix4::identity(), &dst, nullptr);
            const float dst_r2 = read_f32(spy.draws[0].cbs.at({int(gfx::Stage::Fragment), 0}), 0);
            const uint64_t dst_v2 = spy.draws[0].cb_versions.at({int(gfx::Stage::Fragment), 0});
            expect(std::fabs(dst_r2 - 0.42f) < 1e-6f && dst_v2 != dst_v1,
                   "clone borrowed_cbs: mutating dst updates borrowed_cbs bytes and version");
        }

        // (c) LitPasses opaque state cache invalidation on material & global state property changes.
        RenderTexture rt;
        rt.width = 64;
        rt.height = 64;
        rt.color_format = fmt::R8G8B8A8_UNorm;
        rt.depth_format = fmt::D24_UNorm_S8_UInt;
        expect(rt.create(), "lit state cache: RT created");

        Camera cam;
        cam.target_texture = &rt;
        cam.rendering_path = 1;  // Forward
        GameObject cam_go;
        Transform cam_tr;
        cam_go.add_component(&cam_tr);
        cam_go.add_component(&cam);

        GameObject go1, go2, lgo;
        Transform tr1, tr2, ltr;
        MeshFilter mf1, mf2;
        MeshRenderer mr1, mr2;
        Light pt;
        mf1.shared_mesh = &mesh;
        mf2.shared_mesh = &mesh;
        mr1.push_shared_material(&src);
        mr2.push_shared_material(&src);
        tr1.local_position = {-0.5f, 0.0f, 2.0f};
        tr2.local_position = {0.5f, 0.0f, 2.0f};
        go1.add_component(&tr1);
        go1.add_component(&mf1);
        go1.add_component(&mr1);
        go2.add_component(&tr2);
        go2.add_component(&mf2);
        go2.add_component(&mr2);
        ltr.local_position = {0.0f, 0.0f, 1.5f};
        pt.type = Light::Point;
        pt.range = 10.0f;
        pt.intensity = 1.0f;
        pt.culling_mask = ~0u;
        lgo.add_component(&ltr);
        lgo.add_component(&pt);

        detail::set_opaque_forward_add_batch_for_test(1);
        detail::set_dynamic_batching_3d_for_test(0);
        note_light_changed();

        // ZWrite = 1 -> safe opaque defer: Base, Base, Add, Add (and each draw emits 1 tex batch call).
        src.props.set_float(p_zw, 1.0f);
        global_properties().set_float(p_unrel, 1.0f);
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 4 && spy.draws[0].ps == ps_base.get() && spy.draws[1].ps == ps_base.get() &&
                   spy.draws[2].ps == ps_add.get() && spy.draws[3].ps == ps_add.get(),
               "lit state cache: ZWrite=1 defers ForwardAdd after both ForwardBase draws");
        expect_eq(spy.tex_batch_calls, uint64_t(3),
                  "tex batch + fwdadd run continuation: 2 Base + 2 grouped Add draws emit 3 batched texture calls");

        // Unrelated global float mutation keeps opaque defer active.
        global_properties().set_float(p_unrel, 2.0f);
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 4 && spy.draws[1].ps == ps_base.get() && spy.draws[2].ps == ps_add.get(),
               "lit state cache: unrelated global property write preserves opaque deferral");

        // Material toggles _TestOpaqueStateZW -> 0 -> must invalidate immediately to interleaved Base, Add, Base, Add!
        src.props.set_float(p_zw, 0.0f);
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 4 && spy.draws[0].ps == ps_base.get() && spy.draws[1].ps == ps_add.get() &&
                   spy.draws[2].ps == ps_base.get() && spy.draws[3].ps == ps_add.get() &&
                   !spy.draws[0].state.zwrite,
               "lit state cache: material ZWrite=0 immediately disables opaque deferral");

        // Material toggles back -> 1 -> deferral resumes.
        src.props.set_float(p_zw, 1.0f);
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 4 && spy.draws[1].ps == ps_base.get() && spy.draws[2].ps == ps_add.get() &&
                   spy.draws[0].state.zwrite,
               "lit state cache: material ZWrite=1 resumes opaque deferral");

        // Global property overrides _TestOpaqueStateZW when material removes it -> invalidates cleanly!
        src.props.erase(p_zw);
        global_properties().set_float(p_zw, 1.0f);
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 4 && spy.draws[1].ps == ps_base.get() && spy.draws[2].ps == ps_add.get(),
               "lit state cache: global ZWrite=1 defers ForwardAdd");
        global_properties().set_float(p_zw, 0.0f);
        spy.reset_recording();
        render_camera_scene(&cam);
        expect(spy.draws.size() == 4 && spy.draws[0].ps == ps_base.get() && spy.draws[1].ps == ps_add.get() &&
                   spy.draws[2].ps == ps_base.get() && spy.draws[3].ps == ps_add.get(),
               "lit state cache: global ZWrite=0 immediately invalidates opaque state cache");

        // Verify ForwardAdd run-continuation CB/tex skipping + neg_det winding + compact sort tie-breaking:
        // 4 meshes (including mirrored mesh #2 with scale.x = -1) across 2 lights and 2 materials.
        {
            const int32_t p_o2w = property_id("unity_ObjectToWorld");
            auto vs_run = std::make_shared<SlotProg>();
            vs_run->stage = gfx::Stage::Vertex;
            auto ps_run_base = std::make_shared<SlotProg>();
            ps_run_base->stage = gfx::Stage::Fragment;
            auto ps_run_add = std::make_shared<SlotProg>();
            ps_run_add->stage = gfx::Stage::Fragment;

            Shader sh2;
            sh2.data = std::make_shared<ShaderData>();
            sh2.data->ok = true;
            sh2.data->keyword_names = {"DIRECTIONAL", "POINT"};
            sh2.data->subshaders.resize(1);
            auto& p2 = sh2.data->subshaders[0].passes;
            p2.resize(2);
            p2[0].tags["LightMode"] = "ForwardBase";
            p2[0].state.cull.value = 2.0f;
            p2[0].state.zwrite.value = 1.0f;
            p2[0].state.ztest.value = 4.0f;
            {
                auto& vv = p2[0].vs.variants.emplace_back();
                vv.program = vs_run;
                vv.cbs.push_back({-1, "", 0, 64, {{p_o2w, "unity_ObjectToWorld", 0, 0, 4, 4, true}}});
                auto& pv = p2[0].ps.variants.emplace_back();
                pv.program = ps_run_base;
                pv.cbs.push_back({-1, "", 0, 16, {{p_col, "_Color", 0, 0, 4}}});
                pv.textures.push_back({p_main, "_MainTex", 0, 0});
            }
            p2[1].tags["LightMode"] = "ForwardAdd";
            p2[1].state.cull.value = 2.0f;
            p2[1].state.zwrite.value = 0.0f;
            p2[1].state.ztest.value = 4.0f;
            p2[1].state.src.value = 1.0f;
            p2[1].state.dst.value = 1.0f;
            p2[1].state.src_alpha.value = 1.0f;
            p2[1].state.dst_alpha.value = 1.0f;
            {
                auto& vv = p2[1].vs.variants.emplace_back();
                vv.program = vs_run;
                vv.keywords = {1};
                vv.cbs.push_back({-1, "", 0, 64, {{p_o2w, "unity_ObjectToWorld", 0, 0, 4, 4, true}}});
                auto& pv = p2[1].ps.variants.emplace_back();
                pv.program = ps_run_add;
                pv.keywords = {1};
                pv.cbs.push_back({-1, "", 0, 16, {{p_col, "_Color", 0, 0, 4}}});
                pv.textures.push_back({p_main, "_MainTex", 0, 0});
                pv.textures.push_back({property_id("_LightTexture0"), "_LightTexture0", 1, 1});
            }

            Material m_a, m_b;
            m_a.shader = &sh2;
            m_b.shader = &sh2;
            const float ca[4] = {0.2f, 0.3f, 0.4f, 1.0f};
            const float cb[4] = {0.8f, 0.7f, 0.6f, 1.0f};
            m_a.props.set_vector(p_col, ca);
            m_a.props.set_texture(p_main, &t_main);
            m_b.props.set_vector(p_col, cb);
            m_b.props.set_texture(p_main, &t_bump);

            // Disable go1/go2 from previous subtest so only our 4 meshes render.
            mr1.enabled = false;
            mr2.enabled = false;

            GameObject rgo[4], lgo2;
            Transform rtr[4], ltr2;
            MeshFilter rmf[4];
            MeshRenderer rmr[4];
            Light pt2;
            const float xs[4] = {-1.5f, -0.5f, 0.5f, 1.5f};
            for (int i = 0; i < 4; ++i) {
                rmf[i].shared_mesh = &mesh;
                rmr[i].push_shared_material((i == 3) ? &m_b : &m_a);
                rtr[i].local_position = {xs[i], 0.0f, 2.0f};
                if (i == 1) rtr[i].local_scale = {-1.0f, 1.0f, 1.0f};  // mirrored neg_det mid-run!
                rgo[i].add_component(&rtr[i]);
                rgo[i].add_component(&rmf[i]);
                rgo[i].add_component(&rmr[i]);
            }
            ltr2.local_position = {0.25f, 0.0f, 1.5f};
            pt2.type = Light::Point;
            pt2.range = 10.0f;
            pt2.intensity = 1.0f;
            pt2.culling_mask = ~0u;
            lgo2.add_component(&ltr2);
            lgo2.add_component(&pt2);
            note_light_changed();

            spy.reset_recording();
            render_camera_scene(&cam);
            // 4 ForwardBase + 4*2 ForwardAdd = 12 draws total.
            // ForwardBase: 4 tex batches, 4 frag CB binds.
            // ForwardAdd: 2 lights * 2 material runs (m_a has 3 meshes -> 1 tex batch; m_b has 1 mesh -> 1 tex batch)
            // = 4 tex batches (8 total), while continuation draws re-pass plan.borrowed_cbs (12 frag CB items)
            // so backends whose borrowed CB pointers expire after draw() (Vita GXM BorrowedGuard) keep valid CBs.
            expect_eq(spy.draws.size(), size_t(12), "fwdadd run fast: 4 Base + 8 Add draws across 2 lights");
            expect_eq(spy.tex_batch_calls, uint64_t(8),
                      "fwdadd run fast: 3-mesh m_a runs skip 4/6 ForwardAdd texture rebinds (4 Base + 4 Add runs = 8)");
            expect_eq(spy.cb_frag_items, uint64_t(12),
                      "fwdadd run fast: continuation draws re-pass borrowed Fragment CBs for GXM BorrowedGuard safety");
            if (spy.draws.size() == 12) {
                // Verify every ForwardAdd draw carries the right material texture, _Color, object X translation, and front_ccw!
                int seen_neg_det_add = 0;
                int seen_pos_det_add = 0;
                int ma_add_order_ok = 0;
                for (size_t di = 4; di < 12; ++di) {
                    const auto& d = spy.draws[di];
                    expect(d.ps == ps_run_add.get(), "fwdadd run fast: deferred draw is ForwardAdd");
                    const float cr = read_f32(d.cbs.at({int(gfx::Stage::Fragment), 0}), 0);
                    const float tx = read_f32(d.cbs.at({int(gfx::Stage::Vertex), 0}), 48);  // col 3, row 0 = m[12]
                    if (std::fabs(cr - 0.2f) < 1e-5f) {
                        expect(d.textures.at({int(gfx::Stage::Fragment), 0}) == t_main.tex.get(),
                               "fwdadd run fast: m_a continuation retains _MainTex");
                        if (std::fabs(tx - (-0.5f)) < 1e-4f) {
                            ++seen_neg_det_add;
                            // Camera into_texture=true XOR neg_det=true => front_ccw == false!
                            expect(!d.state.front_ccw, "fwdadd run fast: neg_det mesh mid-run flips front_ccw");
                        } else {
                            ++seen_pos_det_add;
                            expect(d.state.front_ccw, "fwdadd run fast: pos_det mesh keeps front_ccw=true");
                        }
                        ++ma_add_order_ok;
                    } else {
                        expect(std::fabs(cr - 0.8f) < 1e-5f && std::fabs(tx - 1.5f) < 1e-4f &&
                                   d.textures.at({int(gfx::Stage::Fragment), 0}) == t_bump.tex.get(),
                               "fwdadd run fast: m_b run binds its own _Color, translation, and _MainTex");
                    }
                }
                expect_eq(seen_neg_det_add, 2, "fwdadd run fast: mirrored mesh drawn in both light runs");
                expect_eq(seen_pos_det_add, 4, "fwdadd run fast: 2 pos_det m_a meshes drawn in both light runs");
                expect_eq(ma_add_order_ok, 6, "fwdadd run fast: all 6 m_a ForwardAdd draws verified");
            }
            mr1.enabled = true;
            mr2.enabled = true;
        }

        global_properties().erase(p_zw);
        global_properties().erase(p_unrel);
        detail::set_opaque_forward_add_batch_for_test(-1);
        detail::set_dynamic_batching_3d_for_test(-1);
        note_light_changed();
        rt.release();
    }
    set_device_for_test(nullptr);
    // Verify GXM SecondaryUpload direct-stream path (zero shadow copy for large palettes).
    {
        gfx::gxm::SecondaryUpload up;
        std::vector<uint8_t> pal(768, 0x5Au);
        up.assign_direct(pal.data(), pal.size());
        expect(up.bytes.empty(), "gxm secondary direct: skips CPU shadow copy");
        expect(up.payload_data() == pal.data() && up.payload_size() == pal.size(),
               "gxm secondary direct: exposes caller payload directly");
        expect(up.address == nullptr, "gxm secondary direct: invalidates prior ring address");

        gfx::gxm::SecondaryUpload peer;
        peer.assign_direct(pal.data(), pal.size());
        expect(up.same_payload(peer), "gxm secondary direct: matches identical stage payload");
        std::vector<uint8_t> pal2(768, 0xA5u);
        peer.assign_direct(pal2.data(), pal2.size());
        expect(!up.same_payload(peer), "gxm secondary direct: detects differing payload");

        const uint8_t small[48] = {1, 2, 3, 4};
        expect(up.assign(small, sizeof small), "gxm secondary direct->assign: switches cleanly to shadow copy");
        expect(up.payload_data() == up.bytes.data() && up.payload_size() == sizeof small,
               "gxm secondary assign: uses shadow buffer");
        expect(!up.assign(small, sizeof small), "gxm secondary assign: deduplicates unchanged small payload");
    }

    // TexPlan::SpriteMain inline Texture2D fast-path + single-slot last-texture cache:
    // verifies cache hit, atlas switch, sampler change invalidation, dirty / cold_evicted fallback,
    // null texture handling, and destroyed texture handling.
    {
        SpyDevice spy;
        set_device_for_test(&spy);

        Shader sh_sp;
        sh_sp.data = std::make_shared<ShaderData>();
        sh_sp.data->ok = true;
        SubShader sub;
        ShaderPass pass;
        pass.type = 0;
        ProgramVariant vs, ps;
        vs.materialized = true;
        vs.program = std::shared_ptr<gfx::Program>(spy.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
        CBLayout cb0;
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
        cb0.params.push_back(o2w);
        vs.cbs.push_back(cb0);
        ps.materialized = true;
        ps.program = std::shared_ptr<gfx::Program>(spy.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
        TexBinding tb;
        tb.prop = property_id("_MainTex");
        tb.name = "_MainTex";
        tb.slot = 0;
        tb.sampler_slot = 0;
        tb.dim = 2;
        ps.textures.push_back(tb);
        pass.vs.variants.push_back(std::move(vs));
        pass.ps.variants.push_back(std::move(ps));
        sub.passes.push_back(std::move(pass));
        sh_sp.data->subshaders.push_back(std::move(sub));

        Material mat_sp;
        mat_sp.shader = &sh_sp;

        auto* tex_a = new Texture2D();
        init_tex2d(*tex_a, 4, 4);
        tex_a->filter = 0;  // Point
        tex_a->wrap_u = 1;  // Clamp
        auto* tex_b = new Texture2D();
        init_tex2d(*tex_b, 4, 4);
        tex_b->filter = 1;  // Bilinear
        tex_b->wrap_u = 0;  // Repeat

        // Minimal valid DrawCall backed by a static dummy VB/IB.
        const float vdata[15] = {0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1};
        const uint16_t idata[3] = {0, 1, 2};
        auto vb = spy.create_buffer(gfx::BufferKind::Vertex, sizeof vdata, vdata, gfx::BufferUsage::Static);
        auto ib = spy.create_buffer(gfx::BufferKind::Index, sizeof idata, idata, gfx::BufferUsage::Static);
        static const gfx::VertexAttrib kAttribs[2] = {
            {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0},
            {gfx::Semantic::TexCoord, 0, gfx::AttribFormat::Float32, 2, 0, 12},
        };
        gfx::DrawCall call;
        call.streams[0] = {vb.get(), 20, 0};
        call.stream_count = 1;
        call.attribs = kAttribs;
        call.attrib_count = 2;
        call.index_buffer = ib.get();
        call.index32 = false;
        call.index_count = 3;
        call.topology = gfx::Topology::Triangles;

        // 1. First draw with tex_a populates SpriteMain single-slot cache; second draw hits cache.
        spy.reset_recording();
        tex_a->last_used_frame = 0;
        expect(submit_plain_sprite_draw(&mat_sp, tex_a, Matrix4::identity(), call, true),
               "SpriteMain: first draw with tex_a succeeds");
        expect(submit_plain_sprite_draw(&mat_sp, tex_a, Matrix4::identity(), call, true),
               "SpriteMain: second draw (cache hit) with tex_a succeeds");
        expect_eq(spy.draws.size(), size_t(2), "SpriteMain: recorded 2 draws for tex_a");
        if (spy.draws.size() == 2) {
            expect(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}) == tex_a->tex.get(),
                   "SpriteMain: draw 1 binds tex_a GPU texture");
            expect(spy.draws[1].textures.at({int(gfx::Stage::Fragment), 0}) == tex_a->tex.get(),
                   "SpriteMain: draw 2 (cache hit) binds tex_a GPU texture");
            expect(spy.draws[1].samplers.at({int(gfx::Stage::Fragment), 0}).filter == gfx::Filter::Point &&
                       spy.draws[1].samplers.at({int(gfx::Stage::Fragment), 0}).wrap_u == gfx::Wrap::Clamp,
                   "SpriteMain: draw 2 preserves tex_a sampler");
        }
        expect_eq(tex_a->last_used_frame, uint32_t(frame_number()) + 1u,
                  "SpriteMain: updates tex_a last_used_frame");

        // 2. Atlas switch to already-resident tex_b skips virtual gpu(), updates tex_b last_used_frame & sampler.
        spy.reset_recording();
        tex_b->last_used_frame = 0;
        expect(submit_plain_sprite_draw(&mat_sp, tex_b, Matrix4::identity(), call, true),
               "SpriteMain: atlas switch to tex_b succeeds");
        expect_eq(spy.draws.size(), size_t(1), "SpriteMain: recorded 1 draw for tex_b");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}) == tex_b->tex.get(),
                   "SpriteMain: atlas switch binds tex_b GPU texture");
            expect(spy.draws[0].samplers.at({int(gfx::Stage::Fragment), 0}).filter == gfx::Filter::Bilinear &&
                       spy.draws[0].samplers.at({int(gfx::Stage::Fragment), 0}).wrap_u == gfx::Wrap::Repeat,
                   "SpriteMain: atlas switch binds tex_b sampler");
        }
        expect_eq(tex_b->last_used_frame, uint32_t(frame_number()) + 1u,
                  "SpriteMain: atlas switch updates tex_b last_used_frame");

        // 3. Sampler change invalidation while tex_b is cached.
        tex_b->filter = 0;  // Point
        tex_b->wrap_u = 1;  // Clamp
        bump_texture_state_generation();
        spy.reset_recording();
        expect(submit_plain_sprite_draw(&mat_sp, tex_b, Matrix4::identity(), call, true),
               "SpriteMain: draw after sampler mutation succeeds");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].samplers.at({int(gfx::Stage::Fragment), 0}).filter == gfx::Filter::Point &&
                       spy.draws[0].samplers.at({int(gfx::Stage::Fragment), 0}).wrap_u == gfx::Wrap::Clamp,
                   "SpriteMain: sampler change invalidates cached sampler");
        }

        // 4. dirty = true forces fallback to virtual Texture2D::gpu() re-upload.
        std::unique_ptr<gfx::Texture> held_old_b = std::move(tex_b->tex);
        tex_b->dirty = true;
        spy.reset_recording();
        expect(submit_plain_sprite_draw(&mat_sp, tex_b, Matrix4::identity(), call, true),
               "SpriteMain: dirty texture fallback re-uploads cleanly");
        expect(!tex_b->dirty && tex_b->tex != nullptr, "SpriteMain: dirty fallback invoked Texture2D::gpu()");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}) == tex_b->tex.get() &&
                       tex_b->tex.get() != held_old_b.get(),
                   "SpriteMain: dirty fallback binds freshly uploaded GPU texture");
        }
        held_old_b.reset();

        // 5. cold_evicted = true (even with dirty == false and tex non-null) forces fallback to Texture2D::gpu(),
        //    which clears cold_evicted; and cold_evicted + dirty re-uploads a fresh GPU texture cleanly.
        tex_b->cold_evicted = true;
        spy.reset_recording();
        expect(submit_plain_sprite_draw(&mat_sp, tex_b, Matrix4::identity(), call, true),
               "SpriteMain: cold_evicted texture fallback succeeds");
        expect(!tex_b->cold_evicted && tex_b->tex != nullptr,
               "SpriteMain: cold_evicted flag alone forces Texture2D::gpu() fallback and clears cold_evicted");
        std::unique_ptr<gfx::Texture> held_pre_reupload = std::move(tex_b->tex);
        tex_b->dirty = true;
        tex_b->cold_evicted = true;
        spy.reset_recording();
        expect(submit_plain_sprite_draw(&mat_sp, tex_b, Matrix4::identity(), call, true),
               "SpriteMain: cold_evicted + dirty texture re-uploads cleanly");
        expect(!tex_b->cold_evicted && !tex_b->dirty && tex_b->tex != nullptr,
               "SpriteMain: cold_evicted + dirty fallback re-uploads and clears both flags");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}) == tex_b->tex.get() &&
                       tex_b->tex.get() != held_pre_reupload.get(),
                   "SpriteMain: cold_evicted + dirty fallback binds freshly uploaded GPU texture");
        }
        held_pre_reupload.reset();

        // 6. Null sprite_main_tex resolves to default texture + default sampler cleanly.
        spy.reset_recording();
        expect(submit_plain_sprite_draw(&mat_sp, nullptr, Matrix4::identity(), call, true),
               "SpriteMain: null sprite_main_tex draw succeeds");
        gfx::Texture* default_gpu = spy.draws.empty() ? nullptr : spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0});
        expect(default_gpu != nullptr && default_gpu != tex_a->tex.get() && default_gpu != tex_b->tex.get(),
               "SpriteMain: null sprite_main_tex binds shader default texture");

        // 7. Destroyed texture (previously cached in SpriteMain) falls back to default texture safely.
        expect(submit_plain_sprite_draw(&mat_sp, tex_a, Matrix4::identity(), call, true),
               "SpriteMain: re-cache tex_a before retiring");
        retire_object(tex_a);
        spy.reset_recording();
        expect(submit_plain_sprite_draw(&mat_sp, tex_a, Matrix4::identity(), call, true),
               "SpriteMain: destroyed sprite_main_tex draw succeeds");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].textures.at({int(gfx::Stage::Fragment), 0}) == default_gpu,
                   "SpriteMain: destroyed texture falls back to default GPU texture instead of cached stale pointer");
        }

        set_device_for_test(nullptr);
        retire_object(tex_b);
        flush_graveyard();
    }

    return radical::test::summary("render_hotpath");
}
