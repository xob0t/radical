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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

    void reset_recording() {
        cur_cbs.clear();
        cur_cb_vers.clear();
        cur_tex.clear();
        cur_smp.clear();
        draws.clear();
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
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override {
        cur_tex[{int(stage), slot}] = t;
    }
    void set_sampler(gfx::Stage stage, int slot, const gfx::Sampler& s) override {
        cur_smp[{int(stage), slot}] = s;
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
        if (bench) ++submitted;
        else record_draw(c, 0);
    }
    void draw_indexed_ranges(const gfx::DrawCall& c, const gfx::DrawIndexRange*, size_t count) override {
        record_draw(c, count);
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

            // Exercise both layout changes and warm geometry hits in the same scene scratch.
            detail::MeshCall mc;
            TestBuffer vb;
            const gfx::VertexStream skinned{&vb, sizeof(SkinnedVertex), 64};
            const gfx::UniformBufferBinding palette{gfx::Stage::Vertex, 0, color, sizeof color};
            for (bool skin : {true, true, false, false}) {
                mc.call.uniform_buffers = &palette;
                detail::submit_mesh_draw_cached(mc, &mesh, 0, world, &mat, skin ? nullptr : &mpb, nullptr,
                                                skin ? &skinned : nullptr, nullptr, detail::TransformWorldCache::kInvalid);
                expect(mc.call.stream_count == (skin ? 1 : 2) && (mc.call.streams[0].buffer == &vb) == skin &&
                       mc.call.attribs[1].stream == (skin ? 0 : 1) && !mc.call.uniform_buffers,
                       "scene scratch uses only the current mesh streams, attributes and bindings");
                if (!skin) expect(same_recorded_draw(spy.draws[1], spy.draws.back(), "scene scratch"),
                                  "rigid draw restores the material override after a skinned draw");
            }
        }
        spy.bench = true;
        spy.submitted = 0;
        radical::test::draw_bench(reflect ? "forward reflected" : "forward full", 300000, [&](int i) {
            world.m[12] = float(i);
            submit_mesh_draw(&mesh, 0, world, &mat, nullptr);
            return spy.submitted;
        });
        if (reflect) {
            detail::MeshCall mc;
            for (bool overrides : {false, true}) {
                spy.submitted = 0;
                radical::test::draw_bench(overrides ? "scene reflected MPB" : "scene reflected", 300000, [&](int i) {
                    world.m[12] = float(i);
                    detail::submit_mesh_draw_cached(mc, &mesh, 0, world, &mat, overrides ? &mpb : nullptr,
                                                    nullptr, nullptr, nullptr, detail::TransformWorldCache::kInvalid);
                    return spy.submitted;
                });
            }
        }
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

}  // namespace

int main() {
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

    set_device_for_test(nullptr);
    return radical::test::summary("render_hotpath");
}
