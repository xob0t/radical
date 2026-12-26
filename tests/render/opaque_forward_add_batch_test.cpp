// Unit tests for opaque ForwardBase/ForwardAdd de-interleaving, with_default_normals fast path,
// and opaque static-batch scan skipping:
// 1. Opaque lit meshes sharing materials with 2 point lights (different scissor rects) emit all
//    ForwardBase passes consecutively followed by ForwardAdd passes grouped by (light_index, vs, ps, material),
//    with bit-identical CB bytes, textures, samplers, pipeline state, and scissor rects vs interleaved mode.
// 2. Multiple lights with distinct scissor rects + a directional ForwardAdd light switch scissor rects
//    once per light group and cleanly disable scissor afterward.
// 3. Non-deferrable draws (transparents, zwrite=false, stencil, GrabPass, MaterialPropertyBlock,
//    non-additive ForwardAdd blend, ForwardAdd zwrite=true, ColorMask 0 depth-only) flush cleanly before
//    drawing, while safe opaque unlit meshes do not split an opaque ForwardAdd batch.
// 4. Lightmapped opaque lit meshes (LIGHTMAP_ON + realtime point lights) batch ForwardAdd cleanly
//    alongside non-lightmapped opaque lit meshes.
// 5. with_default_normals fast path: Mesh::geometry sets present_semantics so meshes with Normal+Tangent
//    (or Normal-only meshes whose VS does not read Tangent) skip attrib scanning and constant stream injection,
//    while meshes missing a required Normal or Tangent still receive default (0,0,-1) / (1,0,0,-1).
// 6. Static-batch scan skip when batch_count == 0 and full static-batch coalescing + ForwardAdd batching
//    when batch_count > 0.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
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
#include "render/sprite.h"
#include "test_assert.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct RecordedDraw {
    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    gfx::PipelineState state{};
    gfx::Viewport scissor{};
    int stream_count = 0;
    gfx::VertexStream streams[16]{};
    int attrib_count = 0;
    std::vector<gfx::VertexAttrib> attribs;
    std::map<std::pair<int, int>, std::vector<uint8_t>> cbs;
    std::map<std::pair<int, int>, gfx::Texture*> textures;
    std::map<std::pair<int, int>, gfx::Sampler> samplers;
    size_t range_count = 0;
    uint32_t total_indices = 0;
};

struct SpyDevice final : gfx::Device {
    std::map<std::pair<int, int>, std::vector<uint8_t>> cur_cbs;
    std::map<std::pair<int, int>, gfx::Texture*> cur_tex;
    std::map<std::pair<int, int>, gfx::Sampler> cur_smp;
    gfx::Viewport cur_scissor{};
    int set_scissor_calls = 0;
    int grab_copies = 0;
    std::vector<std::string> events;
    std::vector<RecordedDraw> draws;
    bool supports_grab = true;

    void reset_recording() {
        cur_cbs.clear();
        cur_tex.clear();
        cur_smp.clear();
        cur_scissor = {};
        set_scissor_calls = 0;
        grab_copies = 0;
        events.clear();
        draws.clear();
    }

    bool grabs() const override { return supports_grab; }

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
    void target_size(int& w, int& h) const override { w = 128; h = 128; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport& v) override {
        cur_scissor = v;
        ++set_scissor_calls;
    }
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        const auto* bytes = static_cast<const uint8_t*>(data);
        cur_cbs[{int(stage), slot}].assign(bytes, bytes + size);
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t) override {
        set_constants(stage, slot, data, size);
    }
    void set_constants_borrowed(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t) override {
        set_constants(stage, slot, data, size);
    }
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override { cur_tex[{int(stage), slot}] = t; }
    void set_sampler(gfx::Stage stage, int slot, const gfx::Sampler& s) override { cur_smp[{int(stage), slot}] = s; }

    void record_draw(const gfx::DrawCall& c, const gfx::DrawIndexRange* ranges, size_t range_count) {
        RecordedDraw rd;
        rd.vs = c.vs;
        rd.ps = c.ps;
        rd.state = c.state;
        rd.scissor = cur_scissor;
        rd.stream_count = c.stream_count;
        for (int i = 0; i < std::clamp(c.stream_count, 0, 16); ++i) rd.streams[i] = c.streams[i];
        rd.attrib_count = c.attrib_count;
        if (c.attribs && c.attrib_count > 0) rd.attribs.assign(c.attribs, c.attribs + c.attrib_count);
        rd.cbs = cur_cbs;
        rd.textures = cur_tex;
        rd.samplers = cur_smp;
        rd.range_count = range_count;
        if (ranges && range_count > 0) {
            for (size_t i = 0; i < range_count; ++i) rd.total_indices += ranges[i].index_count;
        } else {
            rd.total_indices = c.index_count;
        }
        draws.push_back(std::move(rd));
        events.push_back(c.ps ? c.ps->debug_name : "draw");
    }
    void draw(const gfx::DrawCall& c) override { record_draw(c, nullptr, 0); }
    void draw_indexed_ranges(const gfx::DrawCall& c, const gfx::DrawIndexRange* ranges, size_t count) override {
        record_draw(c, ranges, count);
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
    p.rows = 1;
    p.columns = 4;
    return p;
}

struct LitShaderSpec {
    std::string name = "Test/OpaqueLit";
    int render_queue = 2000;
    bool base_zwrite = true;
    uint8_t base_ztest = 4;   // ShaderLab LEqual -> reversed-Z 7
    uint8_t base_src = 1;     // One
    uint8_t base_dst = 0;     // Zero
    uint8_t base_col_mask = 15;
    bool base_stencil = false;
    bool has_add_pass = true;
    bool add_zwrite = false;
    uint8_t add_ztest = 4;    // ShaderLab LEqual -> reversed-Z 7
    uint8_t add_src = 1;      // One
    uint8_t add_dst = 1;      // One
    uint8_t add_col_mask = 15;
    bool has_grab_pass = false;
    bool support_lightmap = false;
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

    auto make_vs = [&](const std::string& label, std::vector<uint16_t> kws) {
        ProgramVariant vs;
        vs.materialized = true;
        vs.keywords = std::move(kws);
        vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
        vs.program->debug_name = label;
        vs.program->inputs = spec.vs_inputs;
        CBLayout cb0;
        cb0.slot = 0;
        cb0.size = 64;
        cb0.params.push_back(make_mat4_param("unity_ObjectToWorld", 0));
        vs.cbs.push_back(std::move(cb0));
        return vs;
    };

    auto make_ps = [&](const std::string& label, std::vector<uint16_t> kws, bool reads_light, bool reads_lm) {
        ProgramVariant ps;
        ps.materialized = true;
        ps.keywords = std::move(kws);
        ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
        ps.program->debug_name = label;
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
        base.ps.variants.push_back(make_ps(spec.name + ":Base", is_lit ? std::vector<uint16_t>{kDir} : std::vector<uint16_t>{},
                                           is_lit, false));
        if (spec.support_lightmap) {
            base.vs.variants.push_back(make_vs(spec.name + ":LmBaseVS", {kDir, kLm}));
            base.ps.variants.push_back(make_ps(spec.name + ":LmBase", {kDir, kLm}, true, true));
        }
        sub.passes.push_back(std::move(base));
    }

    if (spec.has_add_pass) {
        ShaderPass add;
        add.type = 0;
        add.tags["LightMode"] = "ForwardAdd";
        add.state.zwrite.value = spec.add_zwrite ? 1.0f : 0.0f;
        add.state.ztest.value = float(spec.add_ztest);
        add.state.src.value = float(spec.add_src);
        add.state.dst.value = float(spec.add_dst);
        add.state.src_alpha.value = float(spec.add_src);
        add.state.dst_alpha.value = float(spec.add_dst);
        add.state.col_mask.value = float(spec.add_col_mask);
        add.vs.variants.push_back(make_vs(spec.name + ":AddPointVS", {kPoint}));
        add.ps.variants.push_back(make_ps(spec.name + ":AddPoint", {kPoint}, true, false));
        add.vs.variants.push_back(make_vs(spec.name + ":AddDirVS", {kDir}));
        add.ps.variants.push_back(make_ps(spec.name + ":AddDir", {kDir}, true, false));
        add.vs.variants.push_back(make_vs(spec.name + ":AddSpotVS", {kSpot}));
        add.ps.variants.push_back(make_ps(spec.name + ":AddSpot", {kSpot}, true, false));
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

Camera* make_ortho_camera(ObjectJanitor& j, float ortho_size = 10.0f) {
    auto* rt = j.track(new RenderTexture());
    rt->width = 128;
    rt->height = 128;
    rt->color_format = fmt::R8G8B8A8_UNorm;
    rt->depth_format = fmt::D24_UNorm_S8_UInt;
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
    auto light_r = [](const RecordedDraw& d) { return read_f32(d.cbs.at({int(gfx::Stage::Fragment), 0}), 32); };
    auto light_g = [](const RecordedDraw& d) { return read_f32(d.cbs.at({int(gfx::Stage::Fragment), 0}), 36); };
    bool g0_same_light = true, g1_same_light = true;
    for (size_t i = 5; i < 8; ++i) {
        g0_same_light = g0_same_light && light_r(on_draws[i]) == light_r(on_draws[4]) &&
                        light_g(on_draws[i]) == light_g(on_draws[4]) &&
                        same_viewport(on_draws[i].scissor, on_draws[4].scissor);
    }
    for (size_t i = 9; i < 12; ++i) {
        g1_same_light = g1_same_light && light_r(on_draws[i]) == light_r(on_draws[8]) &&
                        light_g(on_draws[i]) == light_g(on_draws[8]) &&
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
}

// 5. with_default_normals fast path (present_semantics bitmask + VS input reflection).
void test_with_default_normals_fast_path(SpyDevice& spy) {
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

    spy.reset_recording();
    prepare_camera_render(cam);
    render_camera_scene(cam);

    expect_eq(spy.draws.size(), size_t(4), "normals fast path: 4 lit draws submitted");
    if (spy.draws.size() != 4) return;
    expect_eq(spy.draws[0].stream_count, 3, "normals fast path: N+T mesh skips default stream injection");
    expect_eq(spy.draws[1].stream_count, 2,
              "normals fast path: Normal-only mesh with non-tangent VS skips dummy Tangent stream");
    expect_eq(spy.draws[2].stream_count, 3,
              "normals fast path: Normal-only mesh with tangent-reading VS injects default Tangent stream");
    expect_eq(spy.draws[3].stream_count, 2,
              "normals fast path: Position-only mesh injects default Normal stream");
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
}

// 7. SkinnedMeshRenderer opaque lit draws preserve distinct transient/persistent VB slices across deferred ForwardAdd.
void test_skinned_opaque_forward_add_batch(SpyDevice& spy) {
    ObjectJanitor j;
    Camera* cam = make_ortho_camera(j, 10.0f);
    Shader* sh = make_test_shader(spy, j, make_spec("SkinnedLit", 2000));
    Material* mat = make_material(j, sh, {1, 1, 1, 1});

    // 2-bone skinned mesh so skin_mesh_renderer_once runs full CPU skinning into the transient vertex ring.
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

    add_skinned({-0.5f, 0.0f, 1.0f}, {0.2f, 0.0f, 0.0f});
    add_skinned({0.5f, 0.0f, 2.0f}, {-0.2f, 0.0f, 0.0f});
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
    const gfx::VertexStream s0 = spy.draws[0].streams[0];
    const gfx::VertexStream s1 = spy.draws[1].streams[0];
    expect(s0.buffer != nullptr && s1.buffer != nullptr &&
               (s0.buffer != s1.buffer || s0.offset != s1.offset),
           "skinned batch: two skinned meshes hold distinct VB slices in the transient ring");
    // Each deferred ForwardAdd draw must reference the exact VB slice of its corresponding skinned mesh!
    expect(spy.draws[2].streams[0].buffer == s0.buffer && spy.draws[2].streams[0].offset == s0.offset &&
               spy.draws[3].streams[0].buffer == s1.buffer && spy.draws[3].streams[0].offset == s1.offset &&
               spy.draws[4].streams[0].buffer == s0.buffer && spy.draws[4].streams[0].offset == s0.offset &&
               spy.draws[5].streams[0].buffer == s1.buffer && spy.draws[5].streams[0].offset == s1.offset,
           "skinned batch: deferred ForwardAdd draws retain exact intact skinned VB slices");
}

}  // namespace

int main() {
    SpyDevice spy;
    set_device_for_test(&spy);

    test_opaque_forward_add_deinterleave_and_grouping(spy);
    test_multiple_lights_scissor_and_directional_restore(spy);
    test_non_deferrable_barriers(spy);
    test_lightmapped_opaque_forward_add_batch(spy);
    test_with_default_normals_fast_path(spy);
    test_static_batch_skip_and_coalesce(spy);
    test_skinned_opaque_forward_add_batch(spy);

    set_device_for_test(nullptr);
    return radical::test::summary("opaque_forward_add_batch");
}
