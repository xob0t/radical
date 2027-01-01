// Unit tests for opt-in opaque ForwardBase/ForwardAdd de-interleaving (RADICAL_OPAQUE_FWDADD_BATCH=1),
// with_default_normals fast path, and opaque static-batch scan skipping:
// 1. RADICAL_OPAQUE_FWDADD_BATCH defaults to OFF (interleaved) when unset.
// 2. Opaque lit meshes sharing materials with 2 point lights (different scissor rects) emit all
//    ForwardBase passes consecutively followed by ForwardAdd passes grouped by (light_index, vs, ps, material),
//    with exact 4-lane vector uniforms (rows=4, cols=1) and bit-identical CB bytes, textures, samplers,
//    pipeline state, and scissor rects vs interleaved mode.
// 3. Multiple lights with distinct scissor rects + a directional ForwardAdd light switch scissor rects
//    once per light group and cleanly disable scissor afterward.
// 4. Non-deferrable barriers & tightened depth/coverage compatibility guards (transparents, zwrite=false,
//    stencil, GrabPass, MaterialPropertyBlock, non-additive ForwardAdd blend, ForwardAdd zwrite=true,
//    ColorMask 0, mismatched cull/depth_clip/depth_bias, non-Equal/LEqual ForwardAdd ztest, and
//    fragment writes_depth / SV_Depth on both ordinary and lightmapped paths) flush cleanly.
// 5. Color-only RenderTexture (depth_format = fmt::None) never defers ForwardAdd even when
//    RADICAL_OPAQUE_FWDADD_BATCH=1, preventing light bleed across overwritten pixels.
// 6. Deterministic software reversed-Z depth/blend/scissor framebuffer parity across non-coplanar
//    front-to-back & back-to-front opaque meshes, mixed color masks, and depthless target bypass.
// 7. Lightmapped opaque lit meshes (LIGHTMAP_ON + realtime point lights) batch ForwardAdd cleanly
//    alongside non-lightmapped opaque lit meshes.
// 8. with_default_normals fast path: Mesh::geometry sets present_semantics accurately and skips
//    unnecessary constant streams.
// 9. Static-batch scan skip when batch_count == 0, full coalescing when batch_count > 0, and
//    invalidation when SetStaticBatchInfo runs during OnPreRender callbacks.
// 10. SkinnedMeshRenderer opaque lit draws preserve distinct transient VB slices across deferred Add.
#include "draw_bench.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/env_switch.h"
#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/geometry_pool.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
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

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct RecordedDraw {
    std::vector<Vector4> palette;
    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    gfx::PipelineState state{};
    gfx::Viewport scissor{};
    bool has_depth = true;
    int stream_count = 0;
    gfx::VertexStream streams[16]{};
    int attrib_count = 0;
    std::vector<gfx::VertexAttrib> attribs;
    gfx::Buffer* index_buffer = nullptr;
    bool index32 = false;
    uint32_t index_count = 0;
    uint32_t instance_count = 1;
    uint32_t first_index = 0;
    int32_t base_vertex = 0;
    std::vector<gfx::DrawIndexRange> ranges;
    std::map<std::pair<int, int>, std::vector<uint8_t>> cbs;
    std::map<std::pair<int, int>, uint64_t> cb_vers;
    std::map<std::pair<int, int>, gfx::Texture*> textures;
    std::map<std::pair<int, int>, gfx::Sampler> samplers;
    int tex_binds_before = 0;
    size_t range_count = 0;
    uint32_t total_indices = 0;
};

struct SpyDevice final : gfx::Device {
    std::map<std::pair<int, int>, std::vector<uint8_t>> cur_cbs;
    std::map<std::pair<int, int>, gfx::Texture*> cur_tex;
    std::map<std::pair<int, int>, gfx::Sampler> cur_smp;
    gfx::Viewport cur_scissor{};
    bool cur_has_depth = true;
    int set_scissor_calls = 0;
    int set_texture_calls = 0;
    int create_buffer_calls = 0;
    int grab_copies = 0;
    std::vector<std::string> events;
    std::vector<RecordedDraw> draws;
    bool supports_grab = true;
    bool allow_instancing = false;
    // Mirrors Vita GxmDevice::BorrowedGuard: clears borrowed CB slots and versions after every draw.
    bool expire_borrowed_after_draw = false;
    std::map<std::pair<int, int>, bool> borrowed_cb_slots;
    std::map<std::pair<int, int>, uint64_t> cur_cb_vers;
    bool supports_uniform_buffers() const override { return true; }
    bool supports_instancing() const override { return allow_instancing; }

    void reset_recording() {
        cur_cbs.clear();
        cur_cb_vers.clear();
        borrowed_cb_slots.clear();
        cur_tex.clear();
        cur_smp.clear();
        cur_scissor = {};
        set_scissor_calls = 0;
        set_texture_calls = 0;
        grab_copies = 0;
        events.clear();
        draws.clear();
        last_partial_input_ranges = 0;
    }

    bool grabs() const override { return supports_grab; }

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    std::unique_ptr<gfx::Texture> create_depth_cube(int size) override {
        gfx::TextureDesc d{};
        d.width = d.height = size;
        return create_texture(d, nullptr, 0);
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        ++create_buffer_calls;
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
    void set_render_target(gfx::Texture* color, gfx::Texture* depth) override {
        // Matches D3D11/GXM: backbuffer (both null) has a depth buffer; offscreen RT has depth iff depth != nullptr.
        cur_has_depth = (!color && !depth) || (depth != nullptr);
    }
    void target_size(int& w, int& h) const override { w = 128; h = 128; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport& v) override {
        cur_scissor = v;
        ++set_scissor_calls;
    }
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    bool bench = false;
    unsigned submitted = 0;
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (bench) return;
        const auto* bytes = static_cast<const uint8_t*>(data);
        cur_cbs[{int(stage), slot}].assign(bytes, bytes + size);
        cur_cb_vers[{int(stage), slot}] = 0;
        borrowed_cb_slots[{int(stage), slot}] = false;
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t ver) override {
        if (bench) return;
        const auto* bytes = static_cast<const uint8_t*>(data);
        cur_cbs[{int(stage), slot}].assign(bytes, bytes + size);
        cur_cb_vers[{int(stage), slot}] = ver;
        borrowed_cb_slots[{int(stage), slot}] = false;
    }
    void set_constants_borrowed(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t ver) override {
        if (bench) return;
        const auto* bytes = static_cast<const uint8_t*>(data);
        cur_cbs[{int(stage), slot}].assign(bytes, bytes + size);
        cur_cb_vers[{int(stage), slot}] = ver;
        borrowed_cb_slots[{int(stage), slot}] = true;
    }
    void set_constants_borrowed_batch(const BorrowedCB* cbs, size_t count) override {
        for (size_t i = 0; i < count; ++i) {
            set_constants_borrowed(cbs[i].stage, cbs[i].slot, cbs[i].data, cbs[i].size, cbs[i].version);
        }
    }
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override {
        cur_tex[{int(stage), slot}] = t;
        ++set_texture_calls;
    }
    void set_sampler(gfx::Stage stage, int slot, const gfx::Sampler& s) override { cur_smp[{int(stage), slot}] = s; }

    void record_draw(const gfx::DrawCall& c, const gfx::DrawIndexRange* ranges, size_t range_count) {
        if (bench) {
            ++submitted;
            return;
        }
        RecordedDraw rd;
        rd.vs = c.vs;
        rd.ps = c.ps;
        expect(!c.vertex_source, "vertex source resolved before draw");
        if (auto* b = c.uniform_buffers) {
            expect(b->stage == gfx::Stage::Vertex && b->slot == 0 && b->size == 96, "two-bone compact palette");
            const auto* rows = static_cast<const Vector4*>(b->data);
            rd.palette.assign(rows, rows + b->size / sizeof(Vector4));
        }
        rd.state = c.state;
        rd.scissor = cur_scissor;
        rd.has_depth = cur_has_depth;
        rd.stream_count = c.stream_count;
        for (int i = 0; i < std::clamp(c.stream_count, 0, 16); ++i) rd.streams[i] = c.streams[i];
        rd.attrib_count = c.attrib_count;
        if (c.attribs && c.attrib_count > 0) rd.attribs.assign(c.attribs, c.attribs + c.attrib_count);
        rd.index_buffer = c.index_buffer;
        rd.index32 = c.index32;
        rd.index_count = c.index_count;
        rd.instance_count = c.instance_count;
        rd.first_index = c.first_index;
        rd.base_vertex = c.base_vertex;
        if (ranges && range_count > 0) rd.ranges.assign(ranges, ranges + range_count);
        rd.cbs = cur_cbs;
        rd.cb_vers = cur_cb_vers;
        rd.textures = cur_tex;
        rd.samplers = cur_smp;
        rd.tex_binds_before = set_texture_calls;
        rd.range_count = range_count;
        if (ranges && range_count > 0) {
            for (size_t i = 0; i < range_count; ++i) rd.total_indices += ranges[i].index_count;
        } else {
            rd.total_indices = c.index_count;
        }
        draws.push_back(std::move(rd));
        events.push_back(c.ps ? c.ps->debug_name : "draw");
        if (expire_borrowed_after_draw) {
            for (auto& kv : borrowed_cb_slots) {
                if (!kv.second) continue;
                kv.second = false;
                cur_cbs[kv.first].clear();
                cur_cb_vers[kv.first] = 0;
            }
        }
    }
    bool reject_base_draw = false;
    bool fail_partial_range = false;
    size_t last_partial_input_ranges = 0;
    static bool is_base_ps(const gfx::DrawCall& c) {
        return c.ps && (c.ps->debug_name.find(":Base") != std::string::npos ||
                        c.ps->debug_name.find(":LmBase") != std::string::npos);
    }
    void draw(const gfx::DrawCall& c) override {
        if (reject_base_draw && is_base_ps(c)) return;
        record_draw(c, nullptr, 0);
    }
    bool draw_checked(const gfx::DrawCall& c) override {
        if (reject_base_draw && is_base_ps(c)) return false;
        record_draw(c, nullptr, 0);
        return true;
    }
    bool draw_indexed_ranges(const gfx::DrawCall& c, const gfx::DrawIndexRange* ranges, size_t count) override {
        if (!ranges || !count) return false;
        const bool is_base = is_base_ps(c);
        if (reject_base_draw && is_base) return false;
        if (fail_partial_range && is_base) {
            last_partial_input_ranges = count;
            if (count >= 2) {
                // Simulate partial range submission (first range succeeds, second sceGxmDraw fails):
                // must return false so ForwardAdd suppression does not assume complete depth coverage!
                record_draw(c, ranges, 1);
                return false;
            }
        }
        record_draw(c, ranges, count);
        return true;
    }
    void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {
        ++grab_copies;
        events.push_back("grab");
    }
    bool copy_backbuffer(gfx::Texture*) override {
        ++grab_copies;
        events.push_back("grab");
        return true;
    }
};

struct ObjectJanitor {
    std::vector<Object*> objs;
    template <class T>
    T* track(T* o) {
        objs.push_back(o);
        return o;
    }
    ~ObjectJanitor() {
        for (Object* o : objs) retire_object(o);
        flush_graveyard();
        note_light_changed();
        begin_camera_lighting();
    }
};

CBParam make_mat4_param(const char* name, int offset) {
    CBParam p;
    p.prop = property_id(name);
    p.name = name;
    p.offset = offset;
    p.matrix = true;
    p.rows = 4;
    p.columns = 4;
    return p;
}

CBParam make_vec4_param(const char* name, int offset) {
    CBParam p;
    p.prop = property_id(name);
    p.name = name;
    p.offset = offset;
    p.rows = 4;
    p.columns = 1;
    return p;
}

struct LitShaderSpec {
    std::string name = "Test/OpaqueLit";
    int render_queue = 2000;
    bool base_zwrite = true;
    uint8_t base_ztest = 4;   // ShaderLab LEqual -> reversed-Z 7
    uint8_t base_cull = 2;    // Back
    bool base_zclip = true;
    float base_offset_factor = 0.0f;
    float base_offset_units = 0.0f;
    bool base_writes_depth = false;
    bool base_may_discard = true;
    uint8_t base_src = 1;     // One
    uint8_t base_dst = 0;     // Zero
    uint8_t base_col_mask = 15;
    bool base_stencil = false;
    bool has_add_pass = true;
    bool add_zwrite = false;
    uint8_t add_ztest = 4;    // ShaderLab LEqual -> reversed-Z 7
    uint8_t add_cull = 2;     // Back
    bool add_zclip = true;
    float add_offset_factor = 0.0f;
    float add_offset_units = 0.0f;
    bool add_writes_depth = false;
    uint8_t add_src = 1;      // One
    uint8_t add_dst = 1;      // One
    uint8_t add_col_mask = 15;
    bool add_stencil = false;
    bool has_grab_pass = false;
    bool shadow_variants = false;
    bool support_lightmap = false;
    bool share_vs = false;
    std::vector<gfx::ProgramInput> vs_inputs;
};

LitShaderSpec make_spec(const char* name, int queue = 2000) {
    LitShaderSpec s;
    s.name = name;
    s.render_queue = queue;
    return s;
}

Shader* make_test_shader(SpyDevice& dev, ObjectJanitor& j, const LitShaderSpec& spec) {
    auto* sh = j.track(new Shader());
    sh->data = std::make_shared<ShaderData>();
    sh->data->name = spec.name;
    sh->data->render_queue = spec.render_queue;
    auto kw_index = [&](const char* k) -> uint16_t {
        for (size_t i = 0; i < sh->data->keyword_names.size(); ++i)
            if (sh->data->keyword_names[i] == k) return uint16_t(i);
        sh->data->keyword_names.emplace_back(k);
        return uint16_t(sh->data->keyword_names.size() - 1);
    };
    const uint16_t kDir = kw_index("DIRECTIONAL");
    const uint16_t kPoint = kw_index("POINT");
    const uint16_t kSpot = kw_index("SPOT");
    const uint16_t kLm = kw_index("LIGHTMAP_ON");

    SubShader sub;
    if (spec.has_grab_pass) {
        ShaderPass gp;
        gp.type = 2;
        gp.grab_name = "_GrabTexture";
        sub.passes.push_back(std::move(gp));
    }

    std::shared_ptr<gfx::Program> shared_vs_prog;
    auto make_vs = [&](const std::string& label, std::vector<uint16_t> kws) {
        ProgramVariant vs;
        vs.materialized = true;
        vs.keywords = std::move(kws);
        if (spec.share_vs && shared_vs_prog) {
            vs.program = shared_vs_prog;
        } else {
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs.program->debug_name = label;
            vs.program->inputs = spec.vs_inputs;
            if (spec.share_vs) shared_vs_prog = vs.program;
        }
        CBLayout cb0;
        cb0.slot = 0;
        cb0.size = 64;
        cb0.params.push_back(make_mat4_param("unity_ObjectToWorld", 0));
        vs.cbs.push_back(std::move(cb0));
        return vs;
    };

    auto make_ps = [&](const std::string& label, std::vector<uint16_t> kws, bool reads_light, bool reads_lm,
                       bool writes_depth) {
        ProgramVariant ps;
        ps.materialized = true;
        ps.keywords = std::move(kws);
        ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
        ps.program->debug_name = label;
        ps.program->writes_depth = writes_depth;
        CBLayout cb0;
        cb0.slot = 0;
        cb0.size = 64;
        cb0.params.push_back(make_vec4_param("_Color", 0));
        if (reads_light) {
            cb0.params.push_back(make_vec4_param("_WorldSpaceLightPos0", 16));
            cb0.params.push_back(make_vec4_param("_LightColor0", 32));
        }
        if (reads_lm) {
            cb0.params.push_back(make_vec4_param("unity_LightmapST", 48));
            TexBinding tb;
            tb.prop = property_id("unity_Lightmap");
            tb.slot = 1;
            tb.sampler_slot = 1;
            ps.textures.push_back(tb);
        }
        ps.cbs.push_back(std::move(cb0));
        if (reads_light) {
            TexBinding lt;
            lt.prop = property_id("_LightTexture0");
            lt.slot = 0;
            lt.sampler_slot = 0;
            ps.textures.push_back(lt);
        }
        return ps;
    };

    // Pass 0: ForwardBase (or Unlit when !has_add_pass and name starts with Unlit).
    {
        ShaderPass base;
        base.type = 0;
        const bool is_lit = spec.has_add_pass || spec.support_lightmap;
        if (is_lit) base.tags["LightMode"] = "ForwardBase";
        base.state.zwrite.value = spec.base_zwrite ? 1.0f : 0.0f;
        base.state.ztest.value = float(spec.base_ztest);
        base.state.cull.value = float(spec.base_cull);
        base.state.zclip.value = spec.base_zclip ? 1.0f : 0.0f;
        base.state.offset_factor.value = spec.base_offset_factor;
        base.state.offset_units.value = spec.base_offset_units;
        base.state.src.value = float(spec.base_src);
        base.state.dst.value = float(spec.base_dst);
        base.state.src_alpha.value = float(spec.base_src);
        base.state.dst_alpha.value = float(spec.base_dst);
        base.state.col_mask.value = float(spec.base_col_mask);
        if (spec.base_stencil) {
            base.state.has_stencil = true;
            base.state.stencil_ref.value = 1.0f;
            base.state.stencil_op.comp.value = 3.0f;  // Equal
            base.state.stencil_op.pass.value = 2.0f;  // Replace
        }
        base.vs.variants.push_back(make_vs(spec.name + ":BaseVS", is_lit ? std::vector<uint16_t>{kDir} : std::vector<uint16_t>{}));
        auto base_pv = make_ps(spec.name + ":Base", is_lit ? std::vector<uint16_t>{kDir} : std::vector<uint16_t>{},
                               is_lit, false, spec.base_writes_depth);
        base_pv.program->may_discard = spec.base_may_discard;
        base.ps.variants.push_back(std::move(base_pv));
        if (spec.support_lightmap) {
            base.vs.variants.push_back(make_vs(spec.name + ":LmBaseVS", {kDir, kLm}));
            auto lm_pv = make_ps(spec.name + ":LmBase", {kDir, kLm}, true, true, spec.base_writes_depth);
            lm_pv.program->may_discard = spec.base_may_discard;
            base.ps.variants.push_back(std::move(lm_pv));
        }
        sub.passes.push_back(std::move(base));
    }

    if (spec.has_add_pass) {
        ShaderPass add;
        add.type = 0;
        add.tags["LightMode"] = "ForwardAdd";
        add.state.zwrite.value = spec.add_zwrite ? 1.0f : 0.0f;
        add.state.ztest.value = float(spec.add_ztest);
        add.state.cull.value = float(spec.add_cull);
        add.state.zclip.value = spec.add_zclip ? 1.0f : 0.0f;
        add.state.offset_factor.value = spec.add_offset_factor;
        add.state.offset_units.value = spec.add_offset_units;
        add.state.src.value = float(spec.add_src);
        add.state.dst.value = float(spec.add_dst);
        add.state.src_alpha.value = float(spec.add_src);
        add.state.dst_alpha.value = float(spec.add_dst);
        add.state.col_mask.value = float(spec.add_col_mask);
        if (spec.add_stencil) {
            add.state.has_stencil = true;
            add.state.stencil_ref.value = 1.0f;
            add.state.stencil_op.comp.value = 8.0f;  // Always
            add.state.stencil_op.zfail.value = 2.0f; // Replace on depth fail!
        }
        add.vs.variants.push_back(make_vs(spec.name + ":AddPointVS", {kPoint}));
        add.ps.variants.push_back(make_ps(spec.name + ":AddPoint", {kPoint}, true, false, spec.add_writes_depth));
        add.vs.variants.push_back(make_vs(spec.name + ":AddDirVS", {kDir}));
        add.ps.variants.push_back(make_ps(spec.name + ":AddDir", {kDir}, true, false, spec.add_writes_depth));
        add.vs.variants.push_back(make_vs(spec.name + ":AddSpotVS", {kSpot}));
        add.ps.variants.push_back(make_ps(spec.name + ":AddSpot", {kSpot}, true, false, spec.add_writes_depth));
        if (spec.shadow_variants) {
            auto shadow = [&](const std::string& name, uint16_t light, const char* keyword) {
                const auto k = kw_index(keyword);
                add.vs.variants.push_back(make_vs(spec.name + name + "VS", {light, k}));
                add.ps.variants.push_back(make_ps(spec.name + name, {light, k}, true, false, false));
            };
            shadow(":AddPointShadow", kPoint, "SHADOWS_CUBE");
            shadow(":AddSpotShadow", kSpot, "SHADOWS_DEPTH");
        }
        sub.passes.push_back(std::move(add));
    }

    sh->data->subshaders.push_back(std::move(sub));
    return sh;
}

Mesh* make_mesh(ObjectJanitor& j, bool with_normal, bool with_tangent, int submeshes = 1) {
    auto* mesh = j.track(new Mesh());
    std::vector<Vector3> pos;
    std::vector<Vector3> nrm;
    std::vector<Vector4> tan;
    for (int s = 0; s < submeshes; ++s) {
        const float ox = float(s) * 0.2f;
        pos.push_back({ox - 0.5f, -0.5f, 0.0f});
        pos.push_back({ox + 0.5f, -0.5f, 0.0f});
        pos.push_back({ox, 0.5f, 0.0f});
        nrm.push_back({0.0f, 0.0f, -1.0f});
        nrm.push_back({0.0f, 0.0f, -1.0f});
        nrm.push_back({0.0f, 0.0f, -1.0f});
        tan.push_back({1.0f, 0.0f, 0.0f, 1.0f});
        tan.push_back({1.0f, 0.0f, 0.0f, 1.0f});
        tan.push_back({1.0f, 0.0f, 0.0f, 1.0f});
    }
    const int nv = submeshes * 3;
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), nv, true);
    if (with_normal)
        mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), nv, false);
    if (with_tangent)
        mesh->set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tan.data()), nv, false);
    mesh->set_submesh_count(submeshes);
    for (int s = 0; s < submeshes; ++s) {
        const uint32_t idx[3] = {uint32_t(s * 3 + 0), uint32_t(s * 3 + 1), uint32_t(s * 3 + 2)};
        mesh->set_indices(s, 0, idx, 3, true, 0);
    }
    return mesh;
}

MeshRenderer* add_mesh_object(ObjectJanitor& j, Mesh* mesh, Material* mat, Vector3 pos) {
    auto* go = j.track(new GameObject());
    auto* tr = j.track(new Transform());
    tr->local_position = pos;
    go->add_component(tr);
    auto* mf = j.track(new MeshFilter());
    mf->shared_mesh = mesh;
    go->add_component(mf);
    auto* mr = j.track(new MeshRenderer());
    mr->set_shared_material(0, mat);
    go->add_component(mr);
    return mr;
}

Light* add_light(ObjectJanitor& j, Light::Type type, Vector3 pos, float range, Color col, float intensity = 1.0f) {
    auto* go = j.track(new GameObject());
    auto* tr = j.track(new Transform());
    tr->local_position = pos;
    go->add_component(tr);
    auto* l = j.track(new Light());
    l->type = type;
    l->range = range;
    l->color = col;
    l->intensity = intensity;
    l->render_mode = Light::ForcePixel;
    go->add_component(l);
    return l;
}

Camera* make_ortho_camera(ObjectJanitor& j, float ortho_size = 10.0f,
                          int32_t depth_format = fmt::D24_UNorm_S8_UInt) {
    auto* rt = j.track(new RenderTexture());
    rt->width = 128;
    rt->height = 128;
    rt->color_format = fmt::R8G8B8A8_UNorm;
    rt->depth_format = depth_format;
    rt->create();

    auto* go = j.track(new GameObject());
    auto* tr = j.track(new Transform());
    tr->local_position = {0.0f, 0.0f, -10.0f};
    go->add_component(tr);
    auto* cam = j.track(new Camera());
    cam->target_texture = rt;
    cam->rendering_path = 1;  // Forward
    cam->orthographic = true;
    cam->orthographic_size = ortho_size;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    go->add_component(cam);
    return cam;
}

Material* make_material(ObjectJanitor& j, Shader* sh, Color c, int queue = -1) {
    auto* m = j.track(new Material());
    m->shader = sh;
    m->render_queue = queue;
    const float v[4] = {c.r, c.g, c.b, c.a};
    m->props.set_vector(property_id("_Color"), v);
    return m;
}

float read_f32(const std::vector<uint8_t>& buf, size_t off) {
    float v = 0.0f;
    if (off + 4 <= buf.size()) std::memcpy(&v, buf.data() + off, 4);
    return v;
}

bool same_viewport(const gfx::Viewport& a, const gfx::Viewport& b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

bool same_state(const gfx::PipelineState& a, const gfx::PipelineState& b) {
    return a.blend.src == b.blend.src && a.blend.dst == b.blend.dst && a.blend.src_alpha == b.blend.src_alpha &&
           a.blend.dst_alpha == b.blend.dst_alpha && a.blend.op == b.blend.op &&
           a.blend.op_alpha == b.blend.op_alpha && a.blend.write_mask == b.blend.write_mask &&
           a.ztest == b.ztest && a.zwrite == b.zwrite && a.cull == b.cull && a.front_ccw == b.front_ccw &&
           a.scissor == b.scissor && a.stencil.enabled == b.stencil.enabled;
}

// Canonical identity of one recorded draw: (world translation X, ps debug_name, light color R, light color G).
std::string draw_signature(const RecordedDraw& d) {
    char buf[160];
    float wx = 0.0f, lr = 0.0f, lg = 0.0f;
    if (auto it = d.cbs.find({int(gfx::Stage::Vertex), 0}); it != d.cbs.end()) wx = read_f32(it->second, 48);
    if (auto it = d.cbs.find({int(gfx::Stage::Fragment), 0}); it != d.cbs.end()) {
        lr = read_f32(it->second, 32);
        lg = read_f32(it->second, 36);
    }
    std::snprintf(buf, sizeof(buf), "%s|x=%.2f|l=%.2f,%.2f", d.ps ? d.ps->debug_name.c_str() : "?", wx, lr, lg);
    return buf;
}

void prepare_camera_render(Camera* cam) {
    note_light_changed();
    begin_camera_lighting();
    (void)cam;
}

// Deterministic software reversed-Z depth/blend/scissor framebuffer reference model over RecordedDraw.
struct SoftwareFramebuffer {
    static constexpr int kW = 128;
    static constexpr int kH = 128;
    std::vector<float> rgba;   // kW * kH * 4
    std::vector<float> depth;  // kW * kH (reversed-Z: cleared to 0.0f)
    int shaded_pixels = 0;

    SoftwareFramebuffer() : rgba(size_t(kW * kH * 4), 0.0f), depth(size_t(kW * kH), 0.0f) {}

    bool equals(const SoftwareFramebuffer& o) const { return rgba == o.rgba && depth == o.depth; }
};

bool depth_compare_pass(uint8_t func, float src_z, float dst_z) {
    switch (func) {
        case 1: return false;             // Never
        case 2: return src_z < dst_z;     // Less
        case 3: return src_z == dst_z;    // Equal
        case 4: return src_z <= dst_z;    // LEqual
        case 5: return src_z > dst_z;     // Greater
        case 6: return src_z != dst_z;    // NotEqual
        case 7: return src_z >= dst_z;    // GEqual
        default: return true;             // Disabled (0) / Always (8)
    }
}

float blend_factor_val(uint8_t mode, float sc, float sa, float dc, float da) {
    switch (mode) {
        case 0: return 0.0f;          // Zero
        case 1: return 1.0f;          // One
        case 2: return dc;            // DstColor
        case 3: return sc;            // SrcColor
        case 4: return 1.0f - dc;     // OneMinusDstColor
        case 5: return sa;            // SrcAlpha
        case 6: return 1.0f - sc;     // OneMinusSrcColor
        case 7: return da;            // DstAlpha
        case 8: return 1.0f - da;     // OneMinusDstAlpha
        case 10: return 1.0f - sa;    // OneMinusSrcAlpha
        default: return 1.0f;
    }
}

float apply_blend_op(uint8_t op, float s, float d) {
    switch (op) {
        case 1: return s - d;                 // Subtract
        case 2: return d - s;                 // ReverseSubtract
        case 3: return std::min(s, d);        // Min
        case 4: return std::max(s, d);        // Max
        default: return s + d;                // Add
    }
}

SoftwareFramebuffer rasterize_recorded_draws(const std::vector<RecordedDraw>& draws, float ortho_size = 10.0f,
                                             float cam_z = -10.0f, float near_clip = 0.1f, float far_clip = 100.0f) {
    SoftwareFramebuffer fb;
    for (const RecordedDraw& d : draws) {
        if (d.stream_count <= 0 || !d.streams[0].buffer || !d.index_buffer) continue;
        const auto* vb = static_cast<const TestBuffer*>(d.streams[0].buffer);
        const auto* ib = static_cast<const TestBuffer*>(d.index_buffer);
        const uint32_t stride = d.streams[0].stride ? d.streams[0].stride : 12u;
        const uint32_t vb_off = d.streams[0].offset;

        Matrix4 world = Matrix4::identity();
        if (auto it = d.cbs.find({int(gfx::Stage::Vertex), 0}); it != d.cbs.end() && it->second.size() >= 64) {
            std::memcpy(world.m, it->second.data(), 64);
        }
        float col[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        float lcol[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        if (auto it = d.cbs.find({int(gfx::Stage::Fragment), 0}); it != d.cbs.end()) {
            for (int c = 0; c < 4; ++c) col[c] = read_f32(it->second, size_t(c * 4));
            for (int c = 0; c < 4; ++c) lcol[c] = read_f32(it->second, 32u + size_t(c * 4));
        }
        const bool is_add = d.ps && d.ps->debug_name.find(":Add") != std::string::npos;
        float frag[4];
        for (int c = 0; c < 4; ++c) frag[c] = is_add ? (col[c] * lcol[c]) : col[c];

        std::vector<gfx::DrawIndexRange> ranges = d.ranges;
        if (ranges.empty()) ranges.push_back({d.first_index, d.index_count});

        auto fetch_vertex = [&](uint32_t idx, float& sx, float& sy, float& sz) {
            const int32_t vi = int32_t(idx) + d.base_vertex;
            const size_t off = size_t(vb_off) + size_t(vi) * stride;
            float p[3] = {0, 0, 0};
            if (off + 12 <= vb->data.size()) std::memcpy(p, vb->data.data() + off, 12);
            const Vector3 wp = world.point({p[0], p[1], p[2]});
            const float x_ndc = wp.x / ortho_size;
            const float y_ndc = wp.y / ortho_size;
            const float z_cam = wp.z - cam_z;
            sx = (0.5f + 0.5f * x_ndc) * float(SoftwareFramebuffer::kW);
            sy = (0.5f + 0.5f * y_ndc) * float(SoftwareFramebuffer::kH);
            sz = (far_clip - z_cam) / (far_clip - near_clip);  // reversed-Z in [0, 1]
        };

        const int clip_x0 = d.state.scissor ? std::max(0, d.scissor.x) : 0;
        const int clip_y0 = d.state.scissor ? std::max(0, d.scissor.y) : 0;
        const int clip_x1 = d.state.scissor ? std::min(SoftwareFramebuffer::kW, d.scissor.x + d.scissor.width)
                                            : SoftwareFramebuffer::kW;
        const int clip_y1 = d.state.scissor ? std::min(SoftwareFramebuffer::kH, d.scissor.y + d.scissor.height)
                                            : SoftwareFramebuffer::kH;

        for (const gfx::DrawIndexRange& r : ranges) {
            for (uint32_t t = 0; t + 2 < r.index_count; t += 3) {
                uint32_t idx[3] = {};
                for (int k = 0; k < 3; ++k) {
                    const uint32_t ii = r.first_index + t + uint32_t(k);
                    if (d.index32) {
                        std::memcpy(&idx[k], ib->data.data() + size_t(ii) * 4, 4);
                    } else {
                        uint16_t v16 = 0;
                        std::memcpy(&v16, ib->data.data() + size_t(ii) * 2, 2);
                        idx[k] = v16;
                    }
                }
                float x0, y0, z0, x1, y1, z1, x2, y2, z2;
                fetch_vertex(idx[0], x0, y0, z0);
                fetch_vertex(idx[1], x1, y1, z1);
                fetch_vertex(idx[2], x2, y2, z2);
                const float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
                if (area == 0.0f) continue;
                const float sign = area > 0.0f ? 1.0f : -1.0f;
                const float inv_area = 1.0f / area;

                const int min_x = std::max(clip_x0, int(std::floor(std::min({x0, x1, x2}))));
                const int max_x = std::min(clip_x1 - 1, int(std::ceil(std::max({x0, x1, x2}))));
                const int min_y = std::max(clip_y0, int(std::floor(std::min({y0, y1, y2}))));
                const int max_y = std::min(clip_y1 - 1, int(std::ceil(std::max({y0, y1, y2}))));

                for (int py = min_y; py <= max_y; ++py) {
                    const float cy = float(py) + 0.5f;
                    for (int px = min_x; px <= max_x; ++px) {
                        const float cx = float(px) + 0.5f;
                        const float e0 = ((x2 - x1) * (cy - y1) - (y2 - y1) * (cx - x1)) * sign;
                        const float e1 = ((x0 - x2) * (cy - y2) - (y0 - y2) * (cx - x2)) * sign;
                        const float e2 = ((x1 - x0) * (cy - y0) - (y1 - y0) * (cx - x0)) * sign;
                        if (e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) continue;
                        const float w0 = (e0 * sign) * inv_area;
                        const float w1 = (e1 * sign) * inv_area;
                        const float w2 = (e2 * sign) * inv_area;
                        const float z = w0 * z0 + w1 * z1 + w2 * z2;

                        const size_t pidx = size_t(py * SoftwareFramebuffer::kW + px);
                        if (d.has_depth && !depth_compare_pass(d.state.ztest, z, fb.depth[pidx])) continue;
                        if (d.has_depth && d.state.zwrite) fb.depth[pidx] = z;

                        const gfx::BlendState& bs = d.state.blend;
                        float* dst = &fb.rgba[pidx * 4];
                        const float da = dst[3];
                        const float sa = frag[3];
                        const uint8_t chan_bits[4] = {8u, 4u, 2u, 1u};  // R, G, B, A
                        for (int c = 0; c < 4; ++c) {
                            if ((bs.write_mask & chan_bits[c]) == 0) continue;
                            if (!bs.enabled()) {
                                dst[c] = frag[c];
                            } else {
                                const uint8_t sf = (c == 3) ? bs.src_alpha : bs.src;
                                const uint8_t df = (c == 3) ? bs.dst_alpha : bs.dst;
                                const uint8_t op = (c == 3) ? bs.op_alpha : bs.op;
                                const float s_term = frag[c] * blend_factor_val(sf, frag[c], sa, dst[c], da);
                                const float d_term = dst[c] * blend_factor_val(df, frag[c], sa, dst[c], da);
                                dst[c] = apply_blend_op(op, s_term, d_term);
                            }
                        }
                        ++fb.shaded_pixels;
                    }
                }
            }
        }
    }
    return fb;
}

void test_skin_lookahead_cache(SpyDevice& spy) {
    ObjectJanitor j;
    auto spec = make_spec("Test/SkinLookahead");
    spec.support_lightmap = true;
    auto* shader = make_test_shader(spy, j, spec);
    auto* mat = make_material(j, shader, {1, 1, 1, 1});
    // Only the ordinary base variant supports the two-bone mesh.
    auto& vs = *shader->data->subshaders[0].passes[0].vs.variants[0].program;
    vs.inputs.push_back({gfx::Semantic::BlendIndices});
    vs.inputs.push_back({gfx::Semantic::BlendWeight});
    vs.uniform_buffers.push_back({0, 96, "u_SkinBones", {{"u_SkinBones", 0, 4, 6, true}}});

    expect(detail::material_may_skin(mat, 2), "skin lookahead: cold base");
    material_vs_channel_mask(mat, nullptr, true);
    expect(mat->pass_cache_ && mat->pass_cache_->slots[0].valid_single_pass, "skin lookahead: warm base");
    expect(detail::material_may_skin(mat, 2), "skin lookahead: warm base supports two bones");
    expect(!detail::material_may_skin(mat, 3), "skin lookahead: shared material checks each mesh capacity");

    mat->keywords = {"LIGHTMAP_ON"};
    mat->touch_keywords();
    expect(!detail::material_may_skin(mat, 2), "skin lookahead: changed material keywords");
    material_vs_channel_mask(mat, nullptr, true);
    expect(!detail::material_may_skin(mat, 2), "skin lookahead: warm lightmapped base");
    mat->keywords = {"POINT"};
    mat->touch_keywords();
    expect(detail::material_may_skin(mat, 2), "skin lookahead: same keyword count, new selection");
    mat->keywords.clear();
    mat->touch_keywords();
    material_vs_channel_mask(mat, nullptr, true);
    enable_global_keyword("LIGHTMAP_ON");
    expect(!detail::material_may_skin(mat, 2), "skin lookahead: changed global keywords");
    disable_global_keyword("LIGHTMAP_ON");
    material_vs_channel_mask(mat, nullptr, true);
    mat->shader = make_test_shader(spy, j, spec);
    expect(!detail::material_may_skin(mat, 2), "skin lookahead: changed shader");
}

// 0. Default opt-in behavior: RADICAL_OPAQUE_FWDADD_BATCH defaults to OFF (interleaved) when unset.
void test_default_opt_in_off(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Shader* sh = make_test_shader(spy, j, make_spec("Test/DefaultOff", 2000));
    Material* mat = make_material(j, sh, {0.8f, 0.4f, 0.2f, 1.0f});
    Mesh* mesh = make_mesh(j, true, true);

    add_mesh_object(j, mesh, mat, {0.0f, 0.0f, 1.0f});
    add_mesh_object(j, mesh, mat, {0.5f, 0.0f, 2.0f});
    add_light(j, Light::Point, {0.0f, 0.0f, 1.5f}, 10.0f, {0.0f, 1.0f, 0.0f, 1.0f});

    detail::set_opaque_forward_add_batch_for_test(-1);
    const char* env = std::getenv("RADICAL_OPAQUE_FWDADD_BATCH");
    if (!env || !env[0]) {
        expect(!detail::opaque_forward_add_batch_enabled(),
               "default opt-in: RADICAL_OPAQUE_FWDADD_BATCH defaults to OFF when unset");
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        expect_eq(spy.events.size(), size_t(4), "default opt-in: 2 Base + 2 Add draws");
        if (spy.events.size() == 4) {
            expect(spy.events[0] == "Test/DefaultOff:Base" && spy.events[1] == "Test/DefaultOff:AddPoint" &&
                       spy.events[2] == "Test/DefaultOff:Base" && spy.events[3] == "Test/DefaultOff:AddPoint",
                   "default opt-in: unset env keeps opaque draws strictly interleaved");
        }
    }
}

// Unity 2020 selects local shadow variants through GeometryLast, even
// when a material overrides its shader queue without changing ZWrite.
void test_forward_shadow_queue(SpyDevice& spy) {
    ObjectJanitor j;
    auto* camera = make_ortho_camera(j);
    auto spec = make_spec("Test/Receiver", 2500);
    spec.shadow_variants = true;
    auto* mat = make_material(j, make_test_shader(spy, j, spec), {1, 1, 1, 1});
    auto* receiver = add_mesh_object(j, make_mesh(j, true, true), mat, {0, 0, 2});
    // Keep the light's shadow map active while the receiver switches queues.
    auto* other = make_material(j, make_test_shader(spy, j, make_spec("Test/Other")), {1, 1, 1, 1});
    add_mesh_object(j, make_mesh(j, true, true), other, {1, 0, 2});
    auto* lamp = add_light(j, Light::Spot, {0, 0, 0}, 10, {1, 1, 1, 1});
    lamp->shadows = 1;
    lamp->spot_angle = 90;
    for (auto type : {Light::Spot, Light::Point}) {
        lamp->type = type;
        auto check = [&](int queue, bool receive, bool shadow) {
            mat->render_queue = queue;
            receiver->receive_shadows = receive;
            spy.reset_recording();
            prepare_camera_render(camera);
            render_camera_scene(camera);
            std::string expected = type == Light::Spot ? "Test/Receiver:AddSpot" : "Test/Receiver:AddPoint";
            if (shadow) expected += "Shadow";
            expect(std::count(spy.events.begin(), spy.events.end(), expected) == 1,
                   "ForwardAdd local shadow respects the effective queue and receiver flag");
        };
        check(-1, true, true);
        check(2501, true, false);
        check(2500, false, false);
        check(2500, true, true);
    }
}

// 1. Opaque ForwardBase/ForwardAdd de-interleaving & grouping by (light_index, vs, ps, material).
void test_opaque_forward_add_deinterleave_and_grouping(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Shader* shA = make_test_shader(spy, j, make_spec("Test/OpaqueA", 2000));
    Shader* shB = make_test_shader(spy, j, make_spec("Test/OpaqueB", 2000));
    Material* matA = make_material(j, shA, {1.0f, 0.2f, 0.1f, 1.0f});
    Material* matB = make_material(j, shB, {0.2f, 1.0f, 0.3f, 1.0f});
    Mesh* mesh = make_mesh(j, true, true);

    // 4 opaque meshes alternating matA / matB in depth order (near to far), all reachable by both lights.
    add_mesh_object(j, mesh, matA, {0.0f, 0.0f, 1.0f});
    add_mesh_object(j, mesh, matB, {0.5f, 0.0f, 2.0f});
    add_mesh_object(j, mesh, matA, {-0.5f, 0.0f, 3.0f});
    add_mesh_object(j, mesh, matB, {1.0f, 0.0f, 4.0f});

    // Main directional light + 2 point lights on opposite sides of the viewport (distinct scissor rects).
    add_light(j, Light::Directional, {0.0f, 0.0f, -5.0f}, 10.0f, {0.2f, 0.2f, 0.2f, 1.0f});
    add_light(j, Light::Point, {-4.0f, 0.0f, 2.0f}, 8.0f, {1.0f, 0.0f, 0.0f, 1.0f});  // L0: red, left scissor
    add_light(j, Light::Point, {4.0f, 0.0f, 2.0f}, 8.0f, {0.0f, 1.0f, 0.0f, 1.0f});   // L1: green, right scissor

    // Run OFF (interleaved reference).
    detail::set_opaque_forward_add_batch_for_test(0);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    const auto off_draws = spy.draws;
    const int off_scissor_calls = spy.set_scissor_calls;

    // Run ON (de-interleaved + grouped).
    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    const auto on_draws = spy.draws;
    const int on_scissor_calls = spy.set_scissor_calls;
    spy.bench = true;
    radical::test::draw_bench("opaque scene, four meshes and eight adds", 10000, [&](int) {
        prepare_camera_render(cam);
        render_camera_scene(cam);
        return spy.submitted;
    });
    spy.bench = false;
    detail::set_opaque_forward_add_batch_for_test(-1);

    expect_eq(off_draws.size(), size_t(12), "deinterleave: OFF emits 4 Base + 8 Add draws");
    expect_eq(on_draws.size(), size_t(12), "deinterleave: ON emits same 12 total draws");
    if (off_draws.size() != 12 || on_draws.size() != 12) return;
    // OFF interleaves Base -> Add -> Add -> Base...
    expect(off_draws[0].state.zwrite && !off_draws[1].state.zwrite && !off_draws[2].state.zwrite &&
               off_draws[3].state.zwrite,
           "deinterleave: OFF interleaves ForwardBase and ForwardAdd per mesh");

    // ON runs all 4 ForwardBase draws consecutively first (no scissor, zwrite on).
    bool first4_base = true;
    for (size_t i = 0; i < 4; ++i) {
        first4_base = first4_base && on_draws[i].state.zwrite && !on_draws[i].state.blend.enabled() &&
                      !on_draws[i].state.scissor;
    }
    expect(first4_base, "deinterleave: ON runs all 4 ForwardBase draws consecutively first");

    // Next 8 draws are all ForwardAdd (zwrite off, One One blend, scissor enabled), split into two 4-draw light groups.
    bool last8_add = true;
    for (size_t i = 4; i < 12; ++i) {
        last8_add = last8_add && !on_draws[i].state.zwrite && on_draws[i].state.blend.src == 1 &&
                    on_draws[i].state.blend.dst == 1 && on_draws[i].state.scissor;
    }
    expect(last8_add, "deinterleave: ON runs all 8 ForwardAdd draws after ForwardBase with additive blend + scissor");

    // Group 0 (draws 4..7): identical light uniforms & scissor rect, and grouped by shader/material (2+2 contiguous).
    auto light_c = [](const RecordedDraw& d, int comp) {
        return read_f32(d.cbs.at({int(gfx::Stage::Fragment), 0}), 32u + size_t(comp * 4));
    };
    auto mat_c = [](const RecordedDraw& d, int comp) {
        return read_f32(d.cbs.at({int(gfx::Stage::Fragment), 0}), size_t(comp * 4));
    };
    // Verify exact 4-lane vector uniform packing independently of batching parity (Finding #6):
    // red light = (1, 0, 0, 1), green light = (0, 1, 0, 1), material A = (1.0, 0.2, 0.1, 1.0), B = (0.2, 1.0, 0.3, 1.0).
    auto check_exact_uniforms = [&](const std::vector<RecordedDraw>& draws, const char* tag) {
        int red_add = 0, green_add = 0, matA_ok = 0, matB_ok = 0;
        for (const auto& d : draws) {
            if (d.ps && d.ps->debug_name.find(":AddPoint") != std::string::npos) {
                const float r = light_c(d, 0), g = light_c(d, 1), b = light_c(d, 2), a = light_c(d, 3);
                if (r == 1.0f && g == 0.0f && b == 0.0f && a == 1.0f) ++red_add;
                if (r == 0.0f && g == 1.0f && b == 0.0f && a == 1.0f) ++green_add;
            }
            if (d.ps && d.ps->debug_name == "Test/OpaqueA:Base") {
                if (mat_c(d, 0) == 1.0f && mat_c(d, 1) == 0.2f && mat_c(d, 2) == 0.1f && mat_c(d, 3) == 1.0f)
                    ++matA_ok;
            }
            if (d.ps && d.ps->debug_name == "Test/OpaqueB:Base") {
                if (mat_c(d, 0) == 0.2f && mat_c(d, 1) == 1.0f && mat_c(d, 2) == 0.3f && mat_c(d, 3) == 1.0f)
                    ++matB_ok;
            }
        }
        expect_eq(red_add, 4, (std::string(tag) + ": 4 exact (1,0,0,1) red light Add draws").c_str());
        expect_eq(green_add, 4, (std::string(tag) + ": 4 exact (0,1,0,1) green light Add draws").c_str());
        expect_eq(matA_ok, 2, (std::string(tag) + ": 2 exact 4-lane _Color draws for matA").c_str());
        expect_eq(matB_ok, 2, (std::string(tag) + ": 2 exact 4-lane _Color draws for matB").c_str());
    };
    check_exact_uniforms(off_draws, "uniforms OFF");
    check_exact_uniforms(on_draws, "uniforms ON");

    bool g0_same_light = true, g1_same_light = true;
    for (size_t i = 5; i < 8; ++i) {
        g0_same_light = g0_same_light && light_c(on_draws[i], 0) == light_c(on_draws[4], 0) &&
                        light_c(on_draws[i], 1) == light_c(on_draws[4], 1) &&
                        same_viewport(on_draws[i].scissor, on_draws[4].scissor);
    }
    for (size_t i = 9; i < 12; ++i) {
        g1_same_light = g1_same_light && light_c(on_draws[i], 0) == light_c(on_draws[8], 0) &&
                        light_c(on_draws[i], 1) == light_c(on_draws[8], 1) &&
                        same_viewport(on_draws[i].scissor, on_draws[8].scissor);
    }
    expect(g0_same_light && g1_same_light, "deinterleave: ForwardAdd draws grouped cleanly by light_index");
    expect(!same_viewport(on_draws[4].scissor, on_draws[8].scissor),
           "deinterleave: two point lights have distinct clipped scissor rects");
    expect(on_draws[4].ps == on_draws[5].ps && on_draws[6].ps == on_draws[7].ps && on_draws[4].ps != on_draws[6].ps,
           "deinterleave: within light 0 group, draws are grouped by (vs, ps, material)");
    expect(on_draws[8].ps == on_draws[9].ps && on_draws[10].ps == on_draws[11].ps && on_draws[8].ps != on_draws[10].ps,
           "deinterleave: within light 1 group, draws are grouped by (vs, ps, material)");
    expect_eq(off_scissor_calls, 8, "deinterleave: OFF sets scissor 8 times (per mesh x light)");
    expect_eq(on_scissor_calls, 2, "deinterleave: ON sets scissor only 2 times (once per light group)");

    // Exact bit-for-bit CB, texture, sampler, pipeline state, and scissor match for every (mesh, pass, light).
    std::map<std::string, const RecordedDraw*> off_by_sig;
    for (const auto& d : off_draws) off_by_sig[draw_signature(d)] = &d;
    expect_eq(off_by_sig.size(), size_t(12), "deinterleave: all 12 draw signatures are unique");
    bool exact_parity = true;
    for (const auto& d : on_draws) {
        const std::string sig = draw_signature(d);
        auto it = off_by_sig.find(sig);
        if (it == off_by_sig.end()) {
            exact_parity = false;
            break;
        }
        const RecordedDraw& ref = *it->second;
        if (d.vs != ref.vs || d.ps != ref.ps || !same_state(d.state, ref.state) || d.cbs != ref.cbs ||
            d.textures != ref.textures || d.samplers != ref.samplers ||
            (d.state.scissor && !same_viewport(d.scissor, ref.scissor))) {
            exact_parity = false;
            break;
        }
    }
    expect(exact_parity, "deinterleave: every ON draw matches OFF bit-for-bit in CBs, textures, state, and scissor");
    expect(!detail::g_opaque_fwdadd_has_pending && !detail::transient_overrides_active(),
           "deinterleave: pending queue and scissor override are clean after render");
}

// 2. Scissor switching across clipped point lights + un-scissored directional ForwardAdd light.
void test_multiple_lights_scissor_and_directional_restore(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Shader* sh = make_test_shader(spy, j, make_spec("Test/MultiLight", 2000));
    Material* mat = make_material(j, sh, {1, 1, 1, 1});
    Mesh* mesh = make_mesh(j, true, true);

    add_mesh_object(j, mesh, mat, {0.0f, 0.0f, 1.0f});
    add_mesh_object(j, mesh, mat, {0.5f, 0.0f, 2.0f});

    // Brighter directional light goes to ForwardBase; second directional light goes to ForwardAdd (un-scissored),
    // alongside 2 localized point lights (each clipped to its own scissor rect).
    add_light(j, Light::Directional, {0, 0, -5}, 10.0f, {1, 1, 1, 1}, 2.0f);
    add_light(j, Light::Directional, {0, 0, -5}, 10.0f, {0, 0, 1, 1}, 0.5f);  // ForwardAdd Directional (no scissor)
    add_light(j, Light::Point, {-4.0f, 0.0f, 1.5f}, 7.0f, {1, 0, 0, 1}, 1.0f);
    add_light(j, Light::Point, {4.0f, 0.0f, 1.5f}, 7.0f, {0, 1, 0, 1}, 1.0f);

    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    detail::set_opaque_forward_add_batch_for_test(-1);

    // 2 Base + 2 DirAdd + 2 Point0Add + 2 Point1Add = 8 draws.
    expect_eq(spy.draws.size(), size_t(8), "scissor+dir: 2 Base + 6 ForwardAdd draws");
    if (spy.draws.size() != 8) return;
    expect(spy.draws[0].state.zwrite && spy.draws[1].state.zwrite, "scissor+dir: first 2 are ForwardBase");
    // Directional ForwardAdd group has scissor == false, while the two point groups have scissor == true and distinct rects.
    int dir_add_no_scissor = 0, pt_add_scissor = 0;
    for (size_t i = 2; i < 8; ++i) {
        if (spy.draws[i].ps->debug_name == "Test/MultiLight:AddDir") {
            if (!spy.draws[i].state.scissor) ++dir_add_no_scissor;
        } else if (spy.draws[i].ps->debug_name == "Test/MultiLight:AddPoint") {
            if (spy.draws[i].state.scissor) ++pt_add_scissor;
        }
    }
    expect_eq(dir_add_no_scissor, 2, "scissor+dir: directional ForwardAdd draws run with scissor=false");
    expect_eq(pt_add_scissor, 4, "scissor+dir: point ForwardAdd draws run with scissor=true");
    expect_eq(spy.set_scissor_calls, 2, "scissor+dir: set_scissor called exactly once per clipped point light");
    expect(!detail::transient_overrides_active(), "scissor+dir: g_light_scissor_active cleanly reset to false");
}

void test_capacity_split(SpyDevice& spy) {
    ObjectJanitor j;
    Shader* sh = make_test_shader(spy, j, make_spec("Test/Split"));
    Material* mat = make_material(j, sh, {1, 1, 1, 1});
    Mesh* mesh = make_mesh(j, true, true);
    for (int i = 0; i < 4; ++i)
        add_light(j, Light::Directional, {0, 0, -5}, 10, {1, 1, 1, 1}, float(i + 1));
    prepare_camera_render(nullptr);
    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    {
        detail::ScopedOpaqueForwardAddBatch batch;
        Matrix4 world = Matrix4::identity();
        for (int i = 1; i <= 1366; ++i) {
            world.m[12] = float(i);
            submit_mesh_draw(mesh, 0, world, mat, nullptr);
        }
        // 4096 queued lights filled the first batch in the middle of mesh 1366.
        expect_eq(spy.draws.size(), size_t(1366 + 4096), "capacity flush leaves two adds pending");
    }
    detail::set_opaque_forward_add_batch_for_test(-1);
    expect_eq(spy.draws.size(), size_t(1366 * 4), "capacity flush preserves every add");
    for (size_t i = 1366 + 4096; i < spy.draws.size(); ++i) {
        const auto& draw = spy.draws[i];
        expect(!draw.attribs.empty() && draw.index_buffer && draw.index_count &&
                   read_f32(draw.cbs.at({int(gfx::Stage::Vertex), 0}), 48) == 1366,
               "remaining lights own the split mesh geometry and transform");
    }
}

// 3. Non-deferrable barriers flush cleanly; safe opaque unlit does not break the batch.
void test_non_deferrable_barriers(SpyDevice& spy) {
    // 3a. Transparent mesh after opaque lit meshes: ForwardAdd flushes BEFORE transparent draws.
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_opq = make_test_shader(spy, j, make_spec("Opq", 2000));
        LitShaderSpec tr_spec;
        tr_spec.name = "Trans";
        tr_spec.render_queue = 3000;
        tr_spec.base_zwrite = false;
        tr_spec.base_src = 5;   // SrcAlpha
        tr_spec.base_dst = 10;  // OneMinusSrcAlpha
        tr_spec.has_add_pass = false;
        Shader* sh_tr = make_test_shader(spy, j, tr_spec);
        Material* mat_opq = make_material(j, sh_opq, {1, 1, 1, 1});
        Material* mat_tr = make_material(j, sh_tr, {1, 1, 1, 0.5f});
        Mesh* mesh = make_mesh(j, true, true);

        add_mesh_object(j, mesh, mat_opq, {0, 0, 1});
        add_mesh_object(j, mesh, mat_opq, {0.5f, 0, 2});
        add_mesh_object(j, mesh, mat_tr, {0, 0, 0.5f});
        add_light(j, Light::Point, {0, 0, 1}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.events.size(), size_t(5), "barrier transparent: 2 Base + 2 Add + 1 Trans");
        if (spy.events.size() != 5) return;
        expect(spy.events[0] == "Opq:Base" && spy.events[1] == "Opq:Base" && spy.events[2] == "Opq:AddPoint" &&
                   spy.events[3] == "Opq:AddPoint" && spy.events[4] == "Trans:Base",
               "barrier transparent: opaque ForwardAdd flushes BEFORE transparent draw");
    }

    // 3b. Safe opaque unlit mesh sandwiched between two opaque lit meshes does NOT flush prematurely,
    //     whereas zwrite=false, stencil, ColorMask 0, GrabPass, MPB, and non-additive ForwardAdd ALL flush!
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_lit = make_test_shader(spy, j, make_spec("Lit", 2000));

        LitShaderSpec unlit_spec;
        unlit_spec.name = "UnlitOpq";
        unlit_spec.render_queue = 2000;
        unlit_spec.has_add_pass = false;
        Shader* sh_unlit = make_test_shader(spy, j, unlit_spec);

        Material* mat_lit = make_material(j, sh_lit, {1, 1, 1, 1});
        Material* mat_unlit = make_material(j, sh_unlit, {0.5f, 0.5f, 0.5f, 1});
        Mesh* mesh = make_mesh(j, true, true);

        add_mesh_object(j, mesh, mat_lit, {0, 0, 1});
        add_mesh_object(j, mesh, mat_unlit, {0, 0, 2});
        add_mesh_object(j, mesh, mat_lit, {0, 0, 3});
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.events.size(), size_t(5), "barrier safe unlit: 2 LitBase + 1 Unlit + 2 LitAdd");
        if (spy.events.size() != 5) return;
        expect(spy.events[0] == "Lit:Base" && spy.events[1] == "UnlitOpq:Base" && spy.events[2] == "Lit:Base" &&
                   spy.events[3] == "Lit:AddPoint" && spy.events[4] == "Lit:AddPoint",
               "barrier safe unlit: opaque unlit does not break ForwardBase/ForwardAdd batch");
    }

    // 3c. Opaque-queue zwrite=false, stencil, ColorMask 0, GrabPass, and MPB all flush BEFORE drawing.
    auto check_flush_barrier = [&](const char* label, const LitShaderSpec& barrier_spec, bool use_mpb,
                                   const char* expect_event) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_lit = make_test_shader(spy, j, make_spec("Lit", 2000));
        Shader* sh_bar = make_test_shader(spy, j, barrier_spec);
        Material* mat_lit = make_material(j, sh_lit, {1, 1, 1, 1});
        Material* mat_bar = make_material(j, sh_bar, {0.3f, 0.4f, 0.5f, 1});
        Mesh* mesh = make_mesh(j, true, true);

        add_mesh_object(j, mesh, mat_lit, {0, 0, 1});
        MeshRenderer* mr_bar = add_mesh_object(j, mesh, mat_bar, {0, 0, 2});
        if (use_mpb) {
            const float ovr[4] = {0.9f, 0.8f, 0.7f, 1.0f};
            mr_bar->edit_property_block().set_vector(property_id("_Color"), ovr);
        }
        add_mesh_object(j, mesh, mat_lit, {0, 0, 3});
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        // First mesh's AddPoint MUST appear before `expect_event`!
        int first_add = -1, bar_idx = -1;
        for (int i = 0; i < int(spy.events.size()); ++i) {
            if (first_add < 0 && spy.events[i] == "Lit:AddPoint") first_add = i;
            if (bar_idx < 0 && spy.events[i] == expect_event) bar_idx = i;
        }
        expect(first_add >= 0 && bar_idx >= 0 && first_add < bar_idx, label);
    };

    {
        LitShaderSpec s;
        s.name = "NoZWrite";
        s.base_zwrite = false;
        s.has_add_pass = false;
        check_flush_barrier("barrier zwrite=false: flushes ForwardAdd before drawing", s, false, "NoZWrite:Base");
    }
    {
        LitShaderSpec s;
        s.name = "Stencil";
        s.base_stencil = true;
        s.has_add_pass = false;
        check_flush_barrier("barrier stencil: flushes ForwardAdd before drawing", s, false, "Stencil:Base");
    }
    {
        LitShaderSpec s;
        s.name = "DepthOnly";
        s.base_col_mask = 0;
        s.has_add_pass = false;
        check_flush_barrier("barrier ColorMask 0: flushes ForwardAdd before drawing", s, false, "DepthOnly:Base");
    }
    {
        LitShaderSpec s;
        s.name = "Grabber";
        s.has_grab_pass = true;
        s.has_add_pass = false;
        check_flush_barrier("barrier GrabPass: flushes ForwardAdd BEFORE grab copy", s, false, "grab");
    }
    {
        LitShaderSpec s;
        s.name = "MpbLit";
        check_flush_barrier("barrier MPB: flushes ForwardAdd before MPB draw", s, true, "MpbLit:Base");
    }
    {
        LitShaderSpec s;
        s.name = "BadAddBlend";
        s.add_src = 5;   // SrcAlpha
        s.add_dst = 10;  // OneMinusSrcAlpha (non-additive!)
        check_flush_barrier("barrier non-additive ForwardAdd: flushes before unsafe add blend", s, false,
                            "BadAddBlend:Base");
    }
    {
        LitShaderSpec s;
        s.name = "BadAddZWrite";
        s.add_zwrite = true;
        check_flush_barrier("barrier ForwardAdd zwrite=true: flushes before unsafe add pass", s, false,
                            "BadAddZWrite:Base");
    }
    // 3d. Tightened depth/coverage compatibility guards (Finding #3): cull, depth_clip, depth_bias,
    //     non-Equal/LEqual ForwardAdd ztest, and fragment writes_depth (SV_Depth / GXM depth replace).
    {
        LitShaderSpec s;
        s.name = "CullMismatch";
        s.base_cull = 2;  // Back
        s.add_cull = 0;   // Off
        check_flush_barrier("guard cull mismatch: flushes before mismatched cull ForwardAdd", s, false,
                            "CullMismatch:Base");
    }
    {
        LitShaderSpec s;
        s.name = "DepthClipMismatch";
        s.base_zclip = true;
        s.add_zclip = false;
        check_flush_barrier("guard depth_clip mismatch: flushes before mismatched depth_clip ForwardAdd", s, false,
                            "DepthClipMismatch:Base");
    }
    {
        LitShaderSpec s;
        s.name = "BiasMismatch";
        s.base_offset_factor = 0.0f;
        s.add_offset_factor = -1.0f;
        check_flush_barrier("guard depth_bias mismatch: flushes before mismatched offset_factor ForwardAdd", s, false,
                            "BiasMismatch:Base");
    }
    {
        LitShaderSpec s;
        s.name = "AddZTestAlways";
        s.add_ztest = 8;  // Always (not Equal/LEqual)
        check_flush_barrier("guard ForwardAdd ztest=Always: flushes before non-Equal/LEqual ForwardAdd", s, false,
                            "AddZTestAlways:Base");
    }
    {
        LitShaderSpec s;
        s.name = "AddZTestLess";
        s.add_ztest = 2;  // Less -> reversed-Z Greater (5), not Equal/LEqual
        check_flush_barrier("guard ForwardAdd ztest=Less: flushes before non-Equal/LEqual ForwardAdd", s, false,
                            "AddZTestLess:Base");
    }
    {
        LitShaderSpec s;
        s.name = "BaseWritesDepth";
        s.base_writes_depth = true;
        check_flush_barrier("guard Base writes_depth (SV_Depth): flushes before depth-writing ForwardBase", s, false,
                            "BaseWritesDepth:Base");
    }
    {
        LitShaderSpec s;
        s.name = "AddWritesDepth";
        s.add_writes_depth = true;
        check_flush_barrier("guard Add writes_depth (SV_Depth): flushes before depth-writing ForwardAdd", s, false,
                            "AddWritesDepth:Base");
    }
}

// 3b. Color-only RenderTexture (depth_format = fmt::None) never defers ForwardAdd even when opt-in is ON (Finding #2).
void test_depthless_render_target_stays_interleaved(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f, fmt::None);  // Color-only RT: no depth attachment!
    Shader* sh = make_test_shader(spy, j, make_spec("NoDepthLit", 2000));
    Material* matA = make_material(j, sh, {1.0f, 0.1f, 0.1f, 1.0f});
    Material* matB = make_material(j, sh, {0.1f, 0.2f, 1.0f, 1.0f});
    Mesh* mesh = make_mesh(j, true, true);

    // Two overlapping meshes at different depths (Z=1 and Z=2).
    add_mesh_object(j, mesh, matA, {0.0f, 0.0f, 1.0f});
    add_mesh_object(j, mesh, matB, {0.0f, 0.0f, 2.0f});
    add_light(j, Light::Point, {0.0f, 0.0f, 1.5f}, 10.0f, {0.0f, 1.0f, 0.0f, 1.0f});

    detail::set_opaque_forward_add_batch_for_test(0);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    const auto off_draws = spy.draws;

    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    const auto on_draws = spy.draws;
    detail::set_opaque_forward_add_batch_for_test(-1);

    expect_eq(on_draws.size(), size_t(4), "depthless RT: 2 Base + 2 Add draws");
    if (on_draws.size() != 4) return;
    expect(!on_draws[0].has_depth, "depthless RT: device target reports no depth attachment");
    expect(on_draws[0].state.zwrite && !on_draws[1].state.zwrite && on_draws[2].state.zwrite &&
               !on_draws[3].state.zwrite,
           "depthless RT: stays strictly interleaved (A.Base -> A.Add -> B.Base -> B.Add) even with opt-in ON");

    const SoftwareFramebuffer fb_off = rasterize_recorded_draws(off_draws);
    const SoftwareFramebuffer fb_on = rasterize_recorded_draws(on_draws);
    expect(fb_off.shaded_pixels > 0, "depthless RT: software framebuffer rasterized overlapping pixels");
    expect(fb_off.equals(fb_on), "depthless RT: exact framebuffer parity (no light bleed onto overwritten mesh)");

    // Sanity-check that our framebuffer model WOULD detect bleed if draws had been deferred without depth.
    std::vector<RecordedDraw> bad_deferred = {off_draws[0], off_draws[2], off_draws[1], off_draws[3]};
    const SoftwareFramebuffer fb_bad = rasterize_recorded_draws(bad_deferred);
    expect(!fb_off.equals(fb_bad), "depthless RT: reference model detects bleed if ForwardAdd were deferred");
}

// 3c. Deterministic software depth/blend framebuffer parity for non-coplanar meshes (front-to-back &
//     back-to-front) and mixed color write masks (Finding #5).
void test_software_framebuffer_parity(SpyDevice& spy) {
    // Front-to-back AND back-to-front overlapping non-coplanar opaque meshes with 2 scissored point lights.
    for (int order = 0; order < 2; ++order) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* shA = make_test_shader(spy, j, make_spec("FbOpqA", 2000));
        Shader* shB = make_test_shader(spy, j, make_spec("FbOpqB", 2000));
        Material* matA = make_material(j, shA, {0.9f, 0.3f, 0.2f, 1.0f});
        Material* matB = make_material(j, shB, {0.2f, 0.8f, 0.6f, 1.0f});
        Mesh* mesh = make_mesh(j, true, true);

        // Two overlapping non-coplanar meshes; reverse their depths on order == 1 to test both submission orders
        // (using different queues 2000 vs 2001 so back-to-front draws the farther mesh first, then closer mesh).
        if (order == 0) {
            add_mesh_object(j, mesh, matA, {0.0f, 0.0f, 1.0f});
            add_mesh_object(j, mesh, matB, {0.2f, 0.0f, 3.0f});
        } else {
            Material* matB_far_first = make_material(j, shB, {0.2f, 0.8f, 0.6f, 1.0f}, 2000);
            Material* matA_near_second = make_material(j, shA, {0.9f, 0.3f, 0.2f, 1.0f}, 2001);
            add_mesh_object(j, mesh, matB_far_first, {0.2f, 0.0f, 3.0f});
            add_mesh_object(j, mesh, matA_near_second, {0.0f, 0.0f, 1.0f});
        }
        add_light(j, Light::Point, {-2.0f, 0.0f, 2.0f}, 8.0f, {1.0f, 0.0f, 0.0f, 1.0f});
        add_light(j, Light::Point, {2.0f, 0.0f, 2.0f}, 8.0f, {0.0f, 1.0f, 0.0f, 1.0f});

        detail::set_opaque_forward_add_batch_for_test(0);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        const auto off_draws = spy.draws;

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        const auto on_draws = spy.draws;
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(on_draws.size(), size_t(6),
                  order == 0 ? "fb parity front-to-back: 6 draws" : "fb parity back-to-front: 6 draws");
        expect(on_draws[0].state.zwrite && on_draws[1].state.zwrite && !on_draws[2].state.zwrite,
               order == 0 ? "fb parity front-to-back: deferred batch active"
                          : "fb parity back-to-front: deferred batch active");
        const SoftwareFramebuffer fb_off = rasterize_recorded_draws(off_draws);
        const SoftwareFramebuffer fb_on = rasterize_recorded_draws(on_draws);
        expect(fb_off.shaded_pixels > 0,
               order == 0 ? "fb parity front-to-back: rasterized non-empty pixels"
                          : "fb parity back-to-front: rasterized non-empty pixels");
        expect(fb_off.equals(fb_on),
               order == 0 ? "fb parity front-to-back: OFF and ON framebuffers are bit-identical"
                          : "fb parity back-to-front: OFF and ON framebuffers are bit-identical");
    }

    // Mixed color write masks:
    // Mesh A writes RGBA (mask 15) in Base & Add; Mesh B writes RGB-only (mask 14) in Base (queue 2001, closer).
    // Pending Add has alpha bit (1) set, which Mesh B does NOT overwrite -> Mesh B MUST flush A's Add first
    // so Mesh B's untouched alpha channel matches interleaved execution exactly!
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        LitShaderSpec specA = make_spec("MaskRGBA", 2000);
        specA.base_col_mask = 15;
        specA.add_col_mask = 15;
        LitShaderSpec specB = make_spec("MaskRGB", 2001);
        specB.base_col_mask = 14;  // RGB only, does NOT overwrite Alpha!
        specB.add_col_mask = 14;
        Shader* shA = make_test_shader(spy, j, specA);
        Shader* shB = make_test_shader(spy, j, specB);
        Material* matA = make_material(j, shA, {0.4f, 0.5f, 0.6f, 0.25f});
        Material* matB = make_material(j, shB, {0.9f, 0.2f, 0.1f, 0.75f});
        Mesh* mesh = make_mesh(j, true, true);

        // Farther Mesh A drawn first (queue 2000), nearer Mesh B drawn second (queue 2001).
        add_mesh_object(j, mesh, matA, {0.0f, 0.0f, 3.0f});
        add_mesh_object(j, mesh, matB, {0.0f, 0.0f, 1.0f});
        add_light(j, Light::Point, {0.0f, 0.0f, 2.0f}, 10.0f, {0.5f, 0.5f, 0.5f, 0.5f});

        detail::set_opaque_forward_add_batch_for_test(0);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        const auto off_draws = spy.draws;

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        const auto on_draws = spy.draws;
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(on_draws.size(), size_t(4), "fb parity mixed color mask: 4 draws");
        if (on_draws.size() == 4) {
            // A.Add MUST flush before B.Base because B's write_mask (14) does not cover A.Add's alpha bit (1).
            expect(on_draws[0].state.zwrite && !on_draws[1].state.zwrite && on_draws[2].state.zwrite &&
                       !on_draws[3].state.zwrite,
                   "fb parity mixed color mask: RGB-only Base flushes pending RGBA Add first");
        }
        const SoftwareFramebuffer fb_off = rasterize_recorded_draws(off_draws);
        const SoftwareFramebuffer fb_on = rasterize_recorded_draws(on_draws);
        expect(fb_off.shaded_pixels > 0, "fb parity mixed color mask: rasterized non-empty pixels");
        expect(fb_off.equals(fb_on), "fb parity mixed color mask: OFF and ON framebuffers are bit-identical");
    }
}

// 4. Lightmapped opaque lit mesh batches ForwardAdd with non-lightmapped opaque lit mesh.
void test_lightmapped_opaque_forward_add_batch(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    LitShaderSpec spec;
    spec.name = "LmLit";
    spec.support_lightmap = true;
    Shader* sh = make_test_shader(spy, j, spec);
    Material* mat = make_material(j, sh, {1, 1, 1, 1});
    Mesh* mesh = make_mesh(j, true, true);

    auto* lm_tex = j.track(new Texture2D());
    lm_tex->width = 4;
    lm_tex->height = 4;
    lm_tex->texture_format = fmt::tex::RGBA32;
    lm_tex->mip_count = 1;
    lm_tex->pixels.assign(4 * 4 * 4, 200u);
    lm_tex->dirty = true;
    lm_tex->gpu();

    const auto saved_lms = lightmaps();
    std::vector<LightmapData> lms(1);
    lms[0].color_id = lm_tex->instance_id;
    set_lightmaps(std::move(lms));

    MeshRenderer* mr_lm = add_mesh_object(j, mesh, mat, {0, 0, 1});
    mr_lm->set_lightmap({0, {1, 1, 0, 0}});
    add_mesh_object(j, mesh, mat, {0.5f, 0, 2});
    add_light(j, Light::Point, {0, 0, 1.5f}, 10.0f, {1, 0.5f, 0, 1});

    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    detail::set_opaque_forward_add_batch_for_test(-1);
    set_lightmaps(saved_lms);

    expect_eq(spy.events.size(), size_t(4), "lightmap batch: 2 Base (Lm + non-Lm) + 2 Add");
    if (spy.events.size() != 4) return;
    expect(spy.events[0] == "LmLit:LmBase" && spy.events[1] == "LmLit:Base" && spy.events[2] == "LmLit:AddPoint" &&
               spy.events[3] == "LmLit:AddPoint",
           "lightmap batch: lightmapped and non-lightmapped ForwardBase run first, then both ForwardAdd");

    // Lightmapped path also respects tightened depth/coverage guards (writes_depth & cull mismatch).
    {
        LitShaderSpec bad_lm;
        bad_lm.name = "LmBadCull";
        bad_lm.support_lightmap = true;
        bad_lm.base_cull = 2;
        bad_lm.add_cull = 0;
        Shader* sh_bad = make_test_shader(spy, j, bad_lm);
        Material* mat_bad = make_material(j, sh_bad, {1, 1, 1, 1});
        mr_lm->set_shared_material(0, mat_bad);

        const auto saved_lms2 = lightmaps();
        std::vector<LightmapData> lms2(1);
        lms2[0].color_id = lm_tex->instance_id;
        set_lightmaps(std::move(lms2));

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);
        set_lightmaps(saved_lms2);

        expect_eq(spy.events.size(), size_t(4), "lightmap cull mismatch: 4 draws");
        if (spy.events.size() == 4) {
            expect(spy.events[0] == "LmBadCull:LmBase" && spy.events[1] == "LmBadCull:AddPoint" &&
                       spy.events[2] == "LmLit:Base" && spy.events[3] == "LmLit:AddPoint",
                   "lightmap cull mismatch: stays interleaved on mismatched Base/Add cull");
        }
    }
}

// 5. with_default_normals fast path (present_semantics bitmask + VS input reflection).
void test_with_default_normals_fast_path(SpyDevice& spy) {
    {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Mesh* mesh_nt = make_mesh(j, true, true);    // Position + Normal + Tangent (3 streams)
    Mesh* mesh_n = make_mesh(j, true, false);    // Position + Normal only (2 streams)
    Mesh* mesh_p = make_mesh(j, false, false);   // Position only (1 stream)

    // Verify Mesh::geometry populates present_semantics accurately (both uncached and GeoCache hit).
    for (int pass = 0; pass < 2; ++pass) {
        detail::MeshCall mc_nt, mc_n, mc_p;
        expect(mesh_nt->geometry(0, mc_nt.call, mc_nt.attribs), "normals fast path: mesh_nt geometry");
        expect(mesh_n->geometry(0, mc_n.call, mc_n.attribs), "normals fast path: mesh_n geometry");
        expect(mesh_p->geometry(0, mc_p.call, mc_p.attribs), "normals fast path: mesh_p geometry");
        expect_eq(mc_nt.call.present_semantics,
                  uint8_t(gfx::DrawCall::kSemanticMaskValid | gfx::DrawCall::kSemanticNormal |
                          gfx::DrawCall::kSemanticTangent),
                  "normals fast path: Normal+Tangent mesh sets both semantic bits");
        expect_eq(mc_n.call.present_semantics,
                  uint8_t(gfx::DrawCall::kSemanticMaskValid | gfx::DrawCall::kSemanticNormal),
                  "normals fast path: Normal-only mesh sets Normal bit only");
        expect_eq(mc_p.call.present_semantics, uint8_t(gfx::DrawCall::kSemanticMaskValid),
                  "normals fast path: Position-only mesh sets Valid bit only");
    }

    // Shader whose VS inputs list Position + Normal ONLY (does not read Tangent).
    LitShaderSpec spec_no_tan;
    spec_no_tan.name = "LitNoTan";
    spec_no_tan.vs_inputs = {{gfx::Semantic::Position, 0, 0, 3}, {gfx::Semantic::Normal, 0, 1, 3}};
    Shader* sh_no_tan = make_test_shader(spy, j, spec_no_tan);
    Material* mat_no_tan = make_material(j, sh_no_tan, {1, 1, 1, 1});

    // Shader whose VS inputs list Position + Normal + Tangent.
    LitShaderSpec spec_with_tan;
    spec_with_tan.name = "LitWithTan";
    spec_with_tan.vs_inputs = {{gfx::Semantic::Position, 0, 0, 3},
                               {gfx::Semantic::Normal, 0, 1, 3},
                               {gfx::Semantic::Tangent, 0, 2, 4}};
    Shader* sh_with_tan = make_test_shader(spy, j, spec_with_tan);
    Material* mat_with_tan = make_material(j, sh_with_tan, {1, 1, 1, 1});

    add_light(j, Light::Directional, {0, 0, -5}, 10.0f, {1, 1, 1, 1});
    add_mesh_object(j, mesh_nt, mat_with_tan, {0, 0, 1});  // has N+T, VS reads N+T -> 3 streams (no default stream)
    add_mesh_object(j, mesh_n, mat_no_tan, {0, 0, 2});     // has N, VS reads N only -> 2 streams (no dummy T stream!)
    add_mesh_object(j, mesh_n, mat_with_tan, {0, 0, 3});   // has N, VS reads N+T -> 3 streams (adds default T stream!)
    add_mesh_object(j, mesh_p, mat_no_tan, {0, 0, 4});     // has P only, VS reads N -> 2 streams (adds default N stream!)

    // Pre-upload mesh geometry so geometry_pool already has a live vertex page, then verify
    // with_default_normals() suballocates its 32-byte default normal+tangent record from that page
    // with ZERO standalone create_buffer calls.
    {
        detail::MeshCall warm;
        expect(mesh_nt->geometry(0, warm.call, warm.attribs), "normals fast path: warm mesh_nt");
        expect(mesh_n->geometry(0, warm.call, warm.attribs), "normals fast path: warm mesh_n");
        expect(mesh_p->geometry(0, warm.call, warm.attribs), "normals fast path: warm mesh_p");
    }
    const int cb_before = spy.create_buffer_calls;
    const size_t vpages_before = geometry::stats(gfx::BufferKind::Vertex).pages;
    const int64_t live_vb_before = gfx::counters().buffers_live[int(gfx::BufferKind::Vertex)];

    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);

    expect_eq(spy.create_buffer_calls, cb_before,
              "normals fast path: with_default_normals creates 0 standalone buffers when vertex page is live");
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).pages, vpages_before,
              "normals fast path: with_default_normals reuses existing geometry_pool vertex page");
    expect_eq(gfx::counters().buffers_live[int(gfx::BufferKind::Vertex)], live_vb_before,
              "normals fast path: with_default_normals does not increase live vertex buffer count");

    expect_eq(spy.draws.size(), size_t(4), "normals fast path: 4 lit draws submitted");
    if (spy.draws.size() != 4) return;
    expect_eq(spy.draws[0].stream_count, 3, "normals fast path: N+T mesh skips default stream injection");
    expect_eq(spy.draws[1].stream_count, 2,
              "normals fast path: Normal-only mesh with non-tangent VS skips dummy Tangent stream");
    expect_eq(spy.draws[2].stream_count, 3,
              "normals fast path: Normal-only mesh with tangent-reading VS injects default Tangent stream");
    expect_eq(spy.draws[3].stream_count, 2,
              "normals fast path: Position-only mesh injects default Normal stream");

    gfx::Buffer* pool_vb0 = geometry::buffer(gfx::BufferKind::Vertex, 0);
    expect(spy.draws[2].streams[2].buffer == pool_vb0 && spy.draws[2].streams[2].stride == 0u,
           "normals fast path: default Tangent stream binds pooled geometry_pool vertex page with stride 0");
    expect(spy.draws[3].streams[1].buffer == pool_vb0 && spy.draws[3].streams[1].stride == 0u &&
               spy.draws[3].streams[1].offset == spy.draws[2].streams[2].offset,
           "normals fast path: default Normal stream shares exact pooled buffer and offset");
    if (auto* tb = dynamic_cast<TestBuffer*>(pool_vb0)) {
        const uint32_t off = spy.draws[3].streams[1].offset;
        const float expected[8] = {0, 0, -1, 0, 1, 0, 0, -1};
        expect(off > 0u && (off % 16u) == 0u && off + sizeof(expected) <= tb->data.size() &&
                   std::memcmp(tb->data.data() + off, expected, sizeof(expected)) == 0,
               "normals fast path: pooled default normal/tangent payload matches {0,0,-1,0, 1,0,0,-1}");
    }

    // Pool reset + sentinel at page 0 offset 0 on same SpyDevice: with_default_normals re-allocates
    // cleanly without aliasing page 0 offset 0, and falls back gracefully when geometry_pool fails.
    }
    {
        ObjectJanitor j_sub;
        Camera* cam_sub = make_ortho_camera(j_sub, 10.0f);
        Mesh* mesh_p_sub = make_mesh(j_sub, false, false);
        LitShaderSpec spec_no_tan;
        spec_no_tan.name = "LitNoTanReset";
        spec_no_tan.vs_inputs = {{gfx::Semantic::Position, 0, 0, 3}, {gfx::Semantic::Normal, 0, 1, 3}};
        Shader* sh_sub = make_test_shader(spy, j_sub, spec_no_tan);
        Material* mat_sub = make_material(j_sub, sh_sub, {1, 1, 1, 1});
        add_light(j_sub, Light::Directional, {0, 0, -5}, 10.0f, {1, 1, 1, 1});
        add_mesh_object(j_sub, mesh_p_sub, mat_sub, {0, 0, 4});

        geometry::reset_for_device_change();
        const float sentinel[8] = {5, 5, 5, 5, 4, 4, 4, 4};
        geometry::Span pre;
        expect(geometry::alloc(gfx::BufferKind::Vertex, sentinel, sizeof(sentinel), pre) &&
                   pre.page == 0 && pre.offset == 0,
               "normals fast path: sentinel occupies page 0 offset 0 after reset");
        detail::MeshCall warm;
        expect(mesh_p_sub->geometry(0, warm.call, warm.attribs), "normals fast path: upload mesh_p after reset");

        // Failure fallback: when geometry_pool fails the default-normals alloc, draw still emits without extra stream.
        geometry::fail_next_allocs(1);
        spy.reset_recording();
        prepare_camera_render(cam_sub);
        render_camera_scene(cam_sub);
        geometry::fail_next_allocs(0);
        expect_eq(spy.draws.size(), size_t(1), "normals fast path: fallback draw still emits on alloc failure");
        if (spy.draws.size() == 1) {
            expect_eq(spy.draws[0].stream_count, 1,
                      "normals fast path: alloc failure falls back to original 1-stream DrawCall");
        }

        // Next draw recovers cleanly and allocates at a non-zero offset (no page 0 offset 0 aliasing).
        const int cb_rec = spy.create_buffer_calls;
        spy.reset_recording();
        prepare_camera_render(cam_sub);
        render_camera_scene(cam_sub);
        expect_eq(spy.create_buffer_calls, cb_rec, "normals fast path: recovery adds 0 standalone buffers");
        expect_eq(spy.draws.size(), size_t(1), "normals fast path: recovery draw emits");
        if (spy.draws.size() == 1) {
            expect_eq(spy.draws[0].stream_count, 2, "normals fast path: recovery restores default Normal stream");
            expect(spy.draws[0].streams[1].buffer == geometry::buffer(gfx::BufferKind::Vertex, pre) &&
                       spy.draws[0].streams[1].offset >= sizeof(sentinel),
                   "normals fast path: recovery re-allocates at non-zero offset with zero aliasing");
        }
    }

    // Pre-existing Mesh* across geometry::reset_for_device_change() on the same SpyDevice:
    // submesh_index_info_on() must check gc.pool_gen so it never returns a freed/stale sub0_index_buffer,
    // and gen == 0 spans must never bypass geometry_pool generation checks.
    {
        ObjectJanitor j_pre;
        Camera* cam_pre = make_ortho_camera(j_pre, 10.0f);
        Mesh* mesh_pre = make_mesh(j_pre, false, false);
        LitShaderSpec spec_pre;
        spec_pre.name = "LitPreExistingReset";
        spec_pre.vs_inputs = {{gfx::Semantic::Position, 0, 0, 3}, {gfx::Semantic::Normal, 0, 1, 3}};
        Shader* sh_pre = make_test_shader(spy, j_pre, spec_pre);
        Material* mat_pre = make_material(j_pre, sh_pre, {1, 1, 1, 1});
        add_light(j_pre, Light::Directional, {0, 0, -5}, 10.0f, {1, 1, 1, 1});
        add_mesh_object(j_pre, mesh_pre, mat_pre, {0, 0, 4});

        spy.reset_recording();
        prepare_camera_render(cam_pre);
        render_camera_scene(cam_pre);
        expect_eq(spy.draws.size(), size_t(1), "pre-existing mesh reset: initial draw emits");

        // Reset the pool on the same SpyDevice and occupy page 0 offset 0 in both VB and IB pools.
        geometry::reset_for_device_change();
        const float vb_sentinel[8] = {7, 7, 7, 7, 8, 8, 8, 8};
        const uint16_t ib_sentinel[8] = {9, 9, 9, 9, 9, 9, 9, 9};
        geometry::Span pre_vb, pre_ib;
        expect(geometry::alloc(gfx::BufferKind::Vertex, vb_sentinel, sizeof(vb_sentinel), pre_vb) &&
                   pre_vb.page == 0 && pre_vb.offset == 0 && pre_vb.gen != 0,
               "pre-existing mesh reset: VB sentinel occupies page 0 offset 0");
        expect(geometry::alloc(gfx::BufferKind::Index, ib_sentinel, sizeof(ib_sentinel), pre_ib) &&
                   pre_ib.page == 0 && pre_ib.offset == 0 && pre_ib.gen != 0,
               "pre-existing mesh reset: IB sentinel occupies page 0 offset 0");

        // Span with gen == 0 must be rejected by both buffer() and release().
        geometry::Span zero_gen;
        zero_gen.page = pre_vb.page;
        zero_gen.offset = pre_vb.offset;
        zero_gen.gen = 0;
        const size_t vspans_before = geometry::stats(gfx::BufferKind::Vertex).spans;
        expect(geometry::buffer(gfx::BufferKind::Vertex, zero_gen) == nullptr,
               "geometry_pool: gen==0 Span is rejected by buffer()");
        geometry::release(gfx::BufferKind::Vertex, zero_gen, sizeof(vb_sentinel));
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans_before,
                  "geometry_pool: gen==0 Span is rejected by release()");

        // Direct submesh_index_info() on pre-existing mesh_pre must re-upload into the new pool generation.
        gfx::Buffer* ib_after = nullptr;
        bool idx32 = false;
        gfx::Topology topo = gfx::Topology::Triangles;
        int32_t base_v = 0;
        uint32_t first_idx = 0, idx_cnt = 0;
        expect(mesh_pre->submesh_index_info(0, ib_after, idx32, topo, base_v, first_idx, idx_cnt),
               "pre-existing mesh reset: submesh_index_info succeeds after pool reset");
        expect(ib_after == geometry::buffer(gfx::BufferKind::Index, pre_ib) && first_idx >= 8u,
               "pre-existing mesh reset: submesh_index_info returns live new-generation IB without stale aliasing");

        // Re-rendering the pre-existing mesh_pre emits a draw with live new-generation VB and IB.
        spy.reset_recording();
        prepare_camera_render(cam_pre);
        render_camera_scene(cam_pre);
        expect_eq(spy.draws.size(), size_t(1), "pre-existing mesh reset: re-render emits 1 draw");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].index_buffer == geometry::buffer(gfx::BufferKind::Index, pre_ib) &&
                       spy.draws[0].first_index >= 8u,
                   "pre-existing mesh reset: re-render binds live new-generation index buffer");
            expect(spy.draws[0].stream_count == 2 &&
                       spy.draws[0].streams[0].buffer == geometry::buffer(gfx::BufferKind::Vertex, pre_vb) &&
                       spy.draws[0].streams[0].offset >= sizeof(vb_sentinel) &&
                       spy.draws[0].streams[1].buffer == geometry::buffer(gfx::BufferKind::Vertex, pre_vb) &&
                       spy.draws[0].streams[1].offset >= sizeof(vb_sentinel),
                   "pre-existing mesh reset: re-render binds live new-generation vertex & default-normal buffers");
        }
    }
}

// 6. Static-batch scan skip (batch_count == 0) and full coalescing + ForwardAdd batching (batch_count > 0).
void test_static_batch_skip_and_coalesce(SpyDevice& spy) {
    // 6a. No static-batched opaque meshes (batch_count == 0): draws all 3 normally.
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh = make_test_shader(spy, j, make_spec("NoBatchLit", 2000));
        Material* mat = make_material(j, sh, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);
        add_mesh_object(j, mesh, mat, {0, 0, 1});
        add_mesh_object(j, mesh, mat, {1, 0, 2});
        add_mesh_object(j, mesh, mat, {2, 0, 3});
        add_light(j, Light::Point, {1, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.draws.size(), size_t(6), "static skip: 3 non-batched meshes emit 3 Base + 3 Add");
        if (spy.draws.size() != 6) return;
        expect(spy.draws[0].range_count == 0 && spy.draws[3].range_count == 0,
               "static skip: no static-batch range coalescing when batch_count == 0");
    }

    // 6b. Static-batched opaque lit meshes (batch_count == 1): coalesced into 1 range draw per pass + deferred Add!
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh = make_test_shader(spy, j, make_spec("BatchLit", 2000));
        Material* mat = make_material(j, sh, {1, 1, 1, 1});
        Mesh* combined = make_mesh(j, true, true, 3);
        for (int s = 0; s < 3; ++s) {
            MeshRenderer* mr = add_mesh_object(j, combined, mat, {0, 0, 0});
            mr->first_submesh = s;
            mr->batch_count = 1;
        }
        // Plus one non-static opaque lit mesh to verify both Base passes run before both Add passes!
        Mesh* single = make_mesh(j, true, true, 1);
        add_mesh_object(j, single, mat, {0, 0, 1});
        add_light(j, Light::Point, {0, 0, 1}, 10.0f, {0, 1, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        // 1 non-static Base + 1 coalesced static Base (9 indices) + 1 non-static Add + 1 coalesced static Add (9 indices).
        expect_eq(spy.draws.size(), size_t(4), "static coalesce + fwdadd: 2 Base + 2 Add draws");
        if (spy.draws.size() != 4) return;
        expect(spy.draws[0].state.zwrite && spy.draws[1].state.zwrite && !spy.draws[2].state.zwrite &&
                   !spy.draws[3].state.zwrite,
               "static coalesce + fwdadd: both Base draws precede both ForwardAdd draws");
        expect(spy.draws[1].range_count >= 1 && spy.draws[1].total_indices == 9u &&
                   spy.draws[3].range_count >= 1 && spy.draws[3].total_indices == 9u,
               "static coalesce + fwdadd: coalesced index ranges preserved across deferred ForwardAdd flush");
    }

    // 6c. SetStaticBatchInfo called during OnPreRender (after culling!) invalidates has_opaque_static_batch
    //     so draw_scene_list still discovers and coalesces the newly static-batched meshes (Finding #8).
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        LitShaderSpec unlit_spec = make_spec("PreRenderBatch", 2000);
        unlit_spec.has_add_pass = false;
        Shader* sh = make_test_shader(spy, j, unlit_spec);
        Material* mat = make_material(j, sh, {1, 1, 1, 1});
        Mesh* combined = make_mesh(j, true, true, 3);
        MeshRenderer* mrs[3] = {};
        for (int s = 0; s < 3; ++s) {
            mrs[s] = add_mesh_object(j, combined, mat, {0, 0, 0});
            // Initially batch_count == 0 during culling so cull.has_opaque_static_batch is false!
            mrs[s]->first_submesh = 0;
            mrs[s]->batch_count = 0;
        }

        CameraHooks hooks;
        hooks.pre_render = [&](Camera*) {
            for (int s = 0; s < 3; ++s) mrs[s]->set_static_batch_info(s, 1);
        };

        spy.reset_recording();
        prepare_camera_render(cam);
        render_frame_cameras({cam}, hooks, "test_sb_prerender");

        // All 3 submeshes must be coalesced into 1 ranged draw of 9 indices (NOT 3 separate draws)!
        expect_eq(spy.draws.size(), size_t(1),
                  "static batch OnPreRender: 3 meshes coalesced into 1 draw after post-cull SetStaticBatchInfo");
        if (spy.draws.size() == 1) {
            expect(spy.draws[0].range_count >= 1 && spy.draws[0].total_indices == 9u,
                   "static batch OnPreRender: coalesced ranged draw covers all 9 indices");
        }
    }
}

// 7. SkinnedMeshRenderer opaque lit draws preserve distinct transient/persistent VB slices across deferred ForwardAdd.
void test_skinned_opaque_forward_add_batch(SpyDevice& spy, int gpu_passes = 0, int scaled_passes = -1,
                                           int normal_pass = -1) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Shader* sh = make_test_shader(spy, j, make_spec("SkinnedLit", 2000));
    Material* mat = make_material(j, sh, {1, 1, 1, 1});

    for (int i = 0; i < gpu_passes; ++i) {
        for (auto& v : sh->data->subshaders[0].passes[i].vs.variants) {
            auto& p = *v.program;
            if (normal_pass >= 0) {
                p.inputs.push_back({gfx::Semantic::Position, 0, 0, 3});
                if (i == normal_pass) p.inputs.push_back({gfx::Semantic::Normal, 0, 1, 3});
            }
            p.inputs.push_back({gfx::Semantic::BlendIndices});
            p.inputs.push_back({gfx::Semantic::BlendWeight});
            const char* palette = i < scaled_passes ? "u_SkinBonesScaled" : "u_SkinBones";
            p.uniform_buffers.push_back({0, 3072, palette, {{palette, 0, 4, 192, true}}});
        }
    }
    // Two bones prevent the single-bone rigid shortcut.
    Mesh* smesh = make_mesh(j, true, true, 1);
    const float weights[12] = {0.7f, 0.3f, 0, 0,  0.4f, 0.6f, 0, 0,  0.5f, 0.5f, 0, 0};
    const uint32_t bidx[12] = {0, 1, 0, 0,  0, 1, 0, 0,  0, 1, 0, 0};
    smesh->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(weights), 3, false);
    smesh->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bidx), 3, false);
    smesh->set_bind_poses({Matrix4::identity(), Matrix4::identity()});

    auto add_skinned = [&](Vector3 root_pos, Vector3 bone1_off) -> SkinnedMeshRenderer* {
        auto* b0_go = j.track(new GameObject());
        auto* b0_tr = j.track(new Transform());
        b0_tr->local_position = root_pos;
        b0_go->add_component(b0_tr);

        auto* b1_go = j.track(new GameObject());
        auto* b1_tr = j.track(new Transform());
        b1_tr->local_position = {root_pos.x + bone1_off.x, root_pos.y + bone1_off.y, root_pos.z + bone1_off.z};
        if (scaled_passes >= 0) b1_tr->local_scale = {2, 2, 2};
        // Only the pass reading normals requires CPU deformation for this pose.
        if (normal_pass >= 0) b1_tr->local_scale = {1, 2, 3};
        b1_go->add_component(b1_tr);

        auto* go = j.track(new GameObject());
        auto* tr = j.track(new Transform());
        tr->local_position = root_pos;
        go->add_component(tr);
        auto* smr = j.track(new SkinnedMeshRenderer());
        smr->mesh_id = smesh->instance_id;
        smr->bone_ids = {b0_tr->instance_id, b1_tr->instance_id};
        smr->set_shared_material(0, mat);
        go->add_component(smr);
        return smr;
    };

    auto* first = add_skinned({-0.5f, 0.0f, 1.0f}, {0.2f, 0.0f, 0.0f});
    add_skinned({0.5f, 0.0f, 2.0f}, {-0.2f, 0.0f, 0.0f});
    if (gpu_passes == 1 && scaled_passes < 0 && gpu_skin_enabled()) {
        // A GPU base can need its first CPU skin stream while queuing ForwardAdd.
        // Force the allocation to flush an earlier mesh's pending light draws.
        ObjectJanitor scene;
        auto* plain = make_material(scene, make_test_shader(spy, scene, make_spec("Rigid")), {1, 1, 1, 1});
        auto* mesh = make_mesh(scene, true, true);
        for (int i = 1; i <= 3; ++i)
            add_light(scene, Light::Directional, {0, 0, -5}, 10, {1, 1, 1, 1}, float(i));
        prepare_camera_render(cam);
        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        auto& ring = detail::g_ring[int(gfx::BufferKind::Vertex)];
        expect(detail::ring_reserve(gfx::BufferKind::Vertex, ring.space.capacity(), true) == 0, "fill vertex ring");
        const auto epoch = ring.epoch;
        {
            detail::ScopedOpaqueForwardAddBatch batch;
            submit_mesh_draw(mesh, 0, Matrix4::identity(), plain, nullptr);
            expect(detail::g_opaque_fwdadd_has_pending, "rigid adds pending before lazy skin resolution");
            Matrix4 world = Matrix4::identity();
            world.m[12] = -0.5f;
            world.m[14] = 1.0f;
            detail::draw_mesh_renderer(first, world);
            expect(ring.epoch != epoch, "CPU fallback rolled the ring");
            expect_eq(spy.draws.size(), size_t(4), "rollover submitted both bases and only the old adds");
        }
        detail::set_opaque_forward_add_batch_for_test(-1);
        expect_eq(spy.draws.size(), size_t(6), "rollover preserves both CPU-skinned light draws");
        expect(std::count(spy.events.begin(), spy.events.end(), "SkinnedLit:AddDir") == 2,
               "both deferred draws belong to the mixed skin material");
    }
    add_light(j, Light::Point, {-3.0f, 0.0f, 1.5f}, 8.0f, {1, 0, 0, 1});
    add_light(j, Light::Point, {3.0f, 0.0f, 1.5f}, 8.0f, {0, 1, 0, 1});

    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    detail::set_opaque_forward_add_batch_for_test(-1);

    // 2 Skinned ForwardBase + 4 Skinned ForwardAdd (2 per light).
    expect_eq(spy.draws.size(), size_t(6), "skinned batch: 2 Base + 4 Add draws");
    if (spy.draws.size() != 6) return;
    expect(spy.draws[0].state.zwrite && spy.draws[1].state.zwrite && !spy.draws[2].state.zwrite &&
               !spy.draws[3].state.zwrite && !spy.draws[4].state.zwrite && !spy.draws[5].state.zwrite,
           "skinned batch: both skinned ForwardBase draws precede all 4 ForwardAdd draws");
    if (scaled_passes >= 0)
        gpu_passes = env_switch("RADICAL_GPU_SKIN_SCALED", true) ? scaled_passes : 0;
    if (gpu_passes && gpu_skin_enabled()) {
        if (gpu_passes == 2 && normal_pass < 0)
            expect(first->skin_cache_.stream.buffer == nullptr, "GPU-only passes skip CPU skin ring");
        for (size_t i = 0; i < 6; ++i) {
            const auto& d = spy.draws[i];
            const int pass = i < 2 ? 0 : 1;
            if (pass >= gpu_passes || pass == normal_pass) {
                expect(d.palette.empty(), "unsupported or inverse-transpose pass falls back to CPU");
                continue;
            }
            expect(d.palette.size() == 6, "submitted palette survives deferred draw");
            if (d.palette.size() == 6)
                expect(std::fabs(d.palette[3].w - (i % 2 ? -0.2f : 0.2f)) < 1e-5f, "own renderer palette");
            int indices = -1, weights = -1;
            for (const auto& a : d.attribs) {
                if (a.semantic == gfx::Semantic::BlendIndices && a.format == gfx::AttribFormat::UInt8 && !a.offset)
                    indices = a.stream;
                if (a.semantic == gfx::Semantic::BlendWeight && a.format == gfx::AttribFormat::Float16 && a.offset == 4)
                    weights = a.stream;
            }
            expect(indices >= 0 && indices == weights && d.streams[indices].stride == 12 &&
                   d.streams[indices].buffer->usage == gfx::BufferUsage::Static, "shared static skin stream");
        }
        return;
    }
    for (const auto& d : spy.draws) expect(d.palette.empty(), "CPU fallback has no palette");
    // Mixed palette support can put the CPU position in a replacement
    // stream. Verify the stream actually referenced by the position input.
    auto position = [](const RecordedDraw& draw) {
        for (const auto& a : draw.attribs)
            if (a.semantic == gfx::Semantic::Position) return draw.streams[a.stream];
        return gfx::VertexStream{};
    };
    const gfx::VertexStream s0 = position(spy.draws[0]);
    const gfx::VertexStream s1 = position(spy.draws[1]);
    expect(s0.buffer != nullptr && s1.buffer != nullptr &&
               (s0.buffer != s1.buffer || s0.offset != s1.offset),
           "skinned batch: two skinned meshes hold distinct VB slices in the transient ring");
    // Each deferred ForwardAdd draw must reference the exact VB slice of its corresponding skinned mesh!
    expect(position(spy.draws[2]).buffer == s0.buffer && position(spy.draws[2]).offset == s0.offset &&
               position(spy.draws[3]).buffer == s1.buffer && position(spy.draws[3]).offset == s1.offset &&
               position(spy.draws[4]).buffer == s0.buffer && position(spy.draws[4]).offset == s0.offset &&
               position(spy.draws[5]).buffer == s1.buffer && position(spy.draws[5]).offset == s1.offset,
           "skinned batch: deferred ForwardAdd draws retain exact intact skinned VB slices");
}

}  // namespace

// 11. ForwardAdd ZWrite On with non-discarding ForwardBase (!may_discard) defers cleanly,
//     while conservative default (may_discard = true) still acts as a flush barrier.
void test_opaque_forward_add_zwrite_may_discard_guard(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    LitShaderSpec spec = make_spec("Test/WallFloorTriLike", 2000);
    spec.add_zwrite = true;
    spec.base_may_discard = false;
    Shader* sh = make_test_shader(spy, j, spec);
    Material* mat = make_material(j, sh, {1, 1, 1, 1});
    Mesh* meshA = make_mesh(j, true, true);
    Mesh* meshB = make_mesh(j, true, true);
    add_mesh_object(j, meshA, mat, {-0.5f, 0.0f, 1.0f});
    add_mesh_object(j, meshB, mat, {0.5f, 0.0f, 2.0f});
    add_light(j, Light::Point, {0.0f, 0.0f, 1.5f}, 10.0f, {1, 0, 0, 1});

    detail::set_dynamic_batching_3d_for_test(0);
    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    detail::set_opaque_forward_add_batch_for_test(-1);
    detail::set_dynamic_batching_3d_for_test(-1);

    expect_eq(spy.draws.size(), size_t(4), "add_zwrite + !may_discard: 2 Base + 2 deferred Add draws");
    if (spy.draws.size() == 4) {
        expect(spy.draws[0].ps->debug_name == "Test/WallFloorTriLike:Base" &&
                   spy.draws[1].ps->debug_name == "Test/WallFloorTriLike:Base" &&
                   spy.draws[2].ps->debug_name == "Test/WallFloorTriLike:AddPoint" &&
                   spy.draws[3].ps->debug_name == "Test/WallFloorTriLike:AddPoint",
               "add_zwrite + !may_discard: both ForwardBase passes precede deferred ForwardAdd passes");
    }
}

// 12. flush_opaque_forward_add() CPU dynamic batching merges mixed small meshes AND negative-scale
//     mirrored meshes sharing (light_index, material) even when distinct per-object SH prevents ForwardBase batching.
void test_opaque_forward_add_cpu_merge_mixed_and_neg_det(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    LitShaderSpec spec = make_spec("Test/ShutterMerged", 2000);
    spec.add_zwrite = true;
    spec.base_may_discard = false;
    Shader* sh = make_test_shader(spy, j, spec);
    Material* mat = make_material(j, sh, {1, 1, 1, 1});
    Mesh* meshA = make_mesh(j, true, true);
    Mesh* meshB = make_mesh(j, true, true);

    // Three separate meshes: two different meshes (pos det) + one mirrored neg_det mesh.
    // Place an unrelated opaque barrier material in between so draw_scene_list cannot merge ForwardBase,
    // forcing flush_opaque_forward_add() to merge all 3 ForwardAdd draws per light!
    Shader* shSep = make_test_shader(spy, j, make_spec("Test/Separator", 2000));
    Material* matSep = make_material(j, shSep, {0.5f, 0.5f, 0.5f, 1});

    add_mesh_object(j, meshA, mat, {-1.0f, 0.0f, 1.0f});
    add_mesh_object(j, meshA, matSep, {0.0f, 1.0f, 1.5f});
    add_mesh_object(j, meshB, mat, {0.0f, 0.0f, 2.0f});
    add_mesh_object(j, meshA, matSep, {0.0f, -1.0f, 2.5f});
    auto* mr_neg = add_mesh_object(j, meshB, mat, {1.0f, 0.0f, 3.0f});
    mr_neg->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};

    // Two localized point lights with distinct scissor rects.
    add_light(j, Light::Point, {-4.0f, 0.0f, 2.0f}, 9.0f, {1, 0, 0, 1});
    add_light(j, Light::Point, {4.0f, 0.0f, 2.0f}, 9.0f, {0, 1, 0, 1});

    detail::set_dynamic_batching_3d_for_test(1);
    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    detail::set_opaque_forward_add_batch_for_test(-1);
    detail::set_dynamic_batching_3d_for_test(-1);

    // Count Test/ShutterMerged:AddPoint draws: 3 meshes x 2 lights = 6 raw adds -> MUST merge to 2 draws (1 per light, 9 indices each)!
    std::vector<const RecordedDraw*> merged_adds;
    for (const auto& d : spy.draws) {
        if (d.ps && d.ps->debug_name == "Test/ShutterMerged:AddPoint") merged_adds.push_back(&d);
    }
    expect_eq(merged_adds.size(), size_t(2),
              "fwdadd CPU merge: 3 mixed/neg_det meshes x 2 lights collapse into 2 merged Add draws (1 per light)");
    if (merged_adds.size() == 2) {
        expect_eq(merged_adds[0]->index_count, uint32_t(9), "fwdadd CPU merge: light 0 merged draw has 9 indices (3 tris)");
        expect_eq(merged_adds[1]->index_count, uint32_t(9), "fwdadd CPU merge: light 1 merged draw has 9 indices (3 tris)");
        expect(!same_viewport(merged_adds[0]->scissor, merged_adds[1]->scissor),
               "fwdadd CPU merge: merged draws retain distinct per-light scissor rects");
        // Verify neg_det mesh (3rd triangle) got flipped winding (6,8,7) and negated tangent.w (-1) inside the merged IB/VB!
        const auto* ib_buf = static_cast<const TestBuffer*>(merged_adds[0]->index_buffer);
        const uint16_t* ib = reinterpret_cast<const uint16_t*>(ib_buf->data.data()) + merged_adds[0]->first_index;
        expect(ib[0] == 0 && ib[1] == 1 && ib[2] == 2 && ib[3] == 3 && ib[4] == 4 && ib[5] == 5 &&
                   ib[6] == 6 && ib[7] == 8 && ib[8] == 7,
               "fwdadd CPU merge: pos_det triangles keep (0,1,2) while neg_det triangle flips to (6,8,7)");
        int s_tan = -1;
        for (const auto& a : merged_adds[0]->attribs)
            if (a.semantic == gfx::Semantic::Tangent) s_tan = a.stream;
        expect(s_tan >= 0, "fwdadd CPU merge: tangent stream preserved");
        if (s_tan >= 0) {
            const auto* tb = static_cast<const TestBuffer*>(merged_adds[0]->streams[s_tan].buffer);
            Vector4 t_pos{}, t_neg{};
            std::memcpy(&t_pos, tb->data.data() + merged_adds[0]->streams[s_tan].offset + 0 * 16, 16);
            std::memcpy(&t_neg, tb->data.data() + merged_adds[0]->streams[s_tan].offset + 6 * 16, 16);
            expect(std::fabs(t_pos.w - 1.0f) < 1e-5f && std::fabs(t_neg.w + 1.0f) < 1e-5f,
                   "fwdadd CPU merge: pos_det keeps tangent.w=+1 and neg_det flips tangent.w=-1");
        }
    }
}

// 13. flush_opaque_forward_add() GPU instancing merges >300-vertex identical rigid meshes (e.g. Chair2 vc=296, dic=0)
//     into 1 instanced draw per light with exact InstanceRows and zero CPU vertex transforms, while keeping neg_det separate.
void test_opaque_forward_add_gpu_instancing(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    LitShaderSpec spec = make_spec("Test/InstancedChair", 2000);
    spec.vs_inputs = {
        {gfx::Semantic::Position, 0},
        {gfx::Semantic::Normal, 0},
        {gfx::Semantic::TexCoord, 4},
        {gfx::Semantic::TexCoord, 5},
        {gfx::Semantic::TexCoord, 6},
    };
    Shader* sh = make_test_shader(spy, j, spec);
    Material* mat = make_material(j, sh, {1, 1, 1, 1});

    // Build a 320-vertex mesh (>300 verts so dynamic_batch_index_count() == 0, forcing GPU instancing!).
    auto* big_mesh = j.track(new Mesh());
    std::vector<Vector3> pos(320, {0, 0, 0});
    std::vector<Vector3> nrm(320, {0, 0, -1});
    pos[0] = {-0.5f, -0.5f, 0.0f};
    pos[1] = {0.5f, -0.5f, 0.0f};
    pos[2] = {0.0f, 0.5f, 0.0f};
    big_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), 320, true);
    big_mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), 320, false);
    big_mesh->set_submesh_count(1);
    const uint32_t idx[3] = {0, 1, 2};
    big_mesh->set_indices(0, 0, idx, 3, true, 0);
    expect_eq(big_mesh->dynamic_batch_index_count(), uint32_t(0), "fwdadd GPU inst: 320-vert mesh has dic=0");

    // 3 positive-det instances + 1 negative-det instance, separated by another material so ForwardBase doesn't instance.
    Shader* shSep = make_test_shader(spy, j, make_spec("Test/InstSep", 2000));
    Material* matSep = make_material(j, shSep, {0.2f, 0.2f, 0.2f, 1});
    add_mesh_object(j, big_mesh, mat, {-2.0f, 0.0f, 1.0f});
    add_mesh_object(j, make_mesh(j, true, false), matSep, {0.0f, 2.0f, 1.5f});
    add_mesh_object(j, big_mesh, mat, {0.0f, 0.0f, 2.0f});
    add_mesh_object(j, make_mesh(j, true, false), matSep, {0.0f, -2.0f, 2.5f});
    add_mesh_object(j, big_mesh, mat, {2.0f, 0.0f, 3.0f});
    auto* mr_neg = add_mesh_object(j, big_mesh, mat, {3.0f, 0.0f, 3.5f});
    mr_neg->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};

    add_light(j, Light::Point, {0.0f, 0.0f, 2.0f}, 12.0f, {1, 0.5f, 0, 1});

    spy.allow_instancing = true;
    detail::set_dynamic_batching_3d_for_test(1);
    detail::set_opaque_forward_add_batch_for_test(1);
    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);
    detail::set_opaque_forward_add_batch_for_test(-1);
    detail::set_dynamic_batching_3d_for_test(-1);
    spy.allow_instancing = false;

    std::vector<const RecordedDraw*> chair_adds;
    for (const auto& d : spy.draws) {
        if (d.ps && d.ps->debug_name == "Test/InstancedChair:AddPoint") chair_adds.push_back(&d);
    }
    expect_eq(chair_adds.size(), size_t(2),
              "fwdadd GPU inst: 3 pos_det (>300v) merge into 1 instanced draw + 1 separate neg_det draw");
    if (chair_adds.size() == 2) {
        const RecordedDraw* inst = chair_adds[0]->instance_count > 1 ? chair_adds[0] : chair_adds[1];
        const RecordedDraw* single = chair_adds[0]->instance_count > 1 ? chair_adds[1] : chair_adds[0];
        expect_eq(inst->instance_count, uint32_t(3), "fwdadd GPU inst: instanced draw has instance_count == 3");
        expect_eq(single->instance_count, uint32_t(1), "fwdadd GPU inst: neg_det mesh draws uninstanced");
        int inst_stream = -1;
        for (const auto& a : inst->attribs)
            if (a.semantic == gfx::Semantic::TexCoord && a.index == 4) inst_stream = a.stream;
        expect(inst_stream >= 0 && inst->streams[inst_stream].instanced && inst->streams[inst_stream].stride == 48u,
               "fwdadd GPU inst: TEXCOORD4/5/6 bound as 48-byte InstanceRows stream");
        if (inst_stream >= 0) {
            const auto* ibuf = static_cast<const TestBuffer*>(inst->streams[inst_stream].buffer);
            float xs[3];
            for (int i = 0; i < 3; ++i) {
                float row0[4];
                std::memcpy(row0, ibuf->data.data() + inst->streams[inst_stream].offset + size_t(i) * 48, 16);
                xs[i] = row0[3];
            }
            expect(std::fabs(xs[0] + 2.0f) < 1e-5f && std::fabs(xs[1] - 0.0f) < 1e-5f &&
                       std::fabs(xs[2] - 2.0f) < 1e-5f,
                   "fwdadd GPU inst: InstanceRows translations match (-2, 0, +2)");
        }
    }
}

// 14. O(run_len) GPU instancing groups interleaved meshes in exact first-appearance order, preserves
//     ascending member order within each group, leaves singletons uninstanced, and reuses cached PassCache state.
void test_opaque_forward_add_gpu_instancing_multi_mesh_order_and_cache(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    LitShaderSpec spec = make_spec("Test/InstancedMultiOrder", 2000);
    spec.vs_inputs = {
        {gfx::Semantic::Position, 0},
        {gfx::Semantic::Normal, 0},
        {gfx::Semantic::TexCoord, 4},
        {gfx::Semantic::TexCoord, 5},
        {gfx::Semantic::TexCoord, 6},
    };
    Shader* sh = make_test_shader(spy, j, spec);
    Material* mat = make_material(j, sh, {1, 1, 1, 1});

    auto make_big_mesh = [&](float off_y) {
        auto* m = j.track(new Mesh());
        std::vector<Vector3> pos(320, {0, off_y, 0});
        std::vector<Vector3> nrm(320, {0, 0, -1});
        pos[0] = {-0.5f, off_y - 0.5f, 0.0f};
        pos[1] = {0.5f, off_y - 0.5f, 0.0f};
        pos[2] = {0.0f, off_y + 0.5f, 0.0f};
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), 320, true);
        m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), 320, false);
        m->set_submesh_count(1);
        const uint32_t idx[3] = {0, 1, 2};
        m->set_indices(0, 0, idx, 3, true, 0);
        return m;
    };
    Mesh* meshA = make_big_mesh(0.0f);
    Mesh* meshB = make_big_mesh(0.25f);
    Mesh* meshC = make_big_mesh(0.5f);

    // Interleaved draw order: A(-3), B(-1), C(0), A(+1), B(+2), A(+3)
    add_mesh_object(j, meshA, mat, {-3.0f, 0.0f, 1.0f});
    add_mesh_object(j, meshB, mat, {-1.0f, 0.0f, 1.5f});
    add_mesh_object(j, meshC, mat, {0.0f, 0.0f, 2.0f});
    add_mesh_object(j, meshA, mat, {1.0f, 0.0f, 2.5f});
    add_mesh_object(j, meshB, mat, {2.0f, 0.0f, 3.0f});
    add_mesh_object(j, meshA, mat, {3.0f, 0.0f, 3.5f});
    add_light(j, Light::Point, {0.0f, 0.0f, 2.0f}, 12.0f, {1, 0.5f, 0, 1});

    spy.allow_instancing = true;
    detail::set_dynamic_batching_3d_for_test(0);
    detail::set_opaque_forward_add_batch_for_test(1);

    for (int frame = 0; frame < 2; ++frame) {
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        std::vector<const RecordedDraw*> adds;
        for (const auto& d : spy.draws)
            if (d.ps && d.ps->debug_name == "Test/InstancedMultiOrder:AddPoint") adds.push_back(&d);
        expect_eq(adds.size(), size_t(3),
                  frame == 0 ? "fwdadd O(N) inst frame0: A(3)+B(2)+C(1) emit 3 draws"
                             : "fwdadd O(N) inst frame1 (cached PassCache): A(3)+B(2)+C(1) emit 3 draws");
        if (adds.size() == 3) {
            expect_eq(adds[0]->instance_count, uint32_t(3), "fwdadd O(N) inst: MeshA group (3) emitted first");
            expect_eq(adds[1]->instance_count, uint32_t(2), "fwdadd O(N) inst: MeshB group (2) emitted second");
            expect_eq(adds[2]->instance_count, uint32_t(1), "fwdadd O(N) inst: MeshC singleton (1) emitted third");
            auto read_xs = [](const RecordedDraw& d) {
                std::vector<float> out;
                int s = -1;
                for (const auto& a : d.attribs)
                    if (a.semantic == gfx::Semantic::TexCoord && a.index == 4) s = a.stream;
                if (s >= 0) {
                    const auto* ibuf = static_cast<const TestBuffer*>(d.streams[s].buffer);
                    for (uint32_t i = 0; i < d.instance_count; ++i) {
                        float row0[4];
                        std::memcpy(row0, ibuf->data.data() + d.streams[s].offset + size_t(i) * 48, 16);
                        out.push_back(row0[3]);
                    }
                }
                return out;
            };
            auto xa = read_xs(*adds[0]);
            auto xb = read_xs(*adds[1]);
            expect(xa.size() == 3 && std::fabs(xa[0] + 3.0f) < 1e-5f && std::fabs(xa[1] - 1.0f) < 1e-5f &&
                       std::fabs(xa[2] - 3.0f) < 1e-5f,
                   "fwdadd O(N) inst: MeshA instance order preserved (-3, +1, +3)");
            expect(xb.size() == 2 && std::fabs(xb[0] + 1.0f) < 1e-5f && std::fabs(xb[1] - 2.0f) < 1e-5f,
                   "fwdadd O(N) inst: MeshB instance order preserved (-1, +2)");
        }
    }

    detail::set_opaque_forward_add_batch_for_test(-1);
    detail::set_dynamic_batching_3d_for_test(-1);
    spy.allow_instancing = false;
}

// Regression test for GXM BorrowedGuard semantics: backends that expire borrowed CB pointers
// after each draw() must still receive valid camera, material, and light CBs (not cleared/empty)
// on continuation draws 2..N of an unbatched ForwardAdd same-run group.
void test_borrowed_cb_expiration_across_run(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    auto spec = make_spec("Test/BorrowedExpireRun", 2000);
    Shader* sh = make_test_shader(spy, j, spec);
    // Add a separate invariant vertex camera CB (slot 1: unity_MatrixVP) to every Add variant
    // so the ForwardAdd PassDrawPlan has BOTH a per-draw VS CB (slot 0: unity_ObjectToWorld),
    // an invariant VS CB (slot 1: unity_MatrixVP), and an invariant PS CB (slot 0: _Color + light).
    for (auto& vs : sh->data->subshaders[0].passes[1].vs.variants) {
        CBLayout cb1;
        cb1.slot = 1;
        cb1.size = 64;
        cb1.params.push_back(make_mat4_param("unity_MatrixVP", 0));
        vs.cbs.push_back(std::move(cb1));
    }
    Material* mat = make_material(j, sh, {0.75f, 0.5f, 0.25f, 1.0f});
    // 3 distinct uninstanced meshes (>300 verts so no CPU dynamic batching, distinct meshes so no instancing)
    // sharing the exact same ForwardAdd run.
    auto make_distinct = [&](float y_off) {
        Mesh* m = j.track(new Mesh());
        std::vector<Vector3> pos(320, {0, y_off, 0});
        std::vector<Vector3> nrm(320, {0, 0, -1});
        pos[0] = {-0.5f, y_off - 0.5f, 0.0f};
        pos[1] = {0.5f, y_off - 0.5f, 0.0f};
        pos[2] = {0.0f, y_off + 0.5f, 0.0f};
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), 320, true);
        m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), 320, false);
        m->set_submesh_count(1);
        const uint32_t idx[3] = {0, 1, 2};
        m->set_indices(0, 0, idx, 3, true, 0);
        return m;
    };
    add_mesh_object(j, make_distinct(0.0f), mat, {-2.0f, 0.0f, 1.0f});
    add_mesh_object(j, make_distinct(0.2f), mat, {0.5f, 0.0f, 2.0f});
    add_mesh_object(j, make_distinct(0.4f), mat, {3.0f, 0.0f, 3.0f});
    add_light(j, Light::Point, {0.0f, 0.0f, 2.0f}, 12.0f, {0.9f, 0.6f, 0.3f, 1.0f});

    spy.expire_borrowed_after_draw = true;
    spy.allow_instancing = false;
    detail::set_dynamic_batching_3d_for_test(0);
    detail::set_opaque_forward_add_batch_for_test(1);

    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);

    std::vector<const RecordedDraw*> adds;
    int base_tex_binds_end = 0;
    for (const auto& d : spy.draws) {
        if (d.ps && d.ps->debug_name == "Test/BorrowedExpireRun:Base") base_tex_binds_end = d.tex_binds_before;
        if (d.ps && d.ps->debug_name == "Test/BorrowedExpireRun:AddPoint") adds.push_back(&d);
    }
    expect_eq(adds.size(), size_t(3), "borrowed CB expiration: 3 unbatched ForwardAdd draws in same run");
    if (adds.size() == 3) {
        // Texture batch bound once on the first draw of the ForwardAdd run, then reused on draws 1 & 2.
        expect_eq(adds[0]->tex_binds_before - base_tex_binds_end, 1,
                  "borrowed CB expiration: draw 0 binds ForwardAdd texture batch once");
        expect_eq(adds[1]->tex_binds_before, adds[0]->tex_binds_before,
                  "borrowed CB expiration: continuation draw 1 reuses ForwardAdd texture batch (0 extra binds)");
        expect_eq(adds[2]->tex_binds_before, adds[0]->tex_binds_before,
                  "borrowed CB expiration: continuation draw 2 reuses ForwardAdd texture batch (0 extra binds)");

        const auto& vs1_ref = adds[0]->cbs.at({int(gfx::Stage::Vertex), 1});
        const auto& ps0_ref = adds[0]->cbs.at({int(gfx::Stage::Fragment), 0});
        const uint64_t vs0_ver0 = adds[0]->cb_vers.at({int(gfx::Stage::Vertex), 0});
        const uint64_t vs1_ver0 = adds[0]->cb_vers.at({int(gfx::Stage::Vertex), 1});
        const uint64_t ps0_ver0 = adds[0]->cb_vers.at({int(gfx::Stage::Fragment), 0});
        expect(vs0_ver0 != 0 && vs1_ver0 != 0 && ps0_ver0 != 0,
               "borrowed CB expiration: draw 0 CB versions are non-zero");
        expect_eq(vs1_ref.size(), size_t(64), "borrowed CB expiration: draw 0 VS camera CB present");
        expect_eq(ps0_ref.size(), size_t(64), "borrowed CB expiration: draw 0 PS material+light CB present");
        expect(std::fabs(read_f32(ps0_ref, 0) - 0.75f) < 1e-5f && std::fabs(read_f32(ps0_ref, 32) - 0.9f) < 1e-5f,
               "borrowed CB expiration: draw 0 PS _Color and _LightColor0 intact");
        for (size_t i = 1; i < 3; ++i) {
            const auto& vs0 = adds[i]->cbs.at({int(gfx::Stage::Vertex), 0});
            const auto& vs1 = adds[i]->cbs.at({int(gfx::Stage::Vertex), 1});
            const auto& ps0 = adds[i]->cbs.at({int(gfx::Stage::Fragment), 0});
            const uint64_t vs1_ver = adds[i]->cb_vers.at({int(gfx::Stage::Vertex), 1});
            const uint64_t ps0_ver = adds[i]->cb_vers.at({int(gfx::Stage::Fragment), 0});
            expect_eq(vs0.size(), size_t(64), "borrowed CB expiration: continuation VS object CB present");
            expect(vs1 == vs1_ref, "borrowed CB expiration: continuation VS camera CB byte-identical to draw 0");
            expect(ps0 == ps0_ref, "borrowed CB expiration: continuation PS material+light CB byte-identical to draw 0");
            expect(vs1_ver == vs1_ver0 && ps0_ver == ps0_ver0,
                   "borrowed CB expiration: invariant VS camera and PS material+light CB versions stay stable");
        }
        const uint64_t vs0_ver1 = adds[1]->cb_vers.at({int(gfx::Stage::Vertex), 0});
        const uint64_t vs0_ver2 = adds[2]->cb_vers.at({int(gfx::Stage::Vertex), 0});
        expect(vs0_ver0 != vs0_ver1 && vs0_ver1 != vs0_ver2 && vs0_ver0 != vs0_ver2,
               "borrowed CB expiration: per-draw VS object CB version advances on every continuation draw");
        // Verify the 3 draws still received their distinct per-draw object translations (-2, 0.5, 3).
        const float tx0 = read_f32(adds[0]->cbs.at({int(gfx::Stage::Vertex), 0}), 48);
        const float tx1 = read_f32(adds[1]->cbs.at({int(gfx::Stage::Vertex), 0}), 48);
        const float tx2 = read_f32(adds[2]->cbs.at({int(gfx::Stage::Vertex), 0}), 48);
        expect(std::fabs(tx0 + 2.0f) < 1e-5f && std::fabs(tx1 - 0.5f) < 1e-5f && std::fabs(tx2 - 3.0f) < 1e-5f,
               "borrowed CB expiration: distinct per-draw object transforms preserved");
    }

    spy.expire_borrowed_after_draw = false;
    detail::set_opaque_forward_add_batch_for_test(-1);
    detail::set_dynamic_batching_3d_for_test(-1);
}

// 13. Strictly-occluded ForwardAdd (ShaderLab ZTest Less = 2 behind unconditional depth-writing ForwardBase
//     with !may_discard and matching rasterizer state) is skipped without prematurely flushing the deferred
//     opaque ForwardAdd batch, while every negative guard (may_discard, base ZWrite Off, base Stencil,
//     base ZTest Always, add ZWrite, add stencil, cull/zclip/bias mismatch, SV_Depth, depthless RT,
//     failed Base submission, lightmapped Add reading lightmap, mixed light kinds) stays sound.
void test_strictly_occluded_forward_add_skip(SpyDevice& spy) {
    detail::set_dynamic_batching_3d_for_test(0);
    // 13a. Strictly-occluded mesh placed at an UNOCCLUDED X position between two normal lit meshes
    //      (also at distinct X positions so all 3 are directly visible in the software framebuffer!):
    //      0 Add draws emitted for OcclAdd, deferred ForwardAdd stays in one contiguous batch,
    //      software framebuffer matches bit-for-bit, AND a visible LEqual control proves Add lighting
    //      is actually shaded when ZTest is LEqual.
    for (uint8_t base_zt : {uint8_t(4), uint8_t(2)}) {  // LEqual and Less
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_lit = make_test_shader(spy, j, make_spec("Lit", 2000));
        LitShaderSpec occl_spec = make_spec("OcclAdd", 2000);
        occl_spec.base_may_discard = false;
        occl_spec.share_vs = true;
        occl_spec.base_ztest = base_zt;
        occl_spec.add_ztest = 2;  // ShaderLab Less -> reversed-Z Greater (5)
        Shader* sh_occl = make_test_shader(spy, j, occl_spec);
        Material* mat_lit = make_material(j, sh_lit, {0.4f, 0.4f, 0.4f, 1.0f});
        Material* mat_occl = make_material(j, sh_occl, {0.2f, 0.6f, 0.3f, 1.0f});
        Mesh* mesh = make_mesh(j, true, true);

        // Non-overlapping X offsets (-3, 0, +3): OcclAdd is completely exposed to the camera!
        add_mesh_object(j, mesh, mat_lit, {-3.0f, 0.0f, 1.0f});
        add_mesh_object(j, mesh, mat_occl, {0.0f, 0.0f, 2.0f});
        add_mesh_object(j, mesh, mat_lit, {3.0f, 0.0f, 3.0f});
        add_light(j, Light::Point, {0.0f, 0.0f, 2.0f}, 12.0f, {1.0f, 0.5f, 0.2f, 1.0f});

        detail::set_opaque_forward_add_batch_for_test(0);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        const auto off_draws = spy.draws;

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        const auto on_draws = spy.draws;
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.events.size(), size_t(5), "strict-less add: 3 Base + 2 Lit Add (OcclAdd skipped)");
        if (spy.events.size() == 5) {
            expect(spy.events[0] == "Lit:Base" && spy.events[1] == "OcclAdd:Base" &&
                       spy.events[2] == "Lit:Base" && spy.events[3] == "Lit:AddPoint" &&
                       spy.events[4] == "Lit:AddPoint",
                   "strict-less add: skipped without breaking deferred opaque ForwardAdd batch");
        }
        const SoftwareFramebuffer fb_off = rasterize_recorded_draws(off_draws);
        const SoftwareFramebuffer fb_on = rasterize_recorded_draws(on_draws);
        expect(fb_off.shaded_pixels > 0, "strict-less add: software framebuffer rasterized pixels");
        expect(fb_off.equals(fb_on), "strict-less add: bit-identical software framebuffer parity");
    }

    // 13a-standalone: Visible standalone OcclAdd vs visible standalone LEqual Add control in isolated scenes.
    for (uint8_t base_zt : {uint8_t(4), uint8_t(2)}) {  // LEqual and Less
        LitShaderSpec occl_spec = make_spec("StandaloneOccl", 2000);
        occl_spec.base_may_discard = false;
        occl_spec.share_vs = true;
        occl_spec.base_ztest = base_zt;
        occl_spec.add_ztest = 2;  // ShaderLab Less -> reversed-Z Greater (5)

        LitShaderSpec ctrl_spec = occl_spec;
        ctrl_spec.name = "StandaloneLEqual";
        ctrl_spec.add_ztest = 4;  // ShaderLab LEqual -> Add passes and brightens pixels

        SoftwareFramebuffer fb_ctrl_lequal;
        {
            ObjectJanitor jc;
            Camera* cam_c = make_ortho_camera(jc, 10.0f);
            Shader* sh_ctrl = make_test_shader(spy, jc, ctrl_spec);
            Material* mat_ctrl = make_material(jc, sh_ctrl, {0.2f, 0.6f, 0.3f, 1.0f});
            Mesh* mesh = make_mesh(jc, true, true);
            add_mesh_object(jc, mesh, mat_ctrl, {0.0f, 0.0f, 2.0f});
            add_light(jc, Light::Point, {0.0f, 0.0f, 2.0f}, 12.0f, {1.0f, 0.5f, 0.2f, 1.0f});
            detail::set_opaque_forward_add_batch_for_test(0);
            spy.reset_recording();
            prepare_camera_render(cam_c);
            render_camera_scene(cam_c);
            fb_ctrl_lequal = rasterize_recorded_draws(spy.draws);
        }
        {
            ObjectJanitor jo;
            Camera* cam_o = make_ortho_camera(jo, 10.0f);
            Shader* sh_occl = make_test_shader(spy, jo, occl_spec);
            Material* mat_occl = make_material(jo, sh_occl, {0.2f, 0.6f, 0.3f, 1.0f});
            Mesh* mesh = make_mesh(jo, true, true);
            add_mesh_object(jo, mesh, mat_occl, {0.0f, 0.0f, 2.0f});
            add_light(jo, Light::Point, {0.0f, 0.0f, 2.0f}, 12.0f, {1.0f, 0.5f, 0.2f, 1.0f});
            detail::set_opaque_forward_add_batch_for_test(0);
            spy.reset_recording();
            prepare_camera_render(cam_o);
            render_camera_scene(cam_o);
            const SoftwareFramebuffer fb_standalone_off = rasterize_recorded_draws(spy.draws);

            detail::set_opaque_forward_add_batch_for_test(1);
            spy.reset_recording();
            prepare_camera_render(cam_o);
            render_camera_scene(cam_o);
            const SoftwareFramebuffer fb_standalone_on = rasterize_recorded_draws(spy.draws);
            detail::set_opaque_forward_add_batch_for_test(-1);

            expect_eq(spy.events.size(), size_t(1), "strict-less add: standalone OcclAdd emits Base only");
            expect(fb_standalone_off.shaded_pixels > 0 && fb_standalone_off.equals(fb_standalone_on),
                   "strict-less add: standalone visible OcclAdd has bit-exact parity");
            expect(!fb_standalone_on.equals(fb_ctrl_lequal),
                   "strict-less add: visible LEqual Add control produces brighter pixels than Less");
        }
    }

    // 13b. Lightmapped opaque mesh with !may_discard and add ZTest Less skips ForwardAdd without flushing,
    //      UNLESS the Add pass reads lightmap properties (add_reads_lm must be checked FIRST!).
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        auto* lm_tex = j.track(new Texture2D());
        lm_tex->width = lm_tex->height = 4;
        lm_tex->texture_format = fmt::tex::RGBA32;
        lm_tex->mip_count = 1;
        lm_tex->pixels.assign(4 * 4 * 4, 200u);
        lm_tex->dirty = true;
        lm_tex->gpu();
        const auto saved_lms = lightmaps();
        std::vector<LightmapData> lms(1);
        lms[0].color_id = lm_tex->instance_id;
        set_lightmaps(std::move(lms));

        Shader* sh_lit = make_test_shader(spy, j, make_spec("Lit", 2000));
        LitShaderSpec lm_spec = make_spec("LmOccl", 2000);
        lm_spec.support_lightmap = true;
        lm_spec.base_may_discard = false;
        lm_spec.share_vs = true;
        lm_spec.add_ztest = 2;  // Less
        Shader* sh_lm = make_test_shader(spy, j, lm_spec);
        Material* mat_lit = make_material(j, sh_lit, {1, 1, 1, 1});
        Material* mat_lm = make_material(j, sh_lm, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);

        add_mesh_object(j, mesh, mat_lit, {0, 0, 1});
        MeshRenderer* mr_lm = add_mesh_object(j, mesh, mat_lm, {0, 0, 2});
        mr_lm->set_lightmap({0, {1, 1, 0, 0}});
        add_mesh_object(j, mesh, mat_lit, {0, 0, 3});
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.events.size(), size_t(5), "lm strict-less add: 2 LitBase + 1 LmBase + 2 LitAdd");
        if (spy.events.size() == 5) {
            expect(spy.events[0] == "Lit:Base" && spy.events[1] == "LmOccl:LmBase" &&
                       spy.events[2] == "Lit:Base" && spy.events[3] == "Lit:AddPoint" &&
                       spy.events[4] == "Lit:AddPoint",
                   "lm strict-less add: skipped without flushing deferred batch");
        }

        // Lightmapped Add reading unity_Lightmap must NOT be skipped and MUST flush before drawing.
        LitShaderSpec lm_read_spec = lm_spec;
        lm_read_spec.name = "LmReadsLm";
        Shader* sh_lm_read = make_test_shader(spy, j, lm_read_spec);
        for (auto& pv : sh_lm_read->data->subshaders[0].passes[1].ps.variants) {
            TexBinding tb;
            tb.prop = property_id("unity_Lightmap");
            tb.slot = 1;
            tb.sampler_slot = 1;
            pv.textures.push_back(tb);
        }
        Material* mat_lm_read = make_material(j, sh_lm_read, {1, 1, 1, 1});
        mr_lm->set_shared_material(0, mat_lm_read);

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);
        set_lightmaps(saved_lms);

        int first_lit_add = -1, lm_base = -1, lm_add = -1;
        for (int i = 0; i < int(spy.events.size()); ++i) {
            if (first_lit_add < 0 && spy.events[i] == "Lit:AddPoint") first_lit_add = i;
            if (lm_base < 0 && spy.events[i] == "LmReadsLm:LmBase") lm_base = i;
            if (lm_add < 0 && spy.events[i] == "LmReadsLm:AddPoint") lm_add = i;
        }
        expect(first_lit_add >= 0 && lm_base >= 0 && lm_add > lm_base && first_lit_add < lm_base,
               "lm strict-less guard add_reads_lm: must emit Add and flush");
    }

    // 13c. Negative guards: every unsafe state must still emit ForwardAdd and flush before drawing.
    auto check_not_skipped = [&](const char* label, const LitShaderSpec& spec) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_lit = make_test_shader(spy, j, make_spec("Lit", 2000));
        Shader* sh_bar = make_test_shader(spy, j, spec);
        Material* mat_lit = make_material(j, sh_lit, {1, 1, 1, 1});
        Material* mat_bar = make_material(j, sh_bar, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);

        add_mesh_object(j, mesh, mat_lit, {0, 0, 1});
        add_mesh_object(j, mesh, mat_bar, {0, 0, 2});
        add_mesh_object(j, mesh, mat_lit, {0, 0, 3});
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        int first_lit_add = -1, bar_base = -1, bar_add = -1;
        const std::string want_base = spec.name + ":Base";
        const std::string want_add = spec.name + ":AddPoint";
        for (int i = 0; i < int(spy.events.size()); ++i) {
            if (first_lit_add < 0 && spy.events[i] == "Lit:AddPoint") first_lit_add = i;
            if (bar_base < 0 && spy.events[i] == want_base) bar_base = i;
            if (bar_add < 0 && spy.events[i] == want_add) bar_add = i;
        }
        expect(first_lit_add >= 0 && bar_base >= 0 && bar_add > bar_base && first_lit_add < bar_base, label);
    };

    auto base_less_spec = [](const char* name) {
        LitShaderSpec s = make_spec(name, 2000);
        s.base_may_discard = false;
        s.share_vs = true;
        s.add_ztest = 2;  // Less
        return s;
    };
    {
        LitShaderSpec s = base_less_spec("GuardDiscard");
        s.base_may_discard = true;
        check_not_skipped("strict-less guard may_discard: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardBaseZWriteOff");
        s.base_zwrite = false;
        check_not_skipped("strict-less guard base ZWrite Off: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardBaseStencil");
        s.base_stencil = true;
        check_not_skipped("strict-less guard base Stencil: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardBaseAlways");
        s.base_ztest = 8;  // Always
        check_not_skipped("strict-less guard base ZTest Always: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardAddZWrite");
        s.add_zwrite = true;
        check_not_skipped("strict-less guard add ZWrite: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardAddStencil");
        s.add_stencil = true;
        check_not_skipped("strict-less guard add Stencil: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardCull");
        s.add_cull = 0;
        check_not_skipped("strict-less guard cull mismatch: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardZClip");
        s.add_zclip = false;
        check_not_skipped("strict-less guard depth_clip mismatch: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardBias");
        s.add_offset_units = -1.0f;
        check_not_skipped("strict-less guard depth_bias mismatch: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardBaseDepth");
        s.base_writes_depth = true;
        check_not_skipped("strict-less guard base writes_depth: must emit Add and flush", s);
    }
    {
        LitShaderSpec s = base_less_spec("GuardAddDepth");
        s.add_writes_depth = true;
        check_not_skipped("strict-less guard add writes_depth: must emit Add and flush", s);
    }

    // 13d. Depthless RenderTexture (no depth attachment): ZTest Less Add MUST NOT be skipped!
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        auto* rt = j.track(new RenderTexture());
        rt->width = 128;
        rt->height = 128;
        rt->color_format = fmt::tex::RGBA32;
        rt->depth_format = fmt::None;
        rt->create();
        cam->target_texture = rt;

        Shader* sh_occl = make_test_shader(spy, j, base_less_spec("DepthlessOccl"));
        Material* mat_occl = make_material(j, sh_occl, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);
        add_mesh_object(j, mesh, mat_occl, {0, 0, 2});
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.events.size(), size_t(2), "strict-less guard depthless RT: Base + Add both emitted");
        if (spy.events.size() == 2) {
            expect(spy.events[0] == "DepthlessOccl:Base" && spy.events[1] == "DepthlessOccl:AddPoint",
                   "strict-less guard depthless RT: ZTest Less Add is not skipped without depth buffer");
        }
    }

    // 13e. Failed Base submission (VertexSource fails on Base VS, succeeds on Add VS):
    //      ForwardAdd MUST NOT be suppressed because ForwardBase never wrote depth!
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        LitShaderSpec fail_spec = base_less_spec("FailBase");
        fail_spec.share_vs = false;  // VertexSource::same_position_path() governs; distinct VS names needed.
        Shader* sh_occl = make_test_shader(spy, j, fail_spec);
        Material* mat_occl = make_material(j, sh_occl, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        struct FailBaseSource final : gfx::VertexSource {
            bool resolve(gfx::Program* vs, gfx::DrawCall&) override {
                return vs && vs->debug_name.find(":BaseVS") == std::string::npos;
            }
            bool same_position_path(gfx::Program*, gfx::Program*) const override { return true; }
        } src;

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        begin_camera_lighting();
        gfx::DrawCall dc{};
        gfx::VertexAttrib attrs[14]{};
        expect(mesh->geometry(0, dc, attrs), "strict-less guard failed Base submission: mesh geometry valid");
        dc.vertex_source = &src;
        Matrix4 w = Matrix4::identity();
        w.m[14] = 2.0f;
        LightTarget lt{};
        lt.layer = 0;
        lt.bounds = [](const void*, Vector3& c, Vector3& e) {
            c = {0, 0, 2};
            e = {1, 1, 1};
        };
        {
            ScopedLightTarget slt(&lt);
            detail::ScopedOpaqueForwardAddBatch defer(true);
            detail::submit_mesh_draw_call(dc, w, mat_occl);
        }
        detail::set_opaque_forward_add_batch_for_test(-1);

        expect_eq(spy.events.size(), size_t(1),
                  "strict-less guard failed Base submission: Base skipped, Add still emitted");
        if (spy.events.size() == 1) {
            expect(spy.events[0] == "FailBase:AddPoint",
                   "strict-less guard failed Base submission: ForwardAdd not suppressed when Base fails");
        }
    }

    // 13f. Mixed light kinds: AddDir is strictly occluded (!writes_depth) while AddPoint writes depth
    //      (not occluded): only AddDir is skipped, AddPoint flushes and emits cleanly.
    {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_lit = make_test_shader(spy, j, make_spec("Lit", 2000));
        Shader* sh_mix = make_test_shader(spy, j, base_less_spec("MixedKind"));
        // Make AddPoint write depth (not strictly occluded), while AddDir stays !writes_depth (occluded).
        for (auto& pv : sh_mix->data->subshaders[0].passes[1].ps.variants) {
            if (pv.program && pv.program->debug_name == "MixedKind:AddPoint") pv.program->writes_depth = true;
        }
        Material* mat_lit = make_material(j, sh_lit, {1, 1, 1, 1});
        Material* mat_mix = make_material(j, sh_mix, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);

        add_mesh_object(j, mesh, mat_lit, {-3, 0, 1});
        add_mesh_object(j, mesh, mat_mix, {0, 0, 2});
        // Two directional lights (1st goes to ForwardBase, 2nd goes to ForwardAdd as AddDir) + 1 Point light.
        add_light(j, Light::Directional, {0, 0, 0}, 10.0f, {0.5f, 0.5f, 0.5f, 1.0f});
        add_light(j, Light::Directional, {0, 0, 0}, 10.0f, {0.4f, 0.4f, 0.4f, 1.0f});
        add_light(j, Light::Point, {0, 0, 2}, 12.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);

        int mix_base = -1, mix_add_point = -1, mix_add_dir = -1, lit_add = -1;
        for (int i = 0; i < int(spy.events.size()); ++i) {
            if (lit_add < 0 && (spy.events[i] == "Lit:AddPoint" || spy.events[i] == "Lit:AddDir")) lit_add = i;
            if (mix_base < 0 && spy.events[i] == "MixedKind:Base") mix_base = i;
            if (mix_add_point < 0 && spy.events[i] == "MixedKind:AddPoint") mix_add_point = i;
            if (mix_add_dir < 0 && spy.events[i] == "MixedKind:AddDir") mix_add_dir = i;
        }
        expect(lit_add >= 0 && mix_base >= 0 && lit_add < mix_base && mix_add_point > mix_base && mix_add_dir < 0,
               "strict-less mixed light kinds: occluded AddDir skipped while unsafe AddPoint flushes and emits");
    }

    // 13g. Backend draw rejection (draw_checked() returns false on Base) — both non-lightmapped and lightmapped:
    //      ForwardAdd MUST NOT be suppressed because ForwardBase never wrote depth!
    for (int lightmapped = 0; lightmapped < 2; ++lightmapped) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        LitShaderSpec spec = base_less_spec(lightmapped ? "RejectBaseLM" : "RejectBase");
        spec.support_lightmap = (lightmapped != 0);
        Shader* sh = make_test_shader(spy, j, spec);
        Material* mat = make_material(j, sh, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);
        MeshRenderer* mr = add_mesh_object(j, mesh, mat, {0, 0, 2});
        const auto saved_lms = lightmaps();
        if (lightmapped) {
            auto* lm = j.track(new Texture2D());
            lm->width = 4;
            lm->height = 4;
            lm->texture_format = fmt::tex::RGBA32;
            lm->mip_count = 1;
            lm->pixels.assign(4 * 4 * 4, 200u);
            lm->dirty = true;
            lm->gpu();
            std::vector<LightmapData> lms(1);
            lms[0].color_id = lm->instance_id;
            set_lightmaps(std::move(lms));
            mr->set_lightmap({0, {1, 1, 0, 0}});
        }
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        spy.reject_base_draw = true;
        prepare_camera_render(cam);
        render_camera_scene(cam);
        spy.reject_base_draw = false;
        detail::set_opaque_forward_add_batch_for_test(-1);
        if (lightmapped) set_lightmaps(saved_lms);

        const std::string want_add = lightmapped ? "RejectBaseLM:AddPoint" : "RejectBase:AddPoint";
        expect_eq(spy.events.size(), size_t(1),
                  lightmapped ? "strict-less guard backend reject (lightmapped): Base rejected, Add still emitted"
                              : "strict-less guard backend reject: Base rejected, Add still emitted");
        if (spy.events.size() == 1) {
            expect(spy.events[0] == want_add,
                   lightmapped ? "strict-less guard backend reject (lightmapped): ForwardAdd not suppressed"
                               : "strict-less guard backend reject: ForwardAdd not suppressed");
        }
    }

    // 13h. Partial range failure on static-batched ranged Base (draw_indexed_ranges() returns false mid-batch)
    //      — both non-lightmapped and lightmapped: ForwardAdd MUST NOT be suppressed!
    for (int lightmapped = 0; lightmapped < 2; ++lightmapped) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        LitShaderSpec spec = base_less_spec(lightmapped ? "PartialRangeLM" : "PartialRange");
        spec.support_lightmap = (lightmapped != 0);
        Shader* sh = make_test_shader(spy, j, spec);
        Material* mat = make_material(j, sh, {1, 1, 1, 1});
        Mesh* combined = make_mesh(j, true, true, 3);
        const auto saved_lms = lightmaps();
        if (lightmapped) {
            auto* lm = j.track(new Texture2D());
            lm->width = 4;
            lm->height = 4;
            lm->texture_format = fmt::tex::RGBA32;
            lm->mip_count = 1;
            lm->pixels.assign(4 * 4 * 4, 200u);
            lm->dirty = true;
            lm->gpu();
            std::vector<LightmapData> lms(1);
            lms[0].color_id = lm->instance_id;
            set_lightmaps(std::move(lms));
        }
        // Submit noncontiguous submeshes (0 and 2, skipping 1) so mesh.cpp cannot coalesce them
        // into a single range; draw_indexed_ranges must receive >= 2 ranges and fail on range 2.
        for (int s : {0, 2}) {
            MeshRenderer* mr = add_mesh_object(j, combined, mat, {0, 0, 0});
            mr->first_submesh = s;
            mr->batch_count = 1;
            if (lightmapped) mr->set_lightmap({0, {1, 1, 0, 0}});
        }
        add_light(j, Light::Point, {0, 0, 1}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        spy.fail_partial_range = true;
        prepare_camera_render(cam);
        render_camera_scene(cam);
        spy.fail_partial_range = false;
        detail::set_opaque_forward_add_batch_for_test(-1);
        if (lightmapped) set_lightmaps(saved_lms);

        const std::string want_base = lightmapped ? "PartialRangeLM:LmBase" : "PartialRange:Base";
        const std::string want_add = lightmapped ? "PartialRangeLM:AddPoint" : "PartialRange:AddPoint";
        expect(spy.last_partial_input_ranges >= 2,
               lightmapped ? "strict-less guard partial range failure (lightmapped): received >= 2 noncontiguous ranges"
                           : "strict-less guard partial range failure: received >= 2 noncontiguous ranges");
        expect_eq(spy.events.size(), size_t(2),
                  lightmapped ? "strict-less guard partial range failure (lightmapped): partial Base + full Add emitted"
                              : "strict-less guard partial range failure: partial Base + full Add emitted");
        if (spy.events.size() == 2 && spy.draws.size() == 2) {
            expect(spy.events[0] == want_base && spy.events[1] == want_add,
                   lightmapped ? "strict-less guard partial range failure (lightmapped): ForwardAdd not suppressed"
                               : "strict-less guard partial range failure: ForwardAdd not suppressed");
            expect(spy.draws[0].range_count == 1 && spy.draws[0].total_indices == 3,
                   lightmapped ? "strict-less guard partial range failure (lightmapped): partial Base emitted 1 range (3 indices)"
                               : "strict-less guard partial range failure: partial Base emitted 1 range (3 indices)");
            expect(spy.draws[1].range_count == 2 && spy.draws[1].total_indices == 6,
                   lightmapped ? "strict-less guard partial range failure (lightmapped): complete ForwardAdd emitted 2 ranges (6 indices)"
                               : "strict-less guard partial range failure: complete ForwardAdd emitted 2 ranges (6 indices)");
        }
    }

    // 13i. Distinct Base vs Add VS programs on a rigid mesh (vertex_source == nullptr) MUST NOT
    //      suppress strict-Less ForwardAdd (Base and Add may displace vertices differently).
    for (int lightmapped = 0; lightmapped < 2; ++lightmapped) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        LitShaderSpec spec = base_less_spec(lightmapped ? "DistinctVsLM" : "DistinctVs");
        spec.share_vs = false;
        spec.support_lightmap = (lightmapped != 0);
        Shader* sh = make_test_shader(spy, j, spec);
        Material* mat = make_material(j, sh, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);
        MeshRenderer* mr = add_mesh_object(j, mesh, mat, {0, 0, 2});
        const auto saved_lms = lightmaps();
        if (lightmapped) {
            auto* lm = j.track(new Texture2D());
            lm->width = 4;
            lm->height = 4;
            lm->texture_format = fmt::tex::RGBA32;
            lm->mip_count = 1;
            lm->pixels.assign(4 * 4 * 4, 200u);
            lm->dirty = true;
            lm->gpu();
            std::vector<LightmapData> lms(1);
            lms[0].color_id = lm->instance_id;
            set_lightmaps(std::move(lms));
            mr->set_lightmap({0, {1, 1, 0, 0}});
        }
        add_light(j, Light::Point, {0, 0, 2}, 10.0f, {1, 0, 0, 1});

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        render_camera_scene(cam);
        detail::set_opaque_forward_add_batch_for_test(-1);
        if (lightmapped) set_lightmaps(saved_lms);

        const std::string want_base = lightmapped ? "DistinctVsLM:LmBase" : "DistinctVs:Base";
        const std::string want_add = lightmapped ? "DistinctVsLM:AddPoint" : "DistinctVs:AddPoint";
        expect_eq(spy.events.size(), size_t(2),
                  lightmapped ? "strict-less guard distinct rigid VS (lightmapped): Base + Add emitted"
                              : "strict-less guard distinct rigid VS: Base + Add emitted");
        if (spy.events.size() == 2) {
            expect(spy.events[0] == want_base && spy.events[1] == want_add,
                   lightmapped ? "strict-less guard distinct rigid VS (lightmapped): ForwardAdd not suppressed"
                               : "strict-less guard distinct rigid VS: ForwardAdd not suppressed");
        }
    }

    // 13j. Failed ForwardBase submission MUST NOT defer a depth-writing ForwardAdd (even when
    //      occlusion mask is zero): flush prior pending ForwardAdd and emit the depth-writing
    //      ForwardAdd immediately before subsequent opaque ForwardBase draws.
    for (int lightmapped = 0; lightmapped < 2; ++lightmapped) {
        ObjectJanitor j;
        Camera* cam = make_ortho_camera(j, 10.0f);
        Shader* sh_lit = make_test_shader(spy, j, make_spec("LitZW", 2000));
        LitShaderSpec zw_spec = make_spec(lightmapped ? "FailBaseZwLM" : "FailBaseZw", 2000);
        zw_spec.base_may_discard = false;
        zw_spec.add_zwrite = true;
        zw_spec.add_ztest = 4;  // LEqual (not occluded; draw_occluded_mask == 0)
        zw_spec.support_lightmap = (lightmapped != 0);
        Shader* sh_zw = make_test_shader(spy, j, zw_spec);
        Material* mat_lit = make_material(j, sh_lit, {1, 1, 1, 1});
        Material* mat_zw = make_material(j, sh_zw, {1, 1, 1, 1});
        Mesh* mesh = make_mesh(j, true, true);
        add_light(j, Light::Point, {0, 0, 2}, 15.0f, {1, 0, 0, 1});

        const auto saved_lms = lightmaps();
        MeshRenderer* mr_zw = nullptr;
        if (lightmapped) {
            auto* lm = j.track(new Texture2D());
            lm->width = 4;
            lm->height = 4;
            lm->texture_format = fmt::tex::RGBA32;
            lm->mip_count = 1;
            lm->pixels.assign(4 * 4 * 4, 200u);
            lm->dirty = true;
            lm->gpu();
            std::vector<LightmapData> lms(1);
            lms[0].color_id = lm->instance_id;
            set_lightmaps(std::move(lms));
            mr_zw = add_mesh_object(j, mesh, mat_zw, {0, 0, 2});
            mr_zw->set_lightmap({0, {1, 1, 0, 0}});
            mr_zw->enabled = false;  // submitted directly below via ScopedOpaqueForwardAddBatch
        }

        struct FailBaseSource final : gfx::VertexSource {
            bool resolve(gfx::Program* vs, gfx::DrawCall&) override {
                return vs && vs->debug_name.find(":BaseVS") == std::string::npos &&
                       vs->debug_name.find(":LmBaseVS") == std::string::npos;
            }
            bool same_position_path(gfx::Program*, gfx::Program*) const override { return true; }
        } fail_base_src;

        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();
        prepare_camera_render(cam);
        begin_camera_lighting();
        gfx::DrawCall dc_a{}, dc_b{}, dc_c{};
        gfx::VertexAttrib attrs_a[14]{}, attrs_b[14]{}, attrs_c[14]{};
        expect(mesh->geometry(0, dc_a, attrs_a) && mesh->geometry(0, dc_b, attrs_b) && mesh->geometry(0, dc_c, attrs_c),
               "failed base zwrite add: mesh geometry valid");
        dc_b.vertex_source = &fail_base_src;
        Matrix4 wa = Matrix4::identity(), wb = Matrix4::identity(), wc = Matrix4::identity();
        wa.m[12] = -2.0f; wa.m[14] = 1.0f;
        wb.m[12] =  0.0f; wb.m[14] = 2.0f;
        wc.m[12] =  2.0f; wc.m[14] = 3.0f;
        LightTarget lt{};
        lt.layer = 0;
        lt.bounds = [](const void*, Vector3& c, Vector3& e) {
            c = {0, 0, 2};
            e = {3, 1, 2};
        };
        {
            ScopedLightTarget slt(&lt);
            detail::ScopedOpaqueForwardAddBatch defer(true);
            // A: normal opaque lit draw (defers A:AddPoint)
            detail::submit_mesh_draw_call(dc_a, wa, mat_lit);
            // B: depth-writing ForwardAdd whose ForwardBase fails -> must flush A:AddPoint and emit B:AddPoint immediately!
            lt.renderer = mr_zw;
            detail::submit_mesh_draw_call(dc_b, wb, mat_zw);
            lt.renderer = nullptr;
            // C: subsequent normal opaque lit draw (runs after B:AddPoint, then defers C:AddPoint)
            detail::submit_mesh_draw_call(dc_c, wc, mat_lit);
        }
        detail::set_opaque_forward_add_batch_for_test(-1);
        if (lightmapped) set_lightmaps(saved_lms);

        const std::string b_add = lightmapped ? "FailBaseZwLM:AddPoint" : "FailBaseZw:AddPoint";
        expect_eq(spy.events.size(), size_t(5),
                  lightmapped ? "failed base zwrite add (lightmapped): 5 draws (A:Base, A:Add, B:Add, C:Base, C:Add)"
                              : "failed base zwrite add: 5 draws (A:Base, A:Add, B:Add, C:Base, C:Add)");
        if (spy.events.size() == 5) {
            expect(spy.events[0] == "LitZW:Base" && spy.events[1] == "LitZW:AddPoint" &&
                       spy.events[2] == b_add && spy.events[3] == "LitZW:Base" &&
                       spy.events[4] == "LitZW:AddPoint",
                   lightmapped ? "failed base zwrite add (lightmapped): flushes A and emits B:Add before C:Base"
                               : "failed base zwrite add: flushes A and emits B:Add before C:Base");
        }
    }
}

// 14. Regression test: ring rollover inside build_dynamic_mesh_batch_3d() flushes a pending
//     OpaqueForwardAddBatch (which itself calls build_dynamic_mesh_batch_3d()) BEFORE populating
//     shared scratch vectors, so the outer batch's vertex data and index count are never clobbered.
void test_ring_rollover_during_dynamic_batch_preserves_scratch(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Shader* sh = make_test_shader(spy, j, make_spec("RolloverBatch", 2000));
    Material* mat = make_material(j, sh, {1, 1, 1, 1});
    Mesh* inner_mesh = make_mesh(j, true, true);  // 3 verts, 3 indices
    // Outer mesh has 4 verts, 6 indices (distinct count from inner 2*3=6 -> 2*6=12 indices).
    Mesh* outer_mesh = j.track(new Mesh());
    const Vector3 opos[4] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    const Vector3 onrm[4] = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
    const Vector4 otan[4] = {{1, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 0, 1}};
    const uint32_t oidx[6] = {0, 1, 2, 0, 2, 3};
    outer_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(opos), 4, true);
    outer_mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(onrm), 4, false);
    outer_mesh->set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(otan), 4, false);
    outer_mesh->set_submesh_count(1);
    outer_mesh->set_indices(0, 0, oidx, 6, true, 0);

    add_light(j, Light::Point, {0, 0, 2}, 25.0f, {1, 1, 1, 1});
    prepare_camera_render(cam);
    begin_camera_lighting();

    for (int roll_kind = 0; roll_kind < 2; ++roll_kind) {
        const gfx::BufferKind kind = roll_kind == 0 ? gfx::BufferKind::Vertex : gfx::BufferKind::Index;
        detail::set_dynamic_batching_3d_for_test(1);
        detail::set_opaque_forward_add_batch_for_test(1);
        spy.reset_recording();

        // Ensure both rings are initialized and reserve most of the chosen ring so the pending
        // inner ForwardAdd batch fits (with allow_rollover=false), while the larger outer batch
        // forces a rollover that recursively flushes OpaqueForwardAddBatch.
        detail::make_rings(&spy);
        detail::Ring& ring = detail::g_ring[int(kind)];
        // Leave enough room for the inner 2-triangle ForwardAdd batch (~240B VB / 12B IB,
        // allow_rollover=false) while forcing the larger outer 2-quad batch (320B VB / 24B IB)
        // to trigger a rollover that recursively flushes OpaqueForwardAddBatch.
        const size_t leave_bytes = (roll_kind == 0) ? 288u : 16u;
        detail::ring_reserve(kind, ring.space.capacity() - leave_bytes, true);
        const uint64_t gen_before = ring.buffer_gen;

        LightTarget lt{};
        lt.layer = 0;
        lt.bounds = [](const void*, Vector3& c, Vector3& e) {
            c = {0, 0, 2};
            e = {1, 1, 1};
        };
        ScopedLightTarget slt(&lt);
        {
            detail::ScopedOpaqueForwardAddBatch defer(true);
            Matrix4 w_in0 = Matrix4::identity();
            w_in0.m[12] = -10.0f;
            w_in0.m[14] = 2.0f;
            Matrix4 w_in1 = Matrix4::identity();
            w_in1.m[12] = -20.0f;
            w_in1.m[14] = 2.0f;
            detail::MeshCall mc0, mc1;
            detail::submit_mesh_draw_cached(mc0, inner_mesh, 0, w_in0, mat, nullptr, nullptr, nullptr, nullptr, ~uint32_t(0));
            detail::submit_mesh_draw_cached(mc1, inner_mesh, 0, w_in1, mat, nullptr, nullptr, nullptr, nullptr, ~uint32_t(0));
            expect(detail::g_opaque_fwdadd_has_pending, "ring rollover scratch: inner ForwardAdd batch is pending");

            Matrix4 w_out0 = Matrix4::identity();
            w_out0.m[12] = 100.0f;
            w_out0.m[14] = 2.0f;
            Matrix4 w_out1 = Matrix4::identity();
            w_out1.m[12] = 200.0f;
            w_out1.m[14] = 2.0f;
            const detail::DynamicMeshBatchItem outer_items[2] = {
                {outer_mesh, w_out0, false},
                {outer_mesh, w_out1, false},
            };
            detail::MeshCall outer_mc;
            const bool ok = detail::build_dynamic_mesh_batch_3d(outer_items, 2, 8, 12, outer_mc, true);
            expect(ok, roll_kind == 0 ? "ring rollover scratch (VB): outer batch succeeded"
                                      : "ring rollover scratch (IB): outer batch succeeded");
            expect(ring.buffer_gen > gen_before,
                   roll_kind == 0 ? "ring rollover scratch (VB): vertex ring rolled over"
                                  : "ring rollover scratch (IB): index ring rolled over");
            expect(!detail::g_opaque_fwdadd_has_pending,
                   roll_kind == 0 ? "ring rollover scratch (VB): inner ForwardAdd batch flushed during rollover"
                                  : "ring rollover scratch (IB): inner ForwardAdd batch flushed during rollover");
            expect_eq(outer_mc.call.index_count, uint32_t(12),
                      roll_kind == 0 ? "ring rollover scratch (VB): outer index_count preserved (12)"
                                     : "ring rollover scratch (IB): outer index_count preserved (12)");
            if (ok && outer_mc.call.streams[0].buffer) {
                const auto* vbuf = static_cast<const TestBuffer*>(outer_mc.call.streams[0].buffer);
                Vector3 p0{}, p4{};
                std::memcpy(&p0, vbuf->data.data() + outer_mc.call.streams[0].offset, sizeof(Vector3));
                std::memcpy(&p4, vbuf->data.data() + outer_mc.call.streams[0].offset + 4 * sizeof(Vector3),
                            sizeof(Vector3));
                expect(std::fabs(p0.x - 99.0f) < 1e-4f && std::fabs(p4.x - 199.0f) < 1e-4f,
                       roll_kind == 0 ? "ring rollover scratch (VB): outer vertices uncorrupted (+99, +199)"
                                      : "ring rollover scratch (IB): outer vertices uncorrupted (+99, +199)");
            }
        }
        detail::set_opaque_forward_add_batch_for_test(-1);
        detail::set_dynamic_batching_3d_for_test(-1);
    }
}

RADICAL_TEST_MAIN() {
    SpyDevice spy;
    set_device_for_test(&spy);
    detail::set_dynamic_batching_3d_for_test(0);

    test_skin_lookahead_cache(spy);
    test_default_opt_in_off(spy);
    test_forward_shadow_queue(spy);
    test_opaque_forward_add_deinterleave_and_grouping(spy);
    test_multiple_lights_scissor_and_directional_restore(spy);
    test_capacity_split(spy);
    test_non_deferrable_barriers(spy);
    test_depthless_render_target_stays_interleaved(spy);
    test_software_framebuffer_parity(spy);
    test_lightmapped_opaque_forward_add_batch(spy);
    test_with_default_normals_fast_path(spy);
    test_static_batch_skip_and_coalesce(spy);
    test_skinned_opaque_forward_add_batch(spy);
    test_skinned_opaque_forward_add_batch(spy, 1);
    test_skinned_opaque_forward_add_batch(spy, 2);
    test_skinned_opaque_forward_add_batch(spy, 2, 0);
    test_skinned_opaque_forward_add_batch(spy, 2, 1);
    test_skinned_opaque_forward_add_batch(spy, 2, 2);
    test_skinned_opaque_forward_add_batch(spy, 2, -1, 0);
    test_skinned_opaque_forward_add_batch(spy, 2, -1, 1);
    test_opaque_forward_add_zwrite_may_discard_guard(spy);
    test_opaque_forward_add_cpu_merge_mixed_and_neg_det(spy);
    test_opaque_forward_add_gpu_instancing(spy);
    test_opaque_forward_add_gpu_instancing_multi_mesh_order_and_cache(spy);
    test_borrowed_cb_expiration_across_run(spy);
    test_strictly_occluded_forward_add_skip(spy);
    test_ring_rollover_during_dynamic_batch_preserves_scratch(spy);

    detail::set_dynamic_batching_3d_for_test(-1);
    set_device_for_test(nullptr);
    return radical::test::summary("opaque_forward_add_batch");
}
