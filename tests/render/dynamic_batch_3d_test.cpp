// Unit tests for generic Unity-style 3D dynamic mesh batching (RADICAL_DYNAMIC_BATCHING_3D):
// 1. Draw-count reduction (40 small pickups/shards -> 1 batched draw vs 40 unbatched draws);
// 2. Geometry equivalence: CPU world-space positions, inverse-transpose normals under non-uniform
//    positive scale, world-space tangents preserving handedness w, verbatim UV0/Color, rebased
//    u16 indices (triangles + quads, mixed meshes with identical channel layout), identity world;
// 3. Negative-scale exclusion (det < 0 drawn unbatched with its own matrix/winding);
// 4. MaterialPropertyBlock exclusion;
// 5. DisableBatching = True SubShader tag exclusion;
// 6. Lightmapped MeshRenderer exclusion;
// 7. Vertex (>300) and attribute (>900) limit exclusion;
// 8. Forward-lit local-light exclusion (batches with directional light / out-of-range point light,
//    excludes renderers whose world bounds overlap an active local point light);
// 9. Vertex channel layout mismatch splits batches cleanly.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/object.h"
#include "core/unity_math.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm_vertex_key.h"
#include "particles/particles.h"
#include "render/instancing.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/material.h"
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
using radical::test::expect_near;

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct ReflectedFragment final : gfx::Program {
    explicit ReflectedFragment(const char* name) : uniform(name) { stage = gfx::Stage::Fragment; }
    std::optional<bool> reads_any_uniform(bool (*matches)(std::string_view)) const override {
        return uniform && matches(uniform);
    }
    const char* uniform;
};

struct RecordedDraw {
    Matrix4 vs_world = Matrix4::identity();
    uint32_t instance_count = 1;
    uint32_t index_count = 0;
    uint32_t first_index = 0;
    bool index32 = false;
    int attrib_count = 0;
    int stream_count = 0;
    std::vector<gfx::VertexAttrib> attribs;
    std::vector<gfx::VertexStream> streams;
    const TestBuffer* index_buf = nullptr;
};

struct SpyDevice final : gfx::Device {
    bool instanced_shader = false;
    bool capable = true;
    bool supports_instancing() const override { return capable; }
    std::vector<RecordedDraw> draws;
    Matrix4 last_vs_world = Matrix4::identity();

    void reset() {
        draws.clear();
        last_vs_world = Matrix4::identity();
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
    void target_size(int& w, int& h) const override { w = 128; h = 128; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (stage == gfx::Stage::Vertex && slot == 0 && data && size >= 64) {
            std::memcpy(last_vs_world.m, data, 64);
        }
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        RecordedDraw rec;
        rec.vs_world = last_vs_world;
        rec.index_count = c.index_count;
        rec.instance_count = c.instance_count;
        rec.first_index = c.first_index;
        rec.index32 = c.index32;
        rec.attrib_count = c.attrib_count;
        rec.stream_count = c.stream_count;
        for (int i = 0; i < c.attrib_count; ++i) rec.attribs.push_back(c.attribs[i]);
        for (int i = 0; i < c.stream_count; ++i) rec.streams.push_back(c.streams[i]);
        rec.index_buf = static_cast<const TestBuffer*>(c.index_buffer);
        draws.push_back(std::move(rec));
    }
    void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Shader* make_test_shader(SpyDevice& dev, bool disable_batching = false, bool forward_lit = false,
                         bool extra_pass = false, const char* ps_transform = nullptr, bool forward_add = false) {
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    sh->data->render_queue = 2000;
    SubShader sub;
    if (disable_batching) sub.tags["DisableBatching"] = "True";
    auto make_pass = [&](const char* light_mode) {
        ShaderPass pass;
        if (light_mode) pass.tags["LightMode"] = light_mode;
        {
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            if (dev.instanced_shader)
                for (uint8_t i = 4; i <= 6; ++i) vs.program->inputs.push_back({gfx::Semantic::TexCoord, i, i, 4});
            CBLayout cb0;
            cb0.slot = 0;
            cb0.size = forward_lit ? 80 : 64;
            CBParam o2w;
            o2w.prop = property_id("unity_ObjectToWorld");
            o2w.name = "unity_ObjectToWorld";
            o2w.offset = 0;
            o2w.matrix = true;
            o2w.rows = 4;
            o2w.columns = 4;
            cb0.params.push_back(o2w);
            if (forward_lit) {
                // Deliberately do NOT pre-set vs.light_reads: verify material_dynamic_batch_3d_flags()
                // runs ensure_param_meta() via light_reads_of() on first use.
                CBParam lpos;
                lpos.prop = property_id("_WorldSpaceLightPos0");
                lpos.name = "_WorldSpaceLightPos0";
                lpos.offset = 64;
                lpos.rows = 4;
                cb0.params.push_back(lpos);
            }
            vs.cbs.push_back(std::move(cb0));
            pass.vs.variants.push_back(std::move(vs));
        }
        {
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            if (ps_transform) {
                CBLayout cb0;
                cb0.slot = 0;
                cb0.size = 64;
                CBParam transform;
                transform.prop = property_id(ps_transform);
                transform.name = ps_transform;
                transform.matrix = true;
                transform.rows = transform.columns = 4;
                cb0.params.push_back(transform);
                ps.cbs.push_back(std::move(cb0));
            }
            pass.ps.variants.push_back(std::move(ps));
        }
        return pass;
    };
    sub.passes.push_back(make_pass(forward_lit ? "ForwardBase" : nullptr));
    if (extra_pass) sub.passes.push_back(make_pass(forward_lit ? "ForwardBase" : nullptr));
    if (forward_add) sub.passes.push_back(make_pass("ForwardAdd"));
    sh->data->subshaders.push_back(std::move(sub));
    return sh;
}

Mesh* make_box_tri_mesh(bool with_normals = true, bool with_tangents = false, bool with_uv = true,
                        int extra_verts = 0) {
    auto* m = new Mesh();
    const int nv = 3 + extra_verts;
    const size_t nvs = static_cast<size_t>(nv);
    std::vector<Vector3> pos(nvs);
    pos[0] = {0.0f, 0.0f, 0.0f};
    pos[1] = {1.0f, 0.0f, 0.0f};
    pos[2] = {0.0f, 1.0f, 0.0f};
    for (int i = 3; i < nv; ++i) pos[size_t(i)] = {float(i) * 0.01f, 0.5f, 0.25f};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), nv, true);
    if (with_normals) {
        std::vector<Vector3> nrm(nvs, {0.0f, 0.0f, 1.0f});
        nrm[0] = {0.6f, 0.8f, 0.0f};
        nrm[1] = {0.0f, 1.0f, 0.0f};
        nrm[2] = {0.0f, 0.0f, 1.0f};
        m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), nv, false);
    }
    if (with_tangents) {
        std::vector<Vector4> tan(nvs, {1.0f, 0.0f, 0.0f, -1.0f});
        tan[0] = {1.0f, 0.0f, 0.0f, -1.0f};
        tan[1] = {0.0f, 0.0f, 1.0f, 1.0f};
        tan[2] = {0.6f, 0.8f, 0.0f, -1.0f};
        m->set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tan.data()), nv, false);
    }
    if (with_uv) {
        std::vector<Vector2> uv(nvs, {0.5f, 0.5f});
        uv[0] = {0.1f, 0.2f};
        uv[1] = {0.3f, 0.4f};
        uv[2] = {0.5f, 0.6f};
        m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv.data()), nv, false);
    }
    const uint32_t idx[3] = {0, 1, 2};
    m->set_indices(0, 0, idx, 3, true, 0);
    return m;
}

struct MeshObj {
    GameObject* go = nullptr;
    Transform* tr = nullptr;
    MeshFilter* mf = nullptr;
    MeshRenderer* mr = nullptr;
};

MeshObj spawn_mesh_obj(Mesh* mesh, Material* mat, Vector3 pos, Quaternion rot = {0, 0, 0, 1},
                       Vector3 scale = {1, 1, 1}) {
    MeshObj o;
    o.go = new GameObject();
    o.tr = new Transform();
    o.tr->set_local_position(pos);
    o.tr->set_local_rotation(rot);
    o.tr->local_scale = scale;
    o.tr->mark_transform_changed();
    o.go->add_component(o.tr);
    o.mf = new MeshFilter();
    o.mf->shared_mesh = mesh;
    o.go->add_component(o.mf);
    o.mr = new MeshRenderer();
    o.mr->set_shared_materials({mat});
    o.go->add_component(o.mr);
    return o;
}

void destroy_mesh_obj(MeshObj& o) {
    if (o.go) retire_object(o.go);
    o = {};
}

Quaternion axis_angle(Vector3 axis, float rad) {
    const float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
    const float s = std::sin(rad * 0.5f) / len;
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(rad * 0.5f)};
}

Vector3 unit3(Vector3 v) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return l > 0.0f ? Vector3{v.x / l, v.y / l, v.z / l} : Vector3{};
}

void run_draw_list(Camera* cam, const std::vector<MeshObj>& objs, detail::TransformWorldCache& tcache,
                   int64_t frame_stamp) {
    tcache.begin_pass(true, frame_stamp);
    std::vector<detail::Drawable> list;
    list.reserve(objs.size());
    for (const MeshObj& o : objs) {
        const uint32_t widx = tcache.resolve_idx(o.tr);
        Material* m0 = o.mr->active_material_0();
        const uint32_t q = uint32_t(m0 ? m0->queue() : 2000);
        list.push_back({detail::Drawable::MeshR, q > 2500, o.mr, widx, q});
    }
    detail::draw_scene_list(cam, 0xffffffffu, list, tcache, {0, 0, 1}, true, true, false, false);
}

void test_draw_count_reduction_and_geometry_equivalence(SpyDevice& dev, Camera* cam) {
    Shader* sh = make_test_shader(dev);
    Material* mat = new Material();
    mat->shader = sh;
    Mesh* mesh = make_box_tri_mesh(/*normals=*/true, /*tangents=*/true, /*uv=*/true);

    // 1) 40 small pickups/shards -> 40 draws unbatched vs 1 draw dynamically batched.
    std::vector<MeshObj> objs;
    for (int i = 0; i < 40; ++i) {
        objs.push_back(spawn_mesh_obj(mesh, mat, {float(i) * 2.0f, float(i % 5), -3.0f},
                                      axis_angle({0, 1, 0}, 0.1f * float(i)), {1.0f, 1.0f, 1.0f}));
    }
    detail::TransformWorldCache tcache(false);

    detail::set_dynamic_batching_3d_for_test(0);
    detail::reset_dynamic_batch_3d_stats_for_test();
    dev.reset();
    run_draw_list(cam, objs, tcache, 1);
    expect_eq(dev.draws.size(), size_t(40), "unbatched 40 meshes emit 40 draws");
    expect_eq(detail::dynamic_batch_3d_batches_for_test(), uint64_t(0), "0 dynamic batches when off");

    detail::set_dynamic_batching_3d_for_test(1);
    detail::reset_dynamic_batch_3d_stats_for_test();
    dev.reset();
    run_draw_list(cam, objs, tcache, 2);
    expect_eq(dev.draws.size(), size_t(1), "40 contiguous small meshes collapse to 1 draw");
    expect_eq(dev.draws[0].index_count, uint32_t(40 * 3), "batched draw has all 120 indices");
    expect(dev.draws[0].vs_world.bit_equals(Matrix4::identity()), "batched draw binds Identity world matrix");
    expect_eq(detail::dynamic_batch_3d_batches_for_test(), uint64_t(1), "1 dynamic batch recorded");
    expect_eq(detail::dynamic_batch_3d_draws_for_test(), uint64_t(40), "40 batched draws recorded");

    for (auto& o : objs) destroy_mesh_obj(o);
    objs.clear();

    // 2) Exact geometry equivalence under rotation + non-uniform positive scale.
    const Matrix4 w0 = Matrix4::trs({3.0f, -2.0f, 5.0f}, axis_angle({0, 1, 0}, 0.7f), {2.0f, 0.5f, 3.0f});
    const Matrix4 w1 = Matrix4::trs({-4.0f, 1.5f, 2.0f}, axis_angle({1, 1, 0}, -1.1f), {1.5f, 2.5f, 0.75f});
    objs.push_back(spawn_mesh_obj(mesh, mat, {3.0f, -2.0f, 5.0f}, axis_angle({0, 1, 0}, 0.7f), {2.0f, 0.5f, 3.0f}));
    objs.push_back(spawn_mesh_obj(mesh, mat, {-4.0f, 1.5f, 2.0f}, axis_angle({1, 1, 0}, -1.1f), {1.5f, 2.5f, 0.75f}));

    detail::set_dynamic_batching_3d_for_test(1);
    dev.reset();
    run_draw_list(cam, objs, tcache, 3);
    expect_eq(dev.draws.size(), size_t(1), "2 non-uniform positive-scale meshes batch into 1 draw");
    const RecordedDraw& rd = dev.draws[0];
    expect_eq(rd.index_count, uint32_t(6), "2 triangles -> 6 indices");
    expect(!rd.index32 && rd.index_buf != nullptr, "16-bit ring index buffer bound");

    // Verify rebased indices: [0, 1, 2, 3, 4, 5].
    const uint16_t* ib = reinterpret_cast<const uint16_t*>(rd.index_buf->data.data()) + rd.first_index;
    for (uint16_t k = 0; k < 6; ++k) expect_eq(ib[k], k, "rebased u16 index matches expected");

    // Locate streams for Position, Normal, Tangent, UV0.
    int s_pos = -1, s_nrm = -1, s_tan = -1, s_uv = -1;
    for (int i = 0; i < rd.attrib_count; ++i) {
        if (rd.attribs[size_t(i)].semantic == gfx::Semantic::Position) s_pos = rd.attribs[size_t(i)].stream;
        else if (rd.attribs[size_t(i)].semantic == gfx::Semantic::Normal) s_nrm = rd.attribs[size_t(i)].stream;
        else if (rd.attribs[size_t(i)].semantic == gfx::Semantic::Tangent) s_tan = rd.attribs[size_t(i)].stream;
        else if (rd.attribs[size_t(i)].semantic == gfx::Semantic::TexCoord && rd.attribs[size_t(i)].index == 0)
            s_uv = rd.attribs[size_t(i)].stream;
    }
    expect(s_pos >= 0 && s_nrm >= 0 && s_tan >= 0 && s_uv >= 0, "all 4 vertex streams present in batched draw");

    const Vector3 src_p[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const Vector3 src_n[3] = {{0.6f, 0.8f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
    const Vector4 src_t[3] = {{1, 0, 0, -1}, {0, 0, 1, 1}, {0.6f, 0.8f, 0, -1}};
    const Vector2 src_u[3] = {{0.1f, 0.2f}, {0.3f, 0.4f}, {0.5f, 0.6f}};
    const Matrix4 ws[2] = {w0, w1};

    for (int inst = 0; inst < 2; ++inst) {
        const Matrix4 inv = ws[inst].inverse();
        Matrix4 inv_t{};
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) inv_t.m[c * 4 + r] = inv.m[r * 4 + c];
        for (int v = 0; v < 3; ++v) {
            const uint32_t gv = uint32_t(inst * 3 + v);
            const auto& ps = rd.streams[size_t(s_pos)];
            const auto& ns = rd.streams[size_t(s_nrm)];
            const auto& ts = rd.streams[size_t(s_tan)];
            const auto& us = rd.streams[size_t(s_uv)];
            Vector3 gp{}, gn{};
            Vector4 gt{};
            Vector2 gu{};
            std::memcpy(&gp, static_cast<const TestBuffer*>(ps.buffer)->data.data() + ps.offset + gv * ps.stride, 12);
            std::memcpy(&gn, static_cast<const TestBuffer*>(ns.buffer)->data.data() + ns.offset + gv * ns.stride, 12);
            std::memcpy(&gt, static_cast<const TestBuffer*>(ts.buffer)->data.data() + ts.offset + gv * ts.stride, 16);
            std::memcpy(&gu, static_cast<const TestBuffer*>(us.buffer)->data.data() + us.offset + gv * us.stride, 8);

            const Vector3 ep = ws[inst].point(src_p[v]);
            const Vector3 en = unit3(inv_t.vector(src_n[v]));
            const Vector3 et = unit3(ws[inst].vector({src_t[v].x, src_t[v].y, src_t[v].z}));

            expect_near(gp.x, ep.x, 1e-4f, "batched world position X");
            expect_near(gp.y, ep.y, 1e-4f, "batched world position Y");
            expect_near(gp.z, ep.z, 1e-4f, "batched world position Z");
            expect_near(gn.x, en.x, 1e-4f, "batched inverse-transpose world normal X");
            expect_near(gn.y, en.y, 1e-4f, "batched inverse-transpose world normal Y");
            expect_near(gn.z, en.z, 1e-4f, "batched inverse-transpose world normal Z");
            expect_near(gt.x, et.x, 1e-4f, "batched world tangent X");
            expect_near(gt.y, et.y, 1e-4f, "batched world tangent Y");
            expect_near(gt.z, et.z, 1e-4f, "batched world tangent Z");
            expect_near(gt.w, src_t[v].w, 1e-6f, "batched tangent handedness w preserved");
            expect_near(gu.x, src_u[v].x, 1e-6f, "batched uv0.x preserved");
            expect_near(gu.y, src_u[v].y, 1e-6f, "batched uv0.y preserved");
        }
    }

    for (auto& o : objs) destroy_mesh_obj(o);
    retire_object(mesh);
    retire_object(mat);
    retire_object(sh);
    flush_graveyard();
}

void test_mesh_caches() {
    Mesh* mesh = make_box_tri_mesh(true, true, true);
    TestBuffer a, b;
    gfx::VertexStream first{&a, 40, 32}, next{&b, 48, 80};
    gfx::DrawCall call;
    gfx::VertexAttrib attrs[Mesh::kChannels]{};
    auto geometry = [&](const gfx::VertexStream* stream) {
        return mesh->geometry(0, call, attrs, stream);
    };
    expect(geometry(&first) && call.stream_count == 2 && call.attrib_count == 4, "skinned layout plus UV");
    const auto uv = call.streams[1];
    expect(geometry(&next) && call.streams[0].buffer == &b && call.streams[0].offset == 80 &&
               call.streams[0].stride == 48 && call.streams[1].buffer == uv.buffer &&
               call.streams[1].offset == uv.offset && call.attribs[2].stream == 0 && call.attribs[3].stream == 1,
           "warm skinned geometry uses the new deformation and the original UV stream");
    expect(geometry(&call.streams[0]) && call.streams[0].buffer == &b && call.streams[0].offset == 80,
           "reusing the current deformation stream does not overwrite it with mesh data");
    expect(geometry(nullptr) && call.stream_count == 4 && call.attribs[2].stream == 2 &&
               call.streams[0].buffer != &b, "switching to rigid geometry restores mesh streams");
    expect(geometry(&first) && call.stream_count == 2 && call.streams[0].buffer == &a,
           "switching back to skinned geometry replaces the rigid layout");
    expect_eq(mesh->dynamic_batch_index_count(), 3u, "triangle eligible");
    mesh->set_channel(2, gfx::AttribFormat::Float32, 4, nullptr, 0);
    expect(geometry(&next) && call.attrib_count == 3 && !(call.present_semantics & gfx::DrawCall::kSemanticTangent),
           "removing a tangent invalidates skinned semantics");
    const uint32_t indices[] = {0, 1, 2, 0};
    mesh->set_indices(0, 2, indices, 4, true, 0);
    expect(geometry(&first) && call.index_count == 6 && mesh->dynamic_batch_index_count() == 6,
           "quad expansion replaces the cached triangle count in both paths");
    mesh->set_indices(0, 3, indices, 4, true, 0);
    expect_eq(mesh->dynamic_batch_index_count(), 0u, "line topology invalidates batch eligibility");
    mesh->set_indices(0, 0, indices, 3, true, 0);
    expect_eq(mesh->dynamic_batch_index_count(), 3u, "restoring triangles clears rejection");
    mesh->set_submesh_count(2);
    expect_eq(mesh->dynamic_batch_index_count(), 0u, "multiple submeshes excluded");
    mesh->set_submesh_count(1);
    expect_eq(mesh->dynamic_batch_index_count(), 3u, "single submesh eligible again");
    mesh->upload_mesh_data(true);
    expect(!mesh->has_cpu_data() && !mesh->dynamic_batch_index_count() && geometry(nullptr),
           "device-only copies remain drawable but cannot join a CPU batch");
    retire_object(mesh);

    mesh = make_box_tri_mesh(true, false, true, 297);
    expect_eq(mesh->dynamic_batch_index_count(), 3u, "900 attributes allowed");
    std::vector<Vector4> tangents(300, {1, 0, 0, 1});
    mesh->set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tangents.data()), 300);
    expect_eq(mesh->dynamic_batch_index_count(), 0u, "adding a channel invalidates the attribute budget");
    mesh->set_channel(2, gfx::AttribFormat::Float32, 4, nullptr, 0);
    expect_eq(mesh->dynamic_batch_index_count(), 3u, "removing a channel clears the budget rejection");
    const Vector3 collapsed[3]{};
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(collapsed), 3);
    expect_eq(mesh->dynamic_batch_index_count(), 0u, "collapsed positions invalidate eligibility");
    retire_object(mesh);
}

void test_exclusions(SpyDevice& dev, Camera* cam) {
    Shader* sh = make_test_shader(dev);
    Shader* sh_nobatch = make_test_shader(dev, /*disable_batching=*/true);
    Material* mat = new Material();
    mat->shader = sh;
    Material* mat_nobatch = new Material();
    mat_nobatch->shader = sh_nobatch;
    Mesh* small_mesh = make_box_tri_mesh(true, false, true, 0);
    Mesh* big_mesh = make_box_tri_mesh(true, false, true, 300);  // 303 verts > 300 limit
    Mesh* no_uv_mesh = make_box_tri_mesh(true, false, false, 0);
    detail::TransformWorldCache tcache(false);
    detail::set_dynamic_batching_3d_for_test(1);

    // A) Negative-scale separation and grouping:
    //    - Opaque [pos, pos, neg, pos, pos] groups all 4 pos together and keeps single neg unbatched (2 draws).
    //    - Transparent [pos, pos, neg, pos, pos] never reorders across neg (3 draws).
    //    - Two negative-scale meshes [neg, neg] batch together on CPU with flipped winding, exact inverse-transpose
    //      normals under non-uniform negative scale, and negated tangent.w (while GPU instancing leaves neg unbatched).
    {
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {1, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {2, 0, 0}, {0, 0, 0, 1}, {-1, 1, 1}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {3, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {4, 0, 0}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 10);
        expect_eq(dev.draws.size(), size_t(2), "opaque grouping merges 4 pos meshes and keeps single neg separate");
        expect_eq(dev.draws[0].instance_count, dev.instanced_shader ? 4u : 1u, "grouped pos run uses expected path");
        expect_eq(dev.draws[0].index_count, dev.instanced_shader ? 3u : 12u, "all 4 pos meshes merged");
        expect_eq(dev.draws[1].index_count, uint32_t(3), "single negative-scale mesh drawn alone");
        expect(dev.draws[1].vs_world.m[0] < 0.0f, "single negative-scale mesh retains its own transform matrix");

        mat->render_queue = 3000;
        dev.reset();
        run_draw_list(cam, objs, tcache, 101);
        expect_eq(dev.draws.size(), size_t(3), "transparent run never reorders across negative-scale mesh");
        expect_eq(dev.draws[0].index_count, uint32_t(6), "transparent first pair batched");
        expect_eq(dev.draws[1].index_count, uint32_t(3), "transparent negative-scale mesh drawn alone");
        expect_eq(dev.draws[2].index_count, uint32_t(6), "transparent trailing pair batched");
        mat->render_queue = 2000;
        for (auto& o : objs) destroy_mesh_obj(o);
    }
    if (!dev.instanced_shader) {
        Mesh* tan_mesh = make_box_tri_mesh(/*normals=*/true, /*tangents=*/true, /*uv=*/true);
        const Matrix4 wn0 = Matrix4::trs({1, 2, 3}, axis_angle({0, 1, 0}, 0.4f), {-2.0f, 0.5f, 3.0f});
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(tan_mesh, mat, {1, 2, 3}, axis_angle({0, 1, 0}, 0.4f), {-2.0f, 0.5f, 3.0f}));
        objs.push_back(spawn_mesh_obj(tan_mesh, mat, {-2, 0, 1}, {0, 0, 0, 1}, {-1.0f, 1.0f, 1.0f}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 102);
        expect_eq(dev.draws.size(), size_t(1), "two negative-scale meshes CPU-batch into 1 draw");
        if (dev.draws.size() == 1) {
            const RecordedDraw& rd = dev.draws[0];
            expect_eq(rd.index_count, uint32_t(6), "neg-det batch has 6 indices");
            const uint16_t* ib = reinterpret_cast<const uint16_t*>(rd.index_buf->data.data()) + rd.first_index;
            expect(ib[0] == 0 && ib[1] == 2 && ib[2] == 1 && ib[3] == 3 && ib[4] == 5 && ib[5] == 4,
                   "neg-det CPU batch reverses triangle winding (0,2,1)");
            int s_nrm = -1, s_tan = -1;
            for (int i = 0; i < rd.attrib_count; ++i) {
                if (rd.attribs[size_t(i)].semantic == gfx::Semantic::Normal) s_nrm = rd.attribs[size_t(i)].stream;
                else if (rd.attribs[size_t(i)].semantic == gfx::Semantic::Tangent) s_tan = rd.attribs[size_t(i)].stream;
            }
            expect(s_nrm >= 0 && s_tan >= 0, "neg-det batch preserves normal and tangent streams");
            const Matrix4 inv = wn0.inverse();
            Matrix4 inv_t{};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) inv_t.m[c * 4 + r] = inv.m[r * 4 + c];
            const Vector3 en = unit3(inv_t.vector({0.6f, 0.8f, 0.0f}));
            Vector3 gn{};
            Vector4 gt{};
            std::memcpy(&gn, static_cast<const TestBuffer*>(rd.streams[size_t(s_nrm)].buffer)->data.data() +
                                 rd.streams[size_t(s_nrm)].offset,
                        12);
            std::memcpy(&gt, static_cast<const TestBuffer*>(rd.streams[size_t(s_tan)].buffer)->data.data() +
                                 rd.streams[size_t(s_tan)].offset,
                        16);
            expect_near(gn.x, en.x, 1e-4f, "neg-det inverse-transpose world normal X");
            expect_near(gn.y, en.y, 1e-4f, "neg-det inverse-transpose world normal Y");
            expect_near(gn.z, en.z, 1e-4f, "neg-det inverse-transpose world normal Z");
            expect_near(gt.w, 1.0f, 1e-6f, "neg-det flips tangent handedness w (-1 -> +1)");
        }
        for (auto& o : objs) destroy_mesh_obj(o);
        retire_object(tan_mesh);
    }

    // B) MaterialPropertyBlock exclusion:
    //    - Opaque [plain, mpb, plain] merges plain pair and leaves MPB alone (2 draws).
    //    - Transparent [plain, mpb, plain] keeps original order and emits 3 draws.
    {
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {1, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {2, 0, 0}));
        objs[1].mr->edit_property_block().set_float(property_id("_Custom"), 42.0f);
        dev.reset();
        run_draw_list(cam, objs, tcache, 11);
        expect_eq(dev.draws.size(), size_t(2), "opaque MPB renderer excluded while plain neighbours group");
        mat->render_queue = 3000;
        dev.reset();
        run_draw_list(cam, objs, tcache, 111);
        expect_eq(dev.draws.size(), size_t(3), "transparent MPB renderer splits run into 3 draws");
        mat->render_queue = 2000;
        for (auto& o : objs) destroy_mesh_obj(o);
    }

    // C) DisableBatching=True shader tag exclusion.
    {
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat_nobatch, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_nobatch, {1, 0, 0}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 12);
        expect_eq(dev.draws.size(), size_t(2), "DisableBatching=True shader is not batched");
        for (auto& o : objs) destroy_mesh_obj(o);
    }

    // D) Lightmap exclusion.
    {
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {1, 0, 0}));
        objs[0].mr->set_lightmap(Renderer::Lightmap{0, {1, 1, 0, 0}});
        objs[1].mr->set_lightmap(Renderer::Lightmap{0, {1, 1, 0, 0}});
        dev.reset();
        run_draw_list(cam, objs, tcache, 13);
        expect_eq(dev.draws.size(), size_t(2), "lightmapped MeshRenderers are not dynamically batched");
        for (auto& o : objs) destroy_mesh_obj(o);
    }

    // E) >300 vertex limit exclusion.
    {
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(big_mesh, mat, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(big_mesh, mat, {1, 0, 0}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 14);
        expect_eq(dev.draws.size(), size_t(dev.instanced_shader ? 1 : 2), "only instancing accepts >300 vertices");
        for (auto& o : objs) destroy_mesh_obj(o);
    }

    // F) Mismatched vertex channel layout splits batches.
    {
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(no_uv_mesh, mat, {1, 0, 0}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 15);
        expect_eq(dev.draws.size(), size_t(2), "mismatched channel layouts do not merge");
        for (auto& o : objs) destroy_mesh_obj(o);
    }

    // G) Forward-lit local point light exclusion vs out-of-range batching.
    {
        Shader* sh_lit = make_test_shader(dev, false, /*forward_lit=*/true);
        Material* mat_lit = new Material();
        mat_lit->shader = sh_lit;

        auto* lgo = new GameObject();
        auto* ltr = new Transform();
        ltr->set_local_position({0.0f, 0.0f, 0.0f});
        lgo->add_component(ltr);
        auto* pt = new Light();
        pt->type = Light::Point;
        pt->range = 2.0f;
        pt->intensity = 1.0f;
        lgo->add_component(pt);
        note_light_changed(pt);
        begin_camera_lighting();

        // Two meshes far from the point light (x=50, x=52, add=0) batch together;
        // two opaque meshes inside the SAME point light (x=0, x=0.5, identical ObjectLights tuple) also batch!
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat_lit, {50.0f, 0.0f, 0.0f}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_lit, {52.0f, 0.0f, 0.0f}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_lit, {0.0f, 0.0f, 0.0f}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_lit, {0.5f, 0.0f, 0.0f}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 16);
        expect_eq(dev.draws.size(), size_t(2),
                  "Forward-lit opaque meshes sharing identical ObjectLights merge (2 batches: outside + inside)");
        expect_eq(dev.draws[0].instance_count, dev.instanced_shader ? 2u : 1u, "far pair uses expected path");
        expect_eq(dev.draws[1].instance_count, dev.instanced_shader ? 2u : 1u, "inside pair uses expected path");

        // Second point light at x=20 splits meshes touching different local lights.
        auto* lgo2 = new GameObject();
        auto* ltr2 = new Transform();
        ltr2->set_local_position({20.0f, 0.0f, 0.0f});
        lgo2->add_component(ltr2);
        auto* pt2 = new Light();
        pt2->type = Light::Point;
        pt2->range = 2.0f;
        pt2->intensity = 1.0f;
        lgo2->add_component(pt2);
        note_light_changed(pt2);
        begin_camera_lighting();
        objs[3].tr->set_local_position({20.0f, 0.0f, 0.0f});
        dev.reset();
        run_draw_list(cam, objs, tcache, 160);
        expect_eq(dev.draws.size(), size_t(3),
                  "Forward-lit meshes touching different point lights do not merge (outside pair + pt1 + pt2)");
        objs[3].tr->set_local_position({0.5f, 0.0f, 0.0f});
        retire_object(lgo2);
        note_light_changed(pt);
        begin_camera_lighting();

        // Custom bounds reaching pt moves objs[0] from the outside group into the inside group (still 2 draws: 1+3).
        objs[0].mr->set_custom_bounds({-50, 0, 0}, {1, 1, 1});
        dev.reset();
        run_draw_list(cam, objs, tcache, 161);
        expect_eq(dev.draws.size(), size_t(2),
                  "custom bounds reaching the light splits objs[0] from objs[1] and matches the inside group");
        expect_eq(dev.draws[0].instance_count, dev.instanced_shader ? 3u : 1u, "inside group now has 3 meshes");
        expect_eq(dev.draws[0].index_count, dev.instanced_shader ? 3u : 9u, "inside group index count");
        expect_eq(dev.draws[1].index_count, uint32_t(3), "remaining outside mesh draws alone");
        objs[0].mr->reset_custom_bounds();

        // Transparent ForwardLit meshes with local ForwardAdd (add_count > 0) MUST NOT batch (alpha + additive).
        mat_lit->render_queue = 3000;
        dev.reset();
        run_draw_list(cam, objs, tcache, 162);
        expect_eq(dev.draws.size(), size_t(3),
                  "transparent ForwardLit meshes outside light batch (1 draw), inside light stay unbatched (2 draws)");
        mat_lit->render_queue = 2000;

        ltr->set_local_position({100, 0, 0});
        note_light_changed(pt);
        begin_camera_lighting();
        dev.reset();
        run_draw_list(cam, objs, tcache, 17);
        expect_eq(dev.draws.size(), size_t(1), "moving the light rechecks all instances of the same mesh");
        objs[0].tr->local_scale = {-1, 1, 1};
        objs[0].tr->mark_transform_changed();
        dev.reset();
        run_draw_list(cam, objs, tcache, 18);
        expect_eq(dev.draws.size(), size_t(2), "negative scale still splits a warm batch");
        mat_lit->shader = sh_nobatch;
        dev.reset();
        run_draw_list(cam, objs, tcache, 19);
        expect_eq(dev.draws.size(), size_t(4), "material changes still exclude a warm mesh");
        for (auto& o : objs) destroy_mesh_obj(o);
        retire_object(lgo);
        retire_object(mat_lit);
        retire_object(sh_lit);
        flush_graveyard();
    }

    // G2) Directional-cookie-only scene (zero local lights): transparent meshes with ForwardAdd MUST NOT batch
    //     across the additive pass, while opaque meshes still batch cleanly.
    {
        Shader* sh_dc = make_test_shader(dev, false, /*forward_lit=*/true, /*extra_pass=*/false, nullptr,
                                         /*forward_add=*/true);
        Material* mat_dc = new Material();
        mat_dc->shader = sh_dc;

        auto* dgo = new GameObject();
        auto* dtr = new Transform();
        dgo->add_component(dtr);
        auto* dir = new Light();
        dir->type = Light::Directional;
        dir->intensity = 1.5f;
        auto* dc_tex = new Texture2D();
        dc_tex->reinitialize(4, 4, false, 0xffffffffu);
        dir->cookie_id = dc_tex->instance_id;
        dgo->add_component(dir);
        note_light_changed(dir);
        begin_camera_lighting();

        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat_dc, {0.0f, 0.0f, 0.0f}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_dc, {2.0f, 0.0f, 0.0f}));

        // Transparent: ForwardBase + ForwardAdd(DIRECTIONAL_COOKIE) must remain per-object (2 * 2 = 4 draws).
        mat_dc->render_queue = 3000;
        dev.reset();
        run_draw_list(cam, objs, tcache, 163);
        expect_eq(dev.draws.size(), size_t(4),
                  "directional-cookie-only transparent meshes do not batch across ForwardAdd (4 draws)");

        // Opaque: ForwardBase + ForwardAdd(DIRECTIONAL_COOKIE) batches cleanly (1 base + 1 add = 2 draws).
        mat_dc->render_queue = 2000;
        dev.reset();
        run_draw_list(cam, objs, tcache, 164);
        expect_eq(dev.draws.size(), size_t(2),
                  "directional-cookie-only opaque meshes still batch cleanly (1 base + 1 add = 2 draws)");

        // Removing the cookie leaves a single ForwardBase directional light (add_count == 0): transparent batches.
        dir->cookie_id = 0;
        note_light_changed(dir);
        begin_camera_lighting();
        mat_dc->render_queue = 3000;
        dev.reset();
        run_draw_list(cam, objs, tcache, 165);
        expect_eq(dev.draws.size(), size_t(1),
                  "cookie-less directional transparent meshes batch cleanly when add_count == 0 (1 draw)");

        for (auto& o : objs) destroy_mesh_obj(o);
        dc_tex->tex.reset();
        retire_object(dc_tex);
        retire_object(dgo);
        retire_object(mat_dc);
        retire_object(sh_dc);
        flush_graveyard();
        note_light_changed();
        begin_camera_lighting();
    }

    // H) Multi-pass Forward shader exclusion (preserves per-object pass ordering).
    {
        Shader* sh_multi = make_test_shader(dev, false, false, /*extra_pass=*/true);
        Material* mat_multi = new Material();
        mat_multi->shader = sh_multi;
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat_multi, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_multi, {1, 0, 0}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 17);
        expect_eq(dev.draws.size(), size_t(4), "2-pass Forward shader stays unbatched (2 objects * 2 passes = 4 draws)");
        for (auto& o : objs) destroy_mesh_obj(o);
        retire_object(mat_multi);
        retire_object(sh_multi);
    }

    // I) The compiled PS can drop or introduce a transform. Run on both CPU and instanced paths.
    auto check_fragment = [&](const char* declared, bool reflected, const char* uniform, bool batch) {
        Shader* sh_ps_mat = make_test_shader(dev, false, false, false, declared);
        auto& ps = sh_ps_mat->data->subshaders[0].passes[0].ps.variants[0];
        if (reflected) ps.program = std::make_shared<ReflectedFragment>(uniform);
        Material* mat_ps_mat = new Material();
        mat_ps_mat->shader = sh_ps_mat;
        std::vector<MeshObj> objs;
        objs.push_back(spawn_mesh_obj(small_mesh, mat_ps_mat, {0, 0, 0}));
        objs.push_back(spawn_mesh_obj(small_mesh, mat_ps_mat, {1, 0, 0}));
        dev.reset();
        run_draw_list(cam, objs, tcache, 18);
        expect_eq(dev.draws.size(), size_t(batch ? 1 : 2), "fragment transform controls draw merging");
        if (batch && dev.draws.size() == 1) {
            expect_eq(dev.draws[0].instance_count, dev.instanced_shader ? 2u : 1u, "fragment permits instancing");
            expect_eq(dev.draws[0].index_count, dev.instanced_shader ? 3u : 6u, "fragment permits CPU batching");
        }
        for (auto& o : objs) destroy_mesh_obj(o);
        retire_object(mat_ps_mat);
        retire_object(sh_ps_mat);
    };
    check_fragment("unity_WorldToObject", true, nullptr, true);
    check_fragment("unity_WorldToObject", true, "unity_MatrixVP", true);
    check_fragment("unity_WorldToObject", false, nullptr, false);
    check_fragment("unity_WorldToObject", true, "unity_WorldToObject", false);
    for (const char* name : {"unity_ObjectToWorld", "unity_MatrixMVP", "unity_MatrixMV", "glstate_matrix_mvp",
                             "glstate_matrix_modelview0", "unity_WorldTransformParams", "block.unity_WorldToObject[0]"})
        check_fragment(nullptr, true, name, false);

    retire_object(no_uv_mesh);
    retire_object(big_mesh);
    retire_object(small_mesh);
    retire_object(mat_nobatch);
    retire_object(mat);
    retire_object(sh_nobatch);
    retire_object(sh);
    flush_graveyard();
}

void test_vertex_program_cache() {
    using Cache = gfx::gxm::VertexProgramCache<int>;
    gfx::VertexAttrib attrs[17]{};
    gfx::DrawCall c;
    c.attribs = attrs;
    for (int i = 0; i < 16; ++i) {
        attrs[i] = {gfx::Semantic::TexCoord, uint8_t(i), gfx::AttribFormat::Float32, 4,
                    uint8_t(i), uint16_t(65535 - i)};
        c.streams[i].stride = 16;
    }
    int programs[8]{};
    for (int n = 9; n <= 16; ++n) {
        Cache cache;
        c.attrib_count = c.stream_count = n;
        for (int i = 0; i < 8; ++i) {
            c.streams[n - 1].instanced = (i & 1) != 0;
            const bool wide = i & 2, identity = i & 4;
            expect(!cache.find(c, wide, identity), "step rate, index width and identity select distinct programs");
            const uint8_t map[] = {uint8_t(i), uint8_t(n - 1)};
            cache.remember(c, wide, identity, &programs[i], map, 2);
            const auto* hit = cache.find(c, wide, identity);
            expect(hit && hit->vp == &programs[i], "wide layout MRU hit");
        }
        for (int i : {2, 6, 3, 7, 4, 1, 5, 0}) {
            c.streams[n - 1].instanced = (i & 1) != 0;
            c.streams[0].offset += 64;
            const auto* hit = cache.find(c, i & 2, i & 4);
            expect(hit && hit->vp == &programs[i] && hit->gxm_stream_count == 2 &&
                   hit->stream_of[0] == i && hit->stream_of[1] == n - 1, "mixed layouts retain their stream maps");
        }
        // Padding differences must not turn a repeated layout into a miss.
        reinterpret_cast<uint8_t*>(&attrs[n - 1])[5] = 0xa5;
        expect(cache.find(c, false, false) != nullptr, "attribute padding is ignored");
        attrs[n - 1].offset ^= 0x8000;
        expect(!cache.find(c, false, false), "last attribute high offset bit matters");
        attrs[n - 1].offset ^= 0x8000;
        c.streams[n - 1].stride++;
        expect(!cache.find(c, false, false), "last stream stride matters");
        cache.remember(c, false, false, nullptr, nullptr, 0);
        c.streams[n - 1].stride--;
        expect(cache.find(c, false, false) != nullptr, "ring replacement protects MRU");
        c.streams[n - 1].instanced = true;
        expect(!cache.find(c, false, false), "ring replacement evicts the next entry");
        c.streams[n - 1].instanced = false;
    }
    Cache cache;
    c.attrib_count = 17;
    cache.remember(c, false, false, programs, nullptr, 0);
    expect(!cache.find(c, false, false), "oversized layouts bypass the cache");

    gfx::Program vs;
    using gfx::Semantic;
    vs.inputs = {{Semantic::TexCoord, 7}};
    auto tint = [&] {
        const auto offset = gfx::default_vertex_attrib_offset(vs, Semantic::TexCoord, 7);
        return gfx::kDefaultVertexAttribs + offset / sizeof(float);
    };
    expect(tint()[0] == 0 && tint()[3] == 0, "ordinary missing UV7 defaults to zero");
    for (uint8_t i = 4; i <= 6; ++i) vs.inputs.push_back({Semantic::TexCoord, i});
    expect(tint()[0] == 1 && tint()[1] == 1 && tint()[2] == 1 && tint()[3] == 1,
           "complete instance signature defaults to white");
    vs.inputs.back().components = 3;
    expect(tint()[0] == 0 && tint()[3] == 0, "partial instance row keeps ordinary UV defaults");
}

void test_gpu_instancing(SpyDevice& dev, Camera* cam, bool enabled) {
    struct Stream { uint16_t stride, indexSource; };
    gfx::gxm::VertexProgramKey<uint64_t, Stream> key;
    key.ns = 1;
    key.streams[0] = {48, 0};
    auto instanced = key;
    instanced.streams[0].indexSource = 2;
    gfx::gxm::VertexProgramKeyHash hash;
    expect(!(key == instanced) && hash(key) != hash(instanced), "GXM patcher key includes instance source");
    expect(gfx::gxm::stream_key({nullptr, 48, 0, true}) != gfx::gxm::stream_key({nullptr, 48, 0, false}),
           "GXM per-program stream key includes step rate");
    expect(gfx::max_instances(3) == 65535 && gfx::max_instances(100000) == 42949, "GXM instance and product caps");

    dev.instanced_shader = true;
    auto* sh = make_test_shader(dev);
    auto* mat = new Material();
    mat->shader = sh;
    auto* mesh = make_box_tri_mesh(true, false, true, 301);
    const Quaternion rot = axis_angle({1, 2, 3}, 0.7f);
    const Matrix4 world = Matrix4::trs({2,-1,4}, rot, {2,3,0.5f});
    std::vector<MeshObj> objs{spawn_mesh_obj(mesh, mat, {2,-1,4}, rot, {2,3,0.5f}),
                              spawn_mesh_obj(mesh, mat, {3,4,5})};
    detail::TransformWorldCache cache(false);
    detail::set_dynamic_batching_3d_for_test(0);
    dev.reset();
    run_draw_list(cam, objs, cache, 201);
    expect_eq(dev.draws.size(), size_t(enabled ? 1 : 2), "RADICAL_GPU_INSTANCING controls large-mesh grouping");
    if (enabled && dev.draws.size() == 1) {
        const auto& draw = dev.draws.front();
        const auto& s = draw.streams.back();
        expect(draw.instance_count == 2 && draw.index_count == 3 && s.instanced && s.stride == 48 &&
               draw.vs_world.bit_equals(Matrix4::identity()), "two instances, one template and identity object matrix");
        detail::InstanceRows rows[2];
        std::memcpy(rows, static_cast<TestBuffer*>(s.buffer)->data.data() + s.offset, sizeof rows);
        const auto& a = rows[0];
        expect_near(rows[1].x.w, 3, 1e-5f, "second instance translation");
        const Vector3 v{0.4f, 0.2f, -0.3f};
        auto project = [&](Vector4 r) { return r.x*v.x + r.y*v.y + r.z*v.z + r.w; };
        const Vector3 expected = world.point(v);
        expect_near(project(a.x), expected.x, 1e-5f, "row dot position x");
        expect_near(project(a.y), expected.y, 1e-5f, "row dot position y");
        expect_near(project(a.z), expected.z, 1e-5f, "row dot position z");
        const Vector3 x{a.x.x,a.y.x,a.z.x}, y{a.x.y,a.y.y,a.z.y}, z{a.x.z,a.y.z,a.z.z};
        using namespace unity_math;
        const Vector3 normal = unit3(add(add(scale(cross(y,z), v.x), scale(cross(z,x), v.y)), scale(cross(x,y), v.z)));
        const Matrix4 inv = world.inverse();
        const Vector3 ref = unit3({dot(inv.vector({1,0,0}), v), dot(inv.vector({0,1,0}), v),
                                   dot(inv.vector({0,0,1}), v)});
        expect_near(dot(normal, ref), 1, 1e-5f, "normal matches inverse transpose");
    }
    auto split = [&](int stamp, const char* why) {
        dev.reset();
        run_draw_list(cam, objs, cache, stamp);
        expect_eq(dev.draws.size(), size_t(2), why);
    };
    dev.capable = false;
    split(202, "unsupported device falls back");
    dev.capable = true;
    objs[1].go->layer = 1;
    split(203, "layer mismatch");
    objs[1].go->layer = 0;
    objs[1].mr->receive_shadows = !objs[0].mr->receive_shadows;
    split(204, "receiver mismatch");
    objs[1].mr->receive_shadows = objs[0].mr->receive_shadows;
    objs[1].mr->rendering_layer_mask ^= 1;
    split(205, "rendering layer mismatch");
    objs[1].mr->rendering_layer_mask ^= 1;
    auto* clone = new Material();
    clone->shader = sh;
    objs[1].mr->set_shared_materials({clone});
    dev.reset();
    run_draw_list(cam, objs, cache, 207);
    expect_eq(dev.draws.size(), size_t(enabled ? 1 : 2), "draw-equivalent material can instance");
    clone->props.set_float(property_id("_Test"), 4);
    split(208, "different material properties");
    objs[1].mr->set_shared_materials({mat});
    retire_object(clone);
    auto* second = make_box_tri_mesh(true, false, true, 301);
    objs[1].mf->shared_mesh = second;
    split(209, "separate meshes with identical layout");
    objs[1].mf->shared_mesh = mesh;
    retire_object(second);
    objs[1].tr->local_scale = {1,0,1};
    objs[1].tr->mark_transform_changed();
    split(210, "singular matrix");
    objs[1].tr->local_scale = {1,1,1};
    objs[1].tr->mark_transform_changed();
    const uint32_t idx[] = {1,2,3};
    mesh->set_indices(1, 0, idx, 3, true, 0);
    dev.reset();
    run_draw_list(cam, objs, cache, 206);
    expect_eq(dev.draws.size(), size_t(enabled ? 2 : 4), "each submesh keeps its own indexed draw");
    // A light at the AABB boundary must select the same objects with or without the cull cache.
    auto* parent_go = new GameObject();
    auto* parent = new Transform();
    parent_go->add_component(parent);
    parent->local_rotation = axis_angle({0,0,1}, 0.61f);
    parent->local_scale = {1.5f,-0.75f,1};
    parent->mark_transform_changed();
    objs[0].tr->set_parent(parent);
    objs[0].mr->set_custom_bounds({1,-1,0}, {2,2,0.1f});
    cache.begin_pass(true, 211);
    Vector3 c, e, expected_c, expected_e;
    detail::transform_aabb(cache.world_of(objs[0].tr), {1,-1,0}, {2,2,0.1f}, expected_c, expected_e);
    objs[0].mr->compute_world_bounds(c, e);
    expect(!std::memcmp(&c, &expected_c, sizeof c) && !std::memcmp(&e, &expected_e, sizeof e),
           "mesh local-light bounds match the draw transform exactly");
    for (auto& o : objs) destroy_mesh_obj(o);
    retire_object(parent_go);
    retire_object(mesh);
    retire_object(mat);
    retire_object(sh);
    flush_graveyard();
}

void test_pass_contract(SpyDevice& dev, Camera* cam) {
    cam->rendering_path = Camera::DeferredLighting;
    for (int mode = 0; mode < 3; ++mode) {
        auto* sh = make_test_shader(dev, false, false, true);
        auto& passes = sh->data->subshaders[0].passes;
        passes[0].tags["LightMode"] = "PrePassBase";
        passes[1].tags["LightMode"] = "PrePassFinal";
        if (mode == 1) passes[1].vs.variants[0].program->inputs.pop_back();
        if (mode == 2) passes.emplace_back().type = 2;
        auto* mat = new Material();
        mat->shader = sh;
        const auto flags = detail::material_dynamic_batch_3d_flags(mat);
        expect(bool(flags & detail::kInstanceRows) == (mode == 0),
               "both legacy passes must opt in and GrabPass must be absent");
        retire_object(mat);
        retire_object(sh);
    }
    cam->rendering_path = 1;
    flush_graveyard();
}

void test_forward_fragment_variants(SpyDevice& dev) {
    auto* sh = make_test_shader(dev, false, true, true);
    auto& passes = sh->data->subshaders[0].passes;
    passes[1].tags["LightMode"] = "ForwardAdd";
    sh->data->keyword_names = {"DIRECTIONAL", "SAFE"};
    auto& variants = passes[1].ps.variants;
    variants.emplace_back().keywords = {0};
    variants.back().program = std::make_shared<ReflectedFragment>("unity_WorldToObject");
    variants.emplace_back().keywords = {0, 1};
    variants.back().program = std::make_shared<ReflectedFragment>(nullptr);
    auto* mat = new Material();
    mat->shader = sh;
    expect(!detail::material_dynamic_batch_3d_flags(mat), "directional add prevents CPU and GPU merging");
    mat->keywords = {"SAFE"};
    mat->touch_keywords();
    expect(detail::material_dynamic_batch_3d_flags(mat) & detail::kInstanceRows,
           "keyword change rechecks the selected fragment");
    retire_object(mat);
    retire_object(sh);

    // A mesh particle can receive a different compiled PS for the same SPOT keywords.
    CgProgram cg;
    cg.has_spot_cookie_variant = true;
    sh = make_test_shader(dev, false, true, true);
    auto& lit = sh->data->subshaders[0].passes;
    for (auto& pass : lit) pass.vs.variants[0].program->inputs.push_back({gfx::Semantic::TexCoord, 7, 7, 4});
    lit[1].tags["LightMode"] = "ForwardAdd";
    auto& add = lit[1].ps.variants[0];
    lit[1].vs.variants[0].cg = add.cg = &cg;
    add.cg_alternates[{&cg, {"RADICAL_SPOT_COOKIE"}}].program =
        std::make_shared<ReflectedFragment>("glstate_matrix_mvp");
    mat = new Material();
    mat->shader = sh;
    const auto flags = detail::material_dynamic_batch_3d_flags(mat);
    expect((flags & detail::kDynBatch3dAllowed) && !(flags & detail::kInstanceColor),
           "cookie alternate prevents mesh particle instancing");
    retire_object(mat);
    retire_object(sh);
    flush_graveyard();
}

void test_particle_instances(SpyDevice& dev, bool enabled) {
    using namespace radical::particles;
    auto* mesh = make_box_tri_mesh();
    auto* sh = make_test_shader(dev);
    auto& vs = sh->data->subshaders[0].passes[0].vs.variants[0].program;
    vs->inputs.push_back({gfx::Semantic::TexCoord, 7, 7, 4});
    auto* mat = new Material();
    mat->shader = sh;
    auto* go = new GameObject();
    go->add_component(new Transform());
    auto* ps = new ParticleSystem();
    auto* pr = new ParticleSystemRenderer();
    go->add_component(ps);
    go->add_component(pr);
    ps->edit().main.simulation_space = 1;
    ps->edit().main.size3d = true;
    reconcile(ps);
    pr->set_shared_material(0, mat);
    pr->render_mode = 4;
    pr->render_alignment = 1;
    pr->mesh_id = mesh->instance_id;
    for (int i = 0; i < 2; ++i) {
        Particle p{};
        p.position = {float(i), 0, 6};
        p.start_size = {2,3,4};
        p.start_color = 0xffbb7733u + i;
        p.start_lifetime = p.lifetime = 2;
        ps->particles.push_back(p);
    }
    sync_nonempty(ps);
    dev.reset();
    draw_renderer(pr);
    expect_eq(dev.draws.size(), size_t(1), "one mesh particle draw");
    if (!dev.draws.empty()) {
        const auto& d = dev.draws[0];
        expect_eq(d.instance_count, enabled ? 2u : 1u, "particle instance count");
        expect_eq(d.index_count, enabled ? 3u : 6u, "particle template indices vs CPU expansion");
        if (enabled && d.streams.back().instanced) {
            const auto& stream = d.streams.back();
            expect(stream.stride == 52 && d.attribs.back().format == gfx::AttribFormat::UNorm8 &&
                   d.attribs.back().offset == 48, "packed particle tint");
            detail::ParticleInstance data[2];
            std::memcpy(data, static_cast<TestBuffer*>(stream.buffer)->data.data() + stream.offset, sizeof data);
            expect(data[0].color == 0xffbb7733u && data[1].color == 0xffbb7734u, "particle RGBA order");
            expect(data[1].rows.x.w == 1 && data[1].rows.z.w == 6 && data[1].rows.x.x == 2 &&
                   data[1].rows.y.y == 3 && data[1].rows.z.z == 4, "particle world position and 3D size");
            const auto* vb = d.streams.front().buffer;
            dev.reset();
            draw_renderer(pr);
            expect(dev.draws.size() == 1 && dev.draws.front().streams.front().buffer == vb, "template VB reused");
            pr->enable_gpu_instancing = false;
            dev.reset();
            draw_renderer(pr);
            expect(dev.draws.size() == 1 && dev.draws.front().index_count == 6, "renderer opt-out selects CPU expansion");
            pr->enable_gpu_instancing = true;
            pr->flip.x = 1;
            dev.reset();
            draw_renderer(pr);
            expect(dev.draws.size() == 1 && dev.draws.front().index_count == 6, "UV flips select CPU expansion");
        }
    }
    retire_object(go);
    retire_object(mesh);
    retire_object(mat);
    retire_object(sh);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    SpyDevice dev;
    set_device_for_test(&dev);

    auto* cam_go = new GameObject();
    auto* cam_tr = new Transform();
    cam_go->add_component(cam_tr);
    auto* cam = new Camera();
    cam->rendering_path = 1;  // Forward
    cam_go->add_component(cam);
    detail::g_current = cam;

    if (argc > 1) {
        test_vertex_program_cache();
        const bool enabled = std::string(argv[1]) == "instanced";
        test_gpu_instancing(dev, cam, enabled);
        if (enabled) {
            test_exclusions(dev, cam);
            test_pass_contract(dev, cam);
            test_forward_fragment_variants(dev);
        }
        test_particle_instances(dev, enabled);
    } else {
        test_draw_count_reduction_and_geometry_equivalence(dev, cam);
        test_exclusions(dev, cam);
        test_mesh_caches();
    }

    detail::g_current = nullptr;
    detail::set_dynamic_batching_3d_for_test(-1);
    retire_object(cam_go);
    flush_graveyard();
    set_device_for_test(nullptr);
    return radical::test::summary("dynamic_batch_3d");
}
