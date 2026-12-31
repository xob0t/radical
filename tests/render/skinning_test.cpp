// Unit tests for SkinnedMeshRenderer CPU skinning optimizations:
// - Generalized Mesh::rigid_single_bone_index() for any bone k >= 0 (UInt32/UInt16/UInt8/Float,
//   with/without weights, duplicate same-bone influences, out-of-bounds/zero-weight slots,
//   multi-bone rejection, zero-valid-influence rejection, revision invalidation);
// - try_rigid_single_bone_world() parity with CPU skinning for k != 0, null/destroyed/OOB fallback;
// - Cross-frame bone-pose cache & bounded persistent Dynamic GPU VB (promotion on repeat pose,
//   zero-upload replay across frames including unrelated transform_gen bumps and rigid root+bone
//   motion, in-place write_buffer(0) update on intermittent motion, demotion to transient ring on
//   sustained motion, mesh revision invalidation, retire/forget_mesh release, idle-frame eviction,
//   and 4 MiB total-budget LRU eviction);
// - Compact 24-byte SkinnedPosNormal layout (no tangents) vs 40-byte SkinnedVertex (with tangents);
// - Numerical parity (< 1e-5) across dim=2 and dim=4, UInt32/UInt16/UInt8 indices, orthonormal,
//   uniform-scale, reflection, non-uniform scale/shear, unnormalized weights, degenerate zero normal,
//   and missing/destroyed bone slots.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "core/object.h"
#include "core/unity_math.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm_secondary.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

bool near_f(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

bool near_v3(Vector3 a, Vector3 b, float eps = 1e-4f) {
    return near_f(a.x, b.x, eps) && near_f(a.y, b.y, eps) && near_f(a.z, b.z, eps);
}

bool near_v4(Vector4 a, Vector4 b, float eps = 1e-4f) {
    return near_f(a.x, b.x, eps) && near_f(a.y, b.y, eps) && near_f(a.z, b.z, eps) && near_f(a.w, b.w, eps);
}

bool near_m4(const Matrix4& a, const Matrix4& b, float eps = 1e-4f) {
    for (int i = 0; i < 16; ++i)
        if (!near_f(a.m[i], b.m[i], eps)) return false;
    return true;
}

Quaternion quat_axis_angle(Vector3 axis, float rad) {
    const float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
    const float s = std::sin(rad * 0.5f) / len;
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(rad * 0.5f)};
}

Vector3 ref_unit(Vector3 v) {
    const float len2 = v.x * v.x + v.y * v.y + v.z * v.z;
    if (len2 == 0.0f) return {0.0f, 0.0f, 0.0f};
    const float inv = 1.0f / std::sqrt(len2);
    return {v.x * inv, v.y * inv, v.z * inv};
}

// Independent reference CPU skinning (no fast paths, full 4x4 inverse-transpose for normals).
std::vector<SkinnedVertex> reference_skin(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world) {
    const auto& binds = mesh.bind_poses();
    const size_t count = std::min(binds.size(), skin.bone_ids.size());
    const Matrix4 local = world.inverse();
    std::vector<Matrix4> pose(count), nmat(count);
    std::vector<bool> valid(count, false);
    for (size_t i = 0; i < count; ++i) {
        auto* t = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        if (!t || t->is_destroyed()) continue;
        pose[i] = local * transform_local_to_world(t) * binds[i];
        const Matrix4 inv = pose[i].inverse();
        nmat[i] = Matrix4{};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) nmat[i].at(r, c) = inv.at(c, r);
        valid[i] = true;
    }

    const MeshBlob *positions = mesh.channel(0), *normals = mesh.channel(1), *tangents = mesh.channel(2);
    const MeshBlob *weights = mesh.channel(12), *indices = mesh.channel(13);
    const size_t nv = size_t(mesh.vertex_count());
    const int n_inf = std::min<int>(4, indices->dim);
    std::vector<SkinnedVertex> out(nv);
    for (size_t v = 0; v < nv; ++v) {
        float p[4]{}, n[4]{}, t[4]{}, w[4]{1, 0, 0, 0}, ids[4]{};
        positions->read_floats(v, p);
        if (normals) normals->read_floats(v, n);
        if (tangents) tangents->read_floats(v, t);
        if (weights) weights->read_floats(v, w);
        indices->read_floats(v, ids);
        const Vector3 vp{p[0], p[1], p[2]}, vn{n[0], n[1], n[2]}, vt{t[0], t[1], t[2]};
        Vector3 ap{}, an{}, at{};
        float sum = 0.0f;
        for (int j = 0; j < n_inf; ++j) {
            if (!(w[j] > 0.0f) || !std::isfinite(w[j])) continue;
            if (!(ids[j] >= 0.0f && ids[j] < float(count))) continue;
            const size_t bi = size_t(ids[j]);
            if (!valid[bi]) continue;
            const Vector3 tp = pose[bi].point(vp);
            ap = {ap.x + tp.x * w[j], ap.y + tp.y * w[j], ap.z + tp.z * w[j]};
            if (normals) {
                const Vector3 tn = nmat[bi].vector(vn);
                an = {an.x + tn.x * w[j], an.y + tn.y * w[j], an.z + tn.z * w[j]};
            }
            if (tangents) {
                const Vector3 tt = pose[bi].vector(vt);
                at = {at.x + tt.x * w[j], at.y + tt.y * w[j], at.z + tt.z * w[j]};
            }
            sum += w[j];
        }
        if (sum == 0.0f) {
            out[v] = {vp, vn, {t[0], t[1], t[2], t[3]}};
        } else {
            const float inv = 1.0f / sum;
            const Vector3 ut = tangents ? ref_unit(at) : Vector3{0, 0, 0};
            out[v] = {{ap.x * inv, ap.y * inv, ap.z * inv}, normals ? ref_unit(an) : Vector3{0, 0, 0},
                      {ut.x, ut.y, ut.z, t[3]}};
        }
    }
    return out;
}

struct TrackingBuffer final : gfx::Buffer {
    int* live_counter = nullptr;
    std::vector<uint8_t> data;
    ~TrackingBuffer() override {
        if (live_counter) --(*live_counter);
    }
};

struct SpyDevice final : gfx::Device {
    int create_buffer_calls = 0;
    int create_dynamic_calls = 0;
    int write_buffer_calls = 0;
    int update_buffer_calls = 0;
    int live_buffers = 0;
    gfx::Buffer* last_written_buf = nullptr;
    size_t last_written_offset = 0;
    size_t last_written_size = 0;
    bool fail_write_buffer = false;
    bool direct = false;
    int maps = 0, unmaps = 0;
    size_t mapped_bytes = 0;
    const std::thread::id owner = std::this_thread::get_id();

    uint8_t* map_ring_write(gfx::Buffer* buf, size_t offset, size_t size) override {
        if (!direct) return nullptr;
        expect(owner == std::this_thread::get_id() && maps == unmaps, "map on render thread, one outstanding");
        expect(buf->usage == gfx::BufferUsage::Static && offset + size <= buf->size, "map valid ring slice");
        ++maps;
        mapped_bytes = size;
        return static_cast<TrackingBuffer*>(buf)->data.data() + offset;
    }
    void unmap_ring_write(gfx::Buffer*, size_t size) override {
        expect(owner == std::this_thread::get_id() && size == mapped_bytes, "unmap whole batch on render thread");
        ++unmaps;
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
        ++create_buffer_calls;
        if (usage == gfx::BufferUsage::Dynamic) ++create_dynamic_calls;
        auto b = std::make_unique<TrackingBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        b->live_counter = &live_buffers;
        ++live_buffers;
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        ++update_buffer_calls;
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<TrackingBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (fail_write_buffer) return false;
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        ++write_buffer_calls;
        last_written_buf = buf;
        last_written_offset = offset;
        last_written_size = size;
        std::memcpy(static_cast<TrackingBuffer*>(buf)->data.data() + offset, data, size);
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
    void draw(const gfx::DrawCall&) override {}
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

// Helper: builds a minimal skinned mesh with `nv` vertices, optional normals/tangents, and given bind poses.
void init_basic_mesh(Mesh& mesh, size_t nv, bool with_normals, bool with_tangents,
                     const std::vector<Matrix4>& binds) {
    std::vector<Vector3> pos(nv), nrm(nv);
    std::vector<Vector4> tan(nv);
    for (size_t v = 0; v < nv; ++v) {
        const float f = float(v) * 0.37f + 0.5f;
        pos[v] = {std::sin(f), std::cos(f * 1.3f), float(v) * 0.1f - 1.0f};
        nrm[v] = ref_unit({std::cos(f), std::sin(f * 0.7f), 0.5f});
        tan[v] = {nrm[v].z, 0.0f, -nrm[v].x, (v & 1) ? -1.0f : 1.0f};
    }
    if (nv >= 1 && with_normals) nrm[nv - 1] = {0.0f, 0.0f, 0.0f};  // degenerate zero normal
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), int(nv));
    if (with_normals) {
        mesh.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), int(nv));
    }
    if (with_tangents) {
        mesh.set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tan.data()), int(nv));
    }
    const uint32_t tri[3] = {0, nv > 1 ? 1u : 0u, nv > 2 ? 2u : 0u};
    if (nv) mesh.set_indices(0, 0, tri, 3, false, 0);
    else mesh.set_submesh_count(1);
    mesh.set_bind_poses(binds);
}

void check_gpu_skin_parity(const Mesh& mesh, const SkinBonePoses& poses, const std::vector<GpuSkinVertex>& stream,
                           const std::vector<Vector4>& rows, float position_eps = .001f, float normal_eps = .001f) {
    std::vector<uint8_t> cpu;
    uint32_t stride = 0;
    expect(skin_vertices_packed(mesh, poses, cpu, stride), "CPU reference skin");
    for (size_t v = 0; v < stream.size(); ++v) {
        float p[4], n[4], t[4]{};
        mesh.channel(0)->read_floats(v, p);
        mesh.channel(1)->read_floats(v, n);
        if (mesh.channel(2)) mesh.channel(2)->read_floats(v, t);
        float w[4], sum = 0, pos[3]{}, normal[3]{}, tangent[3]{};
        for (int j = 0; j < 4; ++j) sum += (w[j] = unity_math::half_to_float(stream[v].weights[j]));
        expect(near_f(sum, 1, 0.0005f), "normalized within half precision");
        for (int j = 0; j < 4; ++j) {
            for (int r = 0; r < 3; ++r) {
                const Vector4 row = rows[3 * stream[v].indices[j] + r];
                pos[r] += w[j] / sum * (row.x*p[0] + row.y*p[1] + row.z*p[2] + row.w);
                normal[r] += w[j] / sum * (row.x*n[0] + row.y*n[1] + row.z*n[2]);
                tangent[r] += w[j] / sum * (row.x*t[0] + row.y*t[1] + row.z*t[2]);
            }
        }
        SkinnedVertex expected{};
        std::memcpy(&expected, cpu.data() + stride * v, stride);
        if (position_eps == 0)
            expect(std::memcmp(pos, &expected.position, sizeof pos) == 0, "GPU position bit parity");
        else
            expect(near_v3({pos[0],pos[1],pos[2]}, expected.position, position_eps), "GPU position parity");
        if (normal_eps > 0)
            expect(near_v3(ref_unit({normal[0],normal[1],normal[2]}), expected.normal, normal_eps), "GPU normal parity");
        if (mesh.channel(2)) {
            const auto u = ref_unit({tangent[0], tangent[1], tangent[2]});
            expect(near_v4({u.x, u.y, u.z, t[3]}, expected.tangent, .001f), "GPU tangent and handedness parity");
        }
    }
}

void test_gpu_skin() {
    Mesh mesh;
    init_basic_mesh(mesh, 4, true, false, std::vector<Matrix4>(4, Matrix4::identity()));
    uint32_t ids[] = {2,999,999,999, 1,2,0,0, 3,2,1,0, 1,0,2,3};
    float weights[] = {2,0,0,0, 2,3,0,0, 0.1f,0.2f,0.3f,0.4f, 1,2,3,4};
    auto update = [&] {
        mesh.set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<uint8_t*>(weights), 4);
        mesh.set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<uint8_t*>(ids), 4);
    };
    update();
    std::vector<GpuSkinVertex> stream;
    expect(pack_gpu_skin_stream(mesh, stream), "pack one/two/four influences");
    expect(stream.size() == 4 && stream[0].indices[0] == 2 && stream[0].indices[1] == 0 &&
           stream[0].weights[0] == 0x3c00, "single influence normalized and unused lanes safe");
    SkinBonePoses poses;
    for (int i = 0; i < 4; ++i) {
        poses.valid.push_back(1);
        poses.poses.push_back(Matrix4::trs({float(i) * 0.2f, -0.3f, float(i) * -0.5f},
            quat_axis_angle({1,2,3}, 0.4f * i), {1.5f, 1.5f, 1.5f}));
    }
    std::vector<Vector4> rows;
    expect(pack_skin_palette(mesh, poses, rows) && rows.size() == 12, "three rows per pose");
    std::vector<uint8_t> cpu;
    uint32_t stride = 0;
    expect(skin_vertices_packed(mesh, poses, cpu, stride), "CPU reference skin");
    for (size_t v = 0; v < 4; ++v) {
        float p[4], n[4];
        mesh.channel(0)->read_floats(v, p);
        mesh.channel(1)->read_floats(v, n);
        float w[4], sum = 0, pos[3]{}, normal[3]{};
        for (int j = 0; j < 4; ++j) sum += (w[j] = unity_math::half_to_float(stream[v].weights[j]));
        expect(near_f(sum, 1, 0.0005f), "normalized within half precision");
        for (int j = 0; j < 4; ++j) {
            for (int r = 0; r < 3; ++r) {
                const Vector4 row = rows[3 * stream[v].indices[j] + r];
                pos[r] += w[j] / sum * (row.x*p[0] + row.y*p[1] + row.z*p[2] + row.w);
                normal[r] += w[j] / sum * (row.x*n[0] + row.y*n[1] + row.z*n[2]);
            }
        }
        SkinnedPosNormal expected;
        std::memcpy(&expected, cpu.data() + stride * v, sizeof expected);
        expect(near_v3({pos[0],pos[1],pos[2]}, expected.position, 0.001f), "GPU position parity");
        expect(near_v3(ref_unit({normal[0],normal[1],normal[2]}), expected.normal, 0.001f), "GPU normal parity");
    }
    mesh.set_bind_poses(std::vector<Matrix4>(5, Matrix4::identity()));
    poses.sparse = true;
    poses.valid.push_back(0);
    poses.poses.push_back(Matrix4::identity());
    expect(pack_skin_palette(mesh, poses, rows) && rows.size() == 15 && rows[12].x == 0,
           "sparse unused slot preserves palette addressing");
    poses.valid[1] = 0;
    expect(!pack_skin_palette(mesh, poses, rows), "missing joint falls back");
    poses.valid[1] = 1;
    poses.poses[1].m[0] += 1e-5f;
    expect(pack_skin_palette(mesh, poses, rows), "small rotation drift stays within the shared-scale tolerance");
    poses.poses[1] = Matrix4::scale(2,2,2);
    expect(!pack_skin_palette(mesh, poses, rows), "different uniform bone scales fall back");
    bool scaled = false;
    expect(pack_skin_palette(mesh, poses, rows, &scaled) && scaled, "scaled shader accepts per-bone uniform scales");
    expect(skin_vertices_packed(mesh, poses, cpu, stride), "scaled CPU reference");
    // Vertex 1 mixes bones 1 and 2, with different scales and rotations.
    float source[4];
    mesh.channel(1)->read_floats(1, source);
    Vector3 blended{};
    for (int j = 0; j < 2; ++j) {
        const auto* b = rows.data() + 3 * stream[1].indices[j];
        const float s2 = b[0].x*b[0].x + b[1].x*b[1].x + b[2].x*b[2].x;
        const float nw = unity_math::half_to_float(stream[1].weights[j]) / s2;
        auto component = [&](Vector4 r) { return nw * (r.x*source[0] + r.y*source[1] + r.z*source[2]); };
        blended.x += component(b[0]);
        blended.y += component(b[1]);
        blended.z += component(b[2]);
    }
    SkinnedPosNormal expected;
    std::memcpy(&expected, cpu.data() + stride, sizeof expected);
    expect(near_v3(ref_unit(blended), expected.normal, 0.001f), "per-influence inverse transpose matches CPU");
    poses.poses[1].m[4] = .2f;
    expect(!pack_skin_palette(mesh, poses, rows, &scaled), "scaled shader rejects shear");
    poses.poses[1] = Matrix4::scale(0,0,0);
    expect(!pack_skin_palette(mesh, poses, rows, &scaled), "scaled shader rejects singular transforms");
    poses.poses[1] = Matrix4::scale(1.5f,1.5f,1.5f);
    expect(pack_skin_palette(mesh, poses, rows, &scaled) && !scaled, "shared scale clears the shader requirement");
    poses.poses[1] = Matrix4::scale(1,2,3);
    expect(!pack_skin_palette(mesh, poses, rows), "nonuniform bone falls back");
    expect(!pack_skin_palette(mesh, poses, rows, &scaled), "scaled shader rejects anisotropic bones");
    weights[0] = 0;
    update();
    expect(!pack_gpu_skin_stream(mesh, stream), "unbound vertex keeps CPU rest pose");
    weights[0] = 1;
    ids[0] = 255;
    update();
    mesh.set_bind_poses(std::vector<Matrix4>(256, Matrix4::identity()));
    expect(pack_gpu_skin_stream(mesh, stream) && stream[0].indices[0] == 255, "last byte index legal");
    ids[0] = 256;
    update();
    expect(!pack_gpu_skin_stream(mesh, stream), "out of range index cannot wrap");
    mesh.set_bind_poses(std::vector<Matrix4>(257, Matrix4::identity()));
    expect(!pack_gpu_skin_stream(mesh, stream), "oversize skeleton falls back");
}

void test_gpu_skin_affine() {
    Mesh mesh;
    init_basic_mesh(mesh, 3, true, true, std::vector<Matrix4>(2, Matrix4::identity()));
    const uint8_t ids[] = {0,1, 0,1, 0,1};
    // Exactly representable binary16 weights isolate palette math from stream quantization.
    const float weights[] = {.5f,.5f, .25f,.75f, .75f,.25f};
    mesh.set_channel(13, gfx::AttribFormat::UInt8, 2, ids, 3);
    mesh.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(weights), 3);
    std::vector<GpuSkinVertex> stream;
    expect(pack_gpu_skin_stream(mesh, stream), "pack shared vertices");
    SkinBonePoses poses;
    poses.valid = {1,1};
    poses.poses = {Matrix4::identity(), Matrix4::scale(1,2,3)};
    auto& bone = poses.poses[1];
    std::vector<Vector4> rows;
    expect(!pack_skin_palette(mesh, poses, rows), "nonuniform scale needs inverse-transpose normals");
    bone.at(0, 1) = .375f;
    bone.at(2, 3) = -.25f;
    expect(pack_skin_palette(mesh, poses, rows, false), "no NORMAL input accepts finite affine shear and scale");
    check_gpu_skin_parity(mesh, poses, stream, rows, 0, 0);
    bone.at(3, 0) = .125f;
    expect(!pack_skin_palette(mesh, poses, rows, false), "position-only rejects projective transforms");
    bone.at(3, 0) = 0;
    bone.at(2, 3) = std::numeric_limits<float>::infinity();
    expect(!pack_skin_palette(mesh, poses, rows, false), "position-only rejects nonfinite transforms");

    // Small uniform scale drift within 1e-4 squared-scale tolerance preserves normal parity.
    bone = Matrix4::trs({.25f,0,0}, quat_axis_angle({0,0,1}, .1f), {1.00004f,1.00004f,1.00004f});
    expect(pack_skin_palette(mesh, poses, rows), "tiny uniform scale drift within shared-scale tolerance");
    check_gpu_skin_parity(mesh, poses, stream, rows, 1e-5f, .001f);
    // Regression: 0.5 * I + 0.5 * (RotZ(180 deg) * Scale(1.5)) on normal (1,0,0) flips sign under
    // direct linear blending (-0.25 -> -1) vs CPU inverse-transpose (+0.167 -> +1).
    {
        Mesh flip_mesh;
        init_basic_mesh(flip_mesh, 1, true, false, std::vector<Matrix4>(2, Matrix4::identity()));
        const float n_x[3] = {1.f, 0.f, 0.f};
        flip_mesh.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(n_x), 1);
        const uint8_t flip_ids[] = {0, 1};
        const float flip_w[] = {.5f, .5f};
        flip_mesh.set_channel(13, gfx::AttribFormat::UInt8, 2, flip_ids, 1);
        flip_mesh.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(flip_w), 1);
        std::vector<GpuSkinVertex> flip_stream;
        expect(pack_gpu_skin_stream(flip_mesh, flip_stream), "pack opposite-rotation scale-mismatch vertex");
        SkinBonePoses flip_poses;
        flip_poses.valid = {1, 1};
        flip_poses.poses = {Matrix4::identity(),
                            Matrix4::trs({0,0,0}, quat_axis_angle({0,0,1}, 3.14159265f), {1.5f,1.5f,1.5f})};
        std::vector<Vector4> flip_rows;
        expect(!pack_skin_palette(flip_mesh, flip_poses, flip_rows),
               "0.5*I + 0.5*(RotZ(180)*Scale(1.5)) rejects GPU normal palette to prevent reversed normal");
        std::vector<uint8_t> cpu;
        uint32_t stride = 0;
        expect(skin_vertices_packed(flip_mesh, flip_poses, cpu, stride), "CPU inverse-transpose reference");
        SkinnedPosNormal ref{};
        std::memcpy(&ref, cpu.data(), sizeof ref);
        expect(near_v3(ref.normal, {1.f, 0.f, 0.f}, .001f),
               "CPU inverse-transpose normal points +X (direct palette would flip to -X)");
        expect(pack_skin_palette(flip_mesh, flip_poses, flip_rows, false),
               "position-only pass still accepts 0.5*I + 0.5*(RotZ(180)*Scale(1.5))");
        check_gpu_skin_parity(flip_mesh, flip_poses, flip_stream, flip_rows, 0, 0);
    }
    bone = Matrix4::scale(1.2f,1.2f,1.2f);
    expect(!pack_skin_palette(mesh, poses, rows), "mismatched uniform scales across shared vertices fall back");
    expect(pack_skin_palette(mesh, poses, rows, false), "position-only ignores scale ratio");
}

void test_gpu_skin_groups() {
    Mesh mesh;
    init_basic_mesh(mesh, 4, true, true, std::vector<Matrix4>(5, Matrix4::identity()));
    uint8_t ids[] = {2,0, 3,1, 0,2, 1,3};
    uint8_t weights[] = {64,191, 128,127, 255,0, 192,63};
    auto set_ids = [&] { mesh.set_channel(13, gfx::AttribFormat::UInt8, 2, ids, 4); };
    set_ids();
    mesh.set_channel(12, gfx::AttribFormat::UNorm8, 2, weights, 4);
    std::vector<GpuSkinVertex> stream;
    expect(pack_gpu_skin_stream(mesh, stream), "tangents and quantized influences support GPU skin");
    SkinBonePoses poses;
    poses.valid = {1,1,1,1,1};
    poses.poses = {Matrix4::identity(), Matrix4::scale(2,2,2), Matrix4::scale(-1,1,1),
                   Matrix4::scale(2,2,2.00001f), Matrix4::scale(1,2,3)};
    std::vector<Vector4> rows;
    expect(pack_skin_palette(mesh, poses, rows) && rows[6].x == -1 && rows[10].y == 2 && rows[12].x == 0,
           "disjoint scales, reflection, small drift and unused nonuniform joint");
    check_gpu_skin_parity(mesh, poses, stream, rows);
    poses.valid[4] = 0;
    expect(pack_skin_palette(mesh, poses, rows), "missing unused joint without sparse CPU plan");
    poses.valid[3] = 0;
    expect(!pack_skin_palette(mesh, poses, rows), "missing used joint");
    poses.valid[3] = 1;
    poses.poses[2] = Matrix4::scale(1,1,1.1f);
    expect(!pack_skin_palette(mesh, poses, rows), "anisotropy within a group");
    poses.poses[2] = Matrix4::identity();
    poses.poses[2].m[4] = .01f;
    expect(!pack_skin_palette(mesh, poses, rows), "sheared bone");
    poses.poses[2] = Matrix4::identity();
    ids[6] = 2;
    set_ids();
    expect(!pack_skin_palette(mesh, poses, rows), "mesh revision joins groups through a blended vertex");
    ids[6] = 1;
    set_ids();
    uint16_t half[8];
    for (int i = 0; i < 8; ++i) half[i] = unity_math::float_to_half(weights[i] / 255.f);
    mesh.set_channel(12, gfx::AttribFormat::Float16, 2, reinterpret_cast<const uint8_t*>(half), 4);
    expect(pack_gpu_skin_stream(mesh, stream) && pack_skin_palette(mesh, poses, rows), "half weights split groups again");
}

void benchmark_gpu_skin_groups() {
    constexpr int count = 10000;
    Mesh mesh;
    init_basic_mesh(mesh, count, true, true, std::vector<Matrix4>(64, Matrix4::identity()));
    std::vector<uint8_t> ids(count * 2), weights(count * 2, 127);
    for (int i = 0; i < count; ++i) {
        ids[2*i] = uint8_t(i % 64);
        ids[2*i+1] = uint8_t((i + 2) % 64);
    }
    mesh.set_channel(13, gfx::AttribFormat::UInt8, 2, ids.data(), count);
    mesh.set_channel(12, gfx::AttribFormat::UNorm8, 2, weights.data(), count);
    SkinBonePoses poses;
    poses.valid.assign(64, 1);
    for (int i = 0; i < 64; ++i) poses.poses.push_back(i % 2 ? Matrix4::scale(2,2,2) : Matrix4::identity());
    std::vector<Vector4> rows;
    std::vector<uint8_t> cpu;
    uint32_t stride = 0;
    auto measure = [](auto run) {
        expect(run(), "warm skin benchmark");
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 500; ++i) if (!run()) return -1.;
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / 500;
    };
    const double cpu_us = measure([&] { return skin_vertices_packed(mesh, poses, cpu, stride); });
    const double palette_us = measure([&] { return pack_skin_palette(mesh, poses, rows); });
    std::printf("10000 vertices: CPU %.2f us (%zu bytes), palette %.2f us (%zu bytes)\n",
                cpu_us, cpu.size(), palette_us, rows.size() * sizeof(Vector4));
}

void test_secondary_buffers() {
    using namespace gfx::gxm;
    gfx::Program vs;
    vs.inputs = {{gfx::Semantic::BlendIndices}, {gfx::Semantic::BlendWeight}};
    expect(!supports_gpu_skin(&vs, 64, true), "absence is opt-out");
    expect(add_secondary_buffer(vs, 0, 3072, "") &&
           add_secondary_member(vs, 0, "u_SkinBones", 0, 4, 192, true), "anonymous palette reflection");
    expect(supports_gpu_skin(&vs, 64, true) && !supports_gpu_skin(&vs, 65, true) &&
           !supports_gpu_skin(&vs, 64, false), "shader capacity and switch");
    vs.inputs.pop_back();
    expect(!supports_gpu_skin(&vs, 1, true), "requires both inputs");
    expect(add_secondary_buffer(vs, 13, 16, "Custom") && !add_secondary_buffer(vs, 14, 16, "") &&
           !add_secondary_buffer(vs, 13, 16, "Duplicate"), "secondary slot range and uniqueness");
    expect(add_secondary_buffer(vs, 1, 96, "") &&
           add_secondary_member(vs, 1, "u_PerCamera.unity_MatrixVP", 0, 4, 4, true) &&
           add_secondary_member(vs, 1, "u_PerCamera._Time", 20, 4, 1, true), "camera word offsets");
    gfx::ProgramLayout layout;
    layout.constants = {{"unity_MatrixVP", 0, 64, 64}, {"_Time", 1, 0, 16}};
    auto copies = camera_copies(*vs.uniform_buffer(1), layout);
    struct Slot : std::vector<uint8_t> {
        using std::vector<uint8_t>::vector;
        uint64_t cache_key = 1;
    };
    Slot slots[2] = {Slot(128, 17), Slot(16, 29)};
    SecondaryUpload upload;
    upload.camera(1, 96, copies, slots);
    expect(upload.bytes[0] == 17 && upload.bytes[63] == 17 && upload.bytes[64] == 0 &&
           upload.bytes[80] == 29, "camera fields and padding");
    upload.epoch = 7;
    upload.address = &vs;
    upload.camera(1, 96, copies, slots);
    expect(upload.current(7) && !upload.current(8), "cached camera still respects ring wrap");
    slots[0][0]++;
    ++slots[0].cache_key;
    upload.camera(1, 96, copies, slots);
    expect(upload.current(7) && !upload.current(8), "object change reuses camera until wrap");
    slots[1][0]++;
    ++slots[1].cache_key;
    upload.camera(1, 96, copies, slots);
    expect(!upload.current(7) && upload.bytes[80] == 30, "camera change requires upload");
    auto remapped = copies;
    remapped[1].slot = 0;
    upload.camera(2, 96, remapped, slots);
    expect(upload.bytes[80] == 18 && upload.sources.size() == 1, "new program remaps source with unchanged spans");
    remapped[1].dst = 64;
    upload.camera(3, 96, remapped, slots);
    expect(upload.bytes[64] == 18 && upload.bytes[80] == 0, "new destination clears previous camera holes");
    upload.assign(slots[0].data(), 96);
    upload.camera(3, 96, remapped, slots);
    expect(upload.bytes[0] == 17 && upload.bytes[80] == 0, "explicit buffer invalidates camera keys");
    slots[0].resize(64);
    ++slots[0].cache_key;
    upload.camera(3, 96, remapped, slots);
    expect(upload.bytes[0] == 0 && upload.bytes[64] == 18, "shorter source zeros missing fields");
    expect(upload.assign(slots[0].data(), 48) && !upload.assign(slots[0].data(), 48), "palette byte dedup");
    slots[0][47]++;
    expect(upload.assign(slots[0].data(), 48), "palette change invalidates upload");
    // Non-struct u_PerCamera member names (no dot) must not match constants via npos+1 wraparound.
    gfx::Program bare_cam;
    expect(add_secondary_buffer(bare_cam, 1, 16, "u_PerCamera") &&
           add_secondary_member(bare_cam, 1, "u_PerCamera", 0, 4, 1, true), "bare u_PerCamera member");
    gfx::ProgramLayout bare_layout;
    bare_layout.constants = {{"u_PerCamera", 0, 0, 16}};
    expect(camera_copies(*bare_cam.uniform_buffer(1), bare_layout).empty(), "non-struct u_PerCamera ignored");
    // Secondary ring-tail bounds: short uploads (e.g. 48B identity in 3072B u_SkinBones) must wrap
    // early so the full declared buffer size stays inside the mapped transient ring.
    uint8_t fake_ring[4096]{};
    expect(secondary_span_fits(fake_ring + 1024, fake_ring, sizeof fake_ring, 3072), "exact ring-tail fit");
    expect(!secondary_span_fits(fake_ring + 1025, fake_ring, sizeof fake_ring, 3072), "1B past ring end rejected");
    expect(!secondary_span_fits(nullptr, fake_ring, sizeof fake_ring, 64), "null address rejected");
    expect(secondary_transient_request(0, 1u << 20, 64, 3072, 192, 3200) == 112,
           "normal allocation reserves only uploaded bytes plus alignment");
    expect(secondary_transient_request((1u << 20) - 512, 1u << 20, 64, 3072, 192, 3200) == 3248,
           "ring tail wraps so full reflected buffer bytes stay in-bounds");
    expect(secondary_transient_request((1u << 20) - 64, 1u << 20, 0, 0, 64, 3072) == 0,
           "zero need requests nothing");
}

void test_rigid_single_bone_any_k() {
    std::vector<Matrix4> binds = {
        Matrix4::trs({1, 0, 0}, {0, 0, 0, 1}, {1, 1, 1}),
        Matrix4::trs({0, 2, 0}, quat_axis_angle({0, 1, 0}, 0.5f), {1, 1, 1}),
        Matrix4::trs({-3, 1, 4}, quat_axis_angle({1, 0, 0}, 0.8f), {1, 1, 1}),
        Matrix4::trs({0, 0, -2}, quat_axis_angle({0, 0, 1}, -0.4f), {1, 1, 1}),
    };

    // 1. UInt32 indices, all vertices bound exclusively to bone k = 2 (including duplicate bone-2
    //    influences, zero-weight slot on bone 1, and out-of-bounds bone 99 with positive weight).
    {
        Mesh mesh;
        init_basic_mesh(mesh, 4, true, false, binds);
        const uint32_t idx[4 * 4] = {
            2, 1, 99, 0,
            2, 2, 0, 0,
            0, 2, 1, 3,
            99, 2, 0, 0,
        };
        const float wt[4 * 4] = {
            1.0f, 0.0f, 0.5f, 0.0f,
            0.4f, 0.6f, 0.0f, 0.0f,
            0.0f, 0.8f, 0.0f, 0.0f,
            0.3f, 1.0f, 0.0f, 0.0f,
        };
        mesh.set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(wt), 4);
        mesh.set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(idx), 4);
        expect_eq(mesh.rigid_single_bone_index(), 2, "rigid single bone detects k=2 in 4-bone rig");
        expect(mesh.is_rigid_single_bone(), "is_rigid_single_bone true for k=2");

        // Verify try_rigid_single_bone_world matches CPU skinning transformed by world.
        Transform b0, b1, b2, b3;
        b0.local_position = {10, 0, 0};
        b1.local_position = {0, 20, 0};
        b2.local_position = {3, -5, 7};
        b2.local_rotation = quat_axis_angle({0, 1, 0}, 1.1f);
        b3.local_position = {0, 0, 30};
        SkinnedMeshRenderer skin;
        skin.mesh_id = mesh.instance_id;
        skin.bone_ids = {b0.instance_id, b1.instance_id, b2.instance_id, b3.instance_id};
        const Matrix4 world = Matrix4::trs({-2, 4, 1}, quat_axis_angle({0, 0, 1}, 0.3f), {1, 1, 1});

        Matrix4 out_world{};
        expect(try_rigid_single_bone_world(mesh, skin, world, out_world), "try_rigid_single_bone_world succeeds for k=2");
        const Matrix4 expected_world = transform_local_to_world(&b2).mul_affine(binds[2]);
        expect(near_m4(out_world, expected_world, 1e-5f), "rigid world matrix equals bone2_world * bind_poses[2]");

        std::vector<SkinnedVertex> cpu;
        expect(skin_vertices(mesh, skin, world, cpu), "CPU skinning succeeds on rigid k=2 mesh");
        const MeshBlob* pos_blob = mesh.channel(0);
        const auto* src_pos = reinterpret_cast<const Vector3*>(pos_blob->data());
        for (size_t v = 0; v < cpu.size(); ++v) {
            const Vector3 from_cpu = world.point(cpu[v].position);
            const Vector3 from_rigid = out_world.point(src_pos[v]);
            expect(near_v3(from_cpu, from_rigid, 1e-4f), "rigid world point matches CPU skinned world point");
        }

        // Fallback when bone k is out of range of skin.bone_ids -> world matrix.
        SkinnedMeshRenderer short_skin;
        short_skin.bone_ids = {b0.instance_id, b1.instance_id};
        Matrix4 oob_world{};
        expect(try_rigid_single_bone_world(mesh, short_skin, world, oob_world),
               "OOB bone k falls back to rigid world");
        expect(near_m4(oob_world, world, 1e-6f), "OOB bone k outputs renderer world");

        // Fallback when bone k is null (0) -> world matrix.
        SkinnedMeshRenderer null_bone_skin;
        null_bone_skin.bone_ids = {b0.instance_id, b1.instance_id, 0, b3.instance_id};
        Matrix4 null_world{};
        expect(try_rigid_single_bone_world(mesh, null_bone_skin, world, null_world),
               "null bone k falls back to rigid world");
        expect(near_m4(null_world, world, 1e-6f), "null bone k outputs renderer world");

        // Empty bone_ids -> false.
        SkinnedMeshRenderer empty_skin;
        expect(!try_rigid_single_bone_world(mesh, empty_skin, world, null_world),
               "empty bone_ids rejects rigid single bone");

        // Revision invalidation: switching vertex 3 to bone 3 turns rigid -> multi-bone.
        uint32_t idx_multi[4 * 4];
        std::memcpy(idx_multi, idx, sizeof(idx));
        idx_multi[3 * 4 + 1] = 3;
        mesh.set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(idx_multi), 4);
        expect_eq(mesh.rigid_single_bone_index(), -1, "mesh edit invalidates rigid single bone cache");
        expect(!mesh.is_rigid_single_bone(), "multi-bone mesh reports is_rigid_single_bone false");
    }

    // 2. UInt16 indices (dim=2) bound to k = 3, and UInt8 without weights channel bound to k = 1.
    {
        Mesh m16;
        init_basic_mesh(m16, 3, true, false, binds);
        const uint16_t idx16[3 * 2] = {3, 0, 3, 1, 3, 2};
        const float wt2[3 * 2] = {1, 0, 1, 0, 1, 0};
        m16.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt2), 3);
        m16.set_channel(13, gfx::AttribFormat::UInt16, 2, reinterpret_cast<const uint8_t*>(idx16), 3);
        expect_eq(m16.rigid_single_bone_index(), 3, "UInt16 dim=2 rigid single bone k=3");

        Mesh m8;
        init_basic_mesh(m8, 3, true, false, binds);
        const uint8_t idx8[3 * 2] = {1, 2, 1, 3, 1, 0};
        m8.set_channel(13, gfx::AttribFormat::UInt8, 2, idx8, 3);
        expect_eq(m8.rigid_single_bone_index(), 1, "UInt8 without weights binds only slot 0 (k=1)");
    }

    // 3. Reject when any vertex has zero valid weights (would remain in world space).
    {
        Mesh mz;
        init_basic_mesh(mz, 3, true, false, binds);
        const uint32_t idx[3 * 2] = {2, 0, 2, 0, 2, 0};
        const float wt[3 * 2] = {1, 0, 0, 0, 1, 0};
        mz.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt), 3);
        mz.set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(idx), 3);
        expect_eq(mz.rigid_single_bone_index(), -1, "vertex with zero valid weight rejects rigid single bone");
    }
}

void test_skinning_math_parity() {
    auto run_case = [](const char* label, bool uniform_ortho, bool with_tangents, int dim, gfx::AttribFormat idx_fmt) {
        std::vector<Matrix4> binds(4);
        std::vector<Transform> bones(4);
        if (uniform_ortho) {
            // Shared uniform scale 1.75 with one reflected bone (-1.75 on X) to verify uniform-ortho fast path!
            binds[0] = Matrix4::trs({0.5f, -0.2f, 0.1f}, quat_axis_angle({1, 0, 0}, 0.2f), {1, 1, 1});
            binds[1] = Matrix4::trs({-0.3f, 0.7f, -0.4f}, quat_axis_angle({0, 1, 0}, -0.6f), {1, 1, 1});
            binds[2] = Matrix4::trs({0.1f, 0.2f, 0.9f}, quat_axis_angle({0, 0, 1}, 0.9f), {1, 1, 1});
            binds[3] = Matrix4::trs({-0.8f, -0.5f, 0.3f}, quat_axis_angle({1, 1, 0}, 0.4f), {1, 1, 1});
            bones[0].local_position = {1, 2, 3};
            bones[0].local_rotation = quat_axis_angle({0, 1, 0}, 0.5f);
            bones[0].local_scale = {1.75f, 1.75f, 1.75f};
            bones[1].local_position = {-2, 1, 0.5f};
            bones[1].local_rotation = quat_axis_angle({1, 0, 1}, -0.8f);
            bones[1].local_scale = {-1.75f, 1.75f, 1.75f};  // reflected uniform scale!
            bones[2].local_position = {0.2f, -3, 1.5f};
            bones[2].local_rotation = quat_axis_angle({0, 0, 1}, 1.3f);
            bones[2].local_scale = {1.75f, 1.75f, 1.75f};
            bones[3].local_position = {3, 0, -1};
            bones[3].local_rotation = quat_axis_angle({1, 1, 1}, -0.3f);
            bones[3].local_scale = {1.75f, 1.75f, 1.75f};
        } else {
            // Non-uniform scales + rotations -> forces full inverse-transpose normal matrices.
            binds[0] = Matrix4::trs({0.2f, 0.1f, -0.3f}, quat_axis_angle({1, 0, 0}, 0.3f), {1, 2, 0.5f});
            binds[1] = Matrix4::trs({-0.5f, 0.4f, 0.2f}, quat_axis_angle({0, 1, 0}, 0.7f), {0.7f, 1.3f, 2.1f});
            binds[2] = Matrix4::trs({0.3f, -0.6f, 0.5f}, quat_axis_angle({0, 0, 1}, -0.5f), {2.0f, 0.5f, 1.5f});
            binds[3] = Matrix4::trs({-0.1f, 0.8f, -0.7f}, quat_axis_angle({1, 0, 1}, 1.0f), {1.1f, 0.8f, 0.9f});
            bones[0].local_position = {2, -1, 4};
            bones[0].local_rotation = quat_axis_angle({0, 1, 1}, 0.9f);
            bones[0].local_scale = {1.5f, 0.6f, 2.2f};
            bones[1].local_position = {-1, 3, -2};
            bones[1].local_rotation = quat_axis_angle({1, 0, 0}, -1.1f);
            bones[1].local_scale = {0.8f, 1.9f, 0.7f};
            bones[2].local_position = {0.5f, 0.5f, 2.5f};
            bones[2].local_rotation = quat_axis_angle({0, 0, 1}, 0.4f);
            bones[2].local_scale = {1.2f, 1.2f, 1.2f};
            bones[3].local_position = {-3, -2, 1};
            bones[3].local_rotation = quat_axis_angle({0, 1, 0}, -0.2f);
            bones[3].local_scale = {0.5f, 2.5f, 1.0f};
        }

        constexpr size_t kVerts = 12;
        Mesh mesh;
        init_basic_mesh(mesh, kVerts, true, with_tangents, binds);

        std::vector<float> wt(kVerts * size_t(dim), 0.0f);
        std::vector<uint32_t> idx32(kVerts * size_t(dim), 0u);
        auto set_v = [&](size_t v, std::initializer_list<uint32_t> bi, std::initializer_list<float> bw) {
            size_t j = 0;
            for (uint32_t id : bi)
                if (j < size_t(dim)) idx32[v * size_t(dim) + j++] = id;
            j = 0;
            for (float w : bw)
                if (j < size_t(dim)) wt[v * size_t(dim) + j++] = w;
        };
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        if (dim == 2) {
            set_v(0, {0, 1}, {1.0f, 0.0f});        // 1-bone slot 0
            set_v(1, {0, 2}, {0.0f, 1.0f});        // 1-bone slot 1
            set_v(2, {0, 1}, {0.6f, 0.4f});        // 2-bone normalized
            set_v(3, {1, 2}, {0.25f, 0.35f});      // 2-bone unnormalized (sum=0.6)
            set_v(4, {2, 3}, {0.5f, 0.5f});        // includes bone 3 (will be null in skin)
            set_v(5, {3, 99}, {0.5f, 0.5f});       // sum==0 fallback (null + OOB)
            set_v(6, {0, 1}, {-0.2f, 0.8f});       // negative weight ignored
            set_v(7, {1, 2}, {qnan, 0.7f});        // NaN weight ignored
            set_v(8, {0, 2}, {0.3f, 0.7f});        // 2-bone normalized
            set_v(9, {1, 0}, {0.9f, 0.1f});        // 2-bone normalized
            set_v(10, {2, 2}, {0.5f, 0.5f});       // duplicate bone
            set_v(11, {0, 1}, {0.4f, 0.6f});       // degenerate zero normal vertex
        } else {
            set_v(0, {0, 1, 2, 3}, {1.0f, 0.0f, 0.0f, 0.0f});        // 1-bone shortcut
            set_v(1, {0, 1, 2, 3}, {0.6f, 0.4f, 0.0f, 0.0f});        // 2-bone shortcut normalized
            set_v(2, {1, 2, 0, 0}, {0.2f, 0.3f, 0.0f, 0.0f});        // 2-bone shortcut unnormalized
            set_v(3, {0, 1, 2, 0}, {0.5f, 0.3f, 0.2f, 0.0f});        // 3-bone normalized
            set_v(4, {0, 1, 2, 3}, {0.25f, 0.25f, 0.25f, 0.25f});    // 4-bone with null bone 3
            set_v(5, {0, 1, 2, 0}, {0.1f, 0.2f, 0.3f, 0.4f});        // 4-bone all valid
            set_v(6, {3, 99, 3, 99}, {0.5f, 0.2f, 0.2f, 0.1f});      // sum==0 fallback
            set_v(7, {0, 1, 2, 0}, {-0.5f, 0.0f, 0.6f, qnan});       // negative + NaN filtered
            set_v(8, {2, 0, 1, 2}, {0.15f, 0.35f, 0.25f, 0.25f});    // 4-bone mixed
            set_v(9, {1, 2, 0, 1}, {0.8f, 0.4f, 0.2f, 0.1f});        // unnormalized sum=1.5
            set_v(10, {2, 0, 0, 0}, {0.0f, 0.0f, 0.0f, 0.0f});       // 1-bone shortcut sum==0
            set_v(11, {0, 1, 2, 0}, {0.3f, 0.4f, 0.2f, 0.1f});       // degenerate zero normal vertex
        }

        mesh.set_channel(12, gfx::AttribFormat::Float32, dim, reinterpret_cast<const uint8_t*>(wt.data()), int(kVerts));
        if (idx_fmt == gfx::AttribFormat::UInt32) {
            mesh.set_channel(13, idx_fmt, dim, reinterpret_cast<const uint8_t*>(idx32.data()), int(kVerts));
        } else if (idx_fmt == gfx::AttribFormat::UInt16) {
            std::vector<uint16_t> idx16(idx32.begin(), idx32.end());
            mesh.set_channel(13, idx_fmt, dim, reinterpret_cast<const uint8_t*>(idx16.data()), int(kVerts));
        } else {
            std::vector<uint8_t> idx8(idx32.begin(), idx32.end());
            mesh.set_channel(13, idx_fmt, dim, idx8.data(), int(kVerts));
        }

        SkinnedMeshRenderer skin;
        skin.mesh_id = mesh.instance_id;
        // Leave bone slot 3 null (0) to exercise missing-bone handling across all fast paths.
        skin.bone_ids = {bones[0].instance_id, bones[1].instance_id, bones[2].instance_id, 0};
        const Matrix4 world = Matrix4::trs({1.5f, -2.0f, 0.5f}, quat_axis_angle({0, 1, 0}, -0.35f), {1, 1, 1});

        const std::vector<SkinnedVertex> ref = reference_skin(mesh, skin, world);
        std::vector<SkinnedVertex> got;
        expect(skin_vertices(mesh, skin, world, got), label);
        expect_eq(got.size(), ref.size(), "vertex count matches reference");

        SkinBonePoses poses;
        expect(compute_skin_bone_poses(mesh, skin, world, poses), "compute_skin_bone_poses succeeds");
        std::vector<uint8_t> packed;
        uint32_t stride = 0;
        expect(skin_vertices_packed(mesh, poses, packed, stride), "skin_vertices_packed succeeds");
        expect_eq(stride, uint32_t(with_tangents ? sizeof(SkinnedVertex) : sizeof(SkinnedPosNormal)),
                  "packed stride is 24 without tangents and 40 with tangents");
        expect_eq(packed.size(), kVerts * size_t(stride), "packed byte size matches stride * nv");

        for (size_t v = 0; v < kVerts; ++v) {
            expect(near_v3(got[v].position, ref[v].position, 1e-4f), label);
            expect(near_v3(got[v].normal, ref[v].normal, 1e-4f), label);
            if (with_tangents) {
                expect(near_v4(got[v].tangent, ref[v].tangent, 1e-4f), label);
                const auto* pv = reinterpret_cast<const SkinnedVertex*>(packed.data()) + v;
                expect(std::memcmp(pv, &got[v], sizeof(SkinnedVertex)) == 0,
                       "packed SkinnedVertex matches skin_vertices bit-for-bit");
            } else {
                const auto* pn = reinterpret_cast<const SkinnedPosNormal*>(packed.data()) + v;
                expect(std::memcmp(&pn->position, &got[v].position, sizeof(Vector3)) == 0 &&
                           std::memcmp(&pn->normal, &got[v].normal, sizeof(Vector3)) == 0,
                       "packed SkinnedPosNormal matches skin_vertices position & normal bit-for-bit");
            }
            expect(std::isfinite(got[v].normal.x) && std::isfinite(got[v].normal.y) && std::isfinite(got[v].normal.z),
                   "skinned normal is finite (no NaN on degenerate zero normal)");
        }
    };

    run_case("dim2 uniform-ortho u32 no-tan", true, false, 2, gfx::AttribFormat::UInt32);
    run_case("dim2 non-ortho u32 no-tan", false, false, 2, gfx::AttribFormat::UInt32);
    run_case("dim2 uniform-ortho u16 with-tan", true, true, 2, gfx::AttribFormat::UInt16);
    run_case("dim2 non-ortho u8 with-tan", false, true, 2, gfx::AttribFormat::UInt8);
    run_case("dim4 uniform-ortho u32 no-tan", true, false, 4, gfx::AttribFormat::UInt32);
    run_case("dim4 non-ortho u32 no-tan", false, false, 4, gfx::AttribFormat::UInt32);
    run_case("dim4 uniform-ortho u16 with-tan", true, true, 4, gfx::AttribFormat::UInt16);
    run_case("dim4 non-ortho u8 with-tan", false, true, 4, gfx::AttribFormat::UInt8);
}

void test_pose_cache_and_persistent_vb() {
    SpyDevice dev;
    set_device_for_test(&dev);

    auto make_rigged_mesh = [](size_t nv, bool with_tangents) {
        auto m = std::make_unique<Mesh>();
        std::vector<Matrix4> binds = {Matrix4::identity(), Matrix4::trs({1, 0, 0}, {0, 0, 0, 1}, {1, 1, 1})};
        init_basic_mesh(*m, nv, true, with_tangents, binds);
        std::vector<uint32_t> idx(nv * 2);
        std::vector<float> wt(nv * 2);
        for (size_t v = 0; v < nv; ++v) {
            idx[v * 2 + 0] = 0;
            idx[v * 2 + 1] = 1;
            wt[v * 2 + 0] = 0.6f;
            wt[v * 2 + 1] = 0.4f;
        }
        m->set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt.data()), int(nv));
        m->set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(idx.data()), int(nv));
        return m;
    };

    {
        auto mesh = make_rigged_mesh(32, false);
        Transform b0, b1, unrelated;
        b0.local_position = {0, 1, 0};
        b1.local_position = {2, 0, 0};

        SkinnedMeshRenderer skin;
        skin.mesh_id = mesh->instance_id;
        skin.bone_ids = {b0.instance_id, b1.instance_id};
        Matrix4 world = Matrix4::identity();

        gfx::VertexStream stream{};
        std::unique_ptr<gfx::Buffer> large;

        // Frame 0: initial draw -> uploads to transient ring (no persistent VB yet).
        const int dyn_before = dev.create_dynamic_calls;
        const int writes_before = dev.write_buffer_calls;
        expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "frame 0 skin succeeds");
        expect(!large, "frame 0 uses ring, not large buffer");
        expect_eq(stream.stride, uint32_t(sizeof(SkinnedPosNormal)), "no-tangent mesh uses 24B stride");
        expect(skin.skin_cache_.persistent_buf == nullptr, "frame 0 does not yet allocate persistent VB");
        const int ring_writes_f0 = dev.write_buffer_calls - writes_before;
        expect(ring_writes_f0 == 1, "frame 0 writes once to transient ring");

        // Same frame repeat: O(1) hit, zero additional writes.
        gfx::VertexStream stream_same{};
        expect(detail::skin_mesh_renderer_once(&skin, world, stream_same, large), "same-frame skin hit");
        expect(stream_same.buffer == stream.buffer && stream_same.offset == stream.offset,
               "same-frame hit returns exact ring slice");
        expect_eq(dev.write_buffer_calls, writes_before + 1, "same-frame hit performs zero buffer writes");

        // Advance to Frame 1 with UNCHANGED pose -> promotes to persistent Dynamic VB.
        present_frame();
        const int dyn_f1_before = dev.create_dynamic_calls;
        const int writes_f1_before = dev.write_buffer_calls;
        expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "frame 1 promotes to persistent VB");
        expect(skin.skin_cache_.persistent_buf != nullptr, "persistent VB allocated on repeated pose");
        expect_eq(dev.create_dynamic_calls, dyn_f1_before + 1, "exactly one Dynamic VB created on promotion");
        expect_eq(dev.write_buffer_calls, writes_f1_before, "promotion creates buffer with initial data, no ring write");
        expect(stream.buffer == skin.skin_cache_.persistent_buf.get() && stream.offset == 0,
               "stream points to persistent VB at offset 0");
        expect_eq(dev.update_buffer_calls, 0, "never calls update_buffer (unsafe for GXM persistent buffers)");

        // Frame 2: pose still unchanged, EVEN AFTER unrelated transform bumps global transform_gen -> 0 writes!
        present_frame();
        unrelated.local_position = {5, 6, 7};
        unrelated.mark_transform_changed();
        const int dyn_f2_before = dev.create_dynamic_calls;
        const int writes_f2_before = dev.write_buffer_calls;
        gfx::VertexStream stream_f2{};
        expect(detail::skin_mesh_renderer_once(&skin, world, stream_f2, large), "frame 2 pose cache hit");
        expect(stream_f2.buffer == skin.skin_cache_.persistent_buf.get(), "frame 2 reuses persistent VB");
        expect_eq(dev.create_dynamic_calls, dyn_f2_before, "frame 2 creates no buffer");
        expect_eq(dev.write_buffer_calls, writes_f2_before, "frame 2 performs zero buffer writes");

        // Frame 3: world AND bones move rigidly together -> local-space poses still identical -> 0 writes!
        present_frame();
        const Matrix4 shift = Matrix4::trs({10, 0, 0}, {0, 0, 0, 1}, {1, 1, 1});
        b0.local_position = {10, 1, 0};
        b0.mark_transform_changed();
        b1.local_position = {12, 0, 0};
        b1.mark_transform_changed();
        const int writes_f3_before = dev.write_buffer_calls;
        gfx::VertexStream stream_f3{};
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream_f3, large),
               "frame 3 rigid root+bones translation hits pose cache");
        expect(stream_f3.buffer == skin.skin_cache_.persistent_buf.get(), "frame 3 reuses persistent VB");
        expect_eq(dev.write_buffer_calls, writes_f3_before, "frame 3 performs zero buffer writes");

        // Frame 4: bone 1 moves -> intermittent change updates persistent VB in-place via write_buffer(0)!
        present_frame();
        b1.local_position = {14, 2, -1};
        b1.mark_transform_changed();
        const int dyn_f4_before = dev.create_dynamic_calls;
        const int writes_f4_before = dev.write_buffer_calls;
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "frame 4 bone move updates persistent VB");
        expect(stream.buffer == skin.skin_cache_.persistent_buf.get(), "intermittent move keeps persistent VB");
        expect_eq(dev.create_dynamic_calls, dyn_f4_before, "intermittent move does not reallocate VB");
        expect_eq(dev.write_buffer_calls, writes_f4_before + 1, "intermittent move writes once via write_buffer");
        expect(dev.last_written_buf == skin.skin_cache_.persistent_buf.get() && dev.last_written_offset == 0,
               "write_buffer wrote persistent VB at offset 0");
        // Verify uploaded vertex bytes match fresh CPU skinning.
        std::vector<SkinnedVertex> expected_v;
        expect(skin_vertices(*mesh, skin, shift, expected_v), "reference CPU skin after bone move");
        const auto* gpu_v = reinterpret_cast<const SkinnedPosNormal*>(
            static_cast<const TrackingBuffer*>(skin.skin_cache_.persistent_buf.get())->data.data());
        for (size_t v = 0; v < expected_v.size(); ++v) {
            expect(near_v3(gpu_v[v].position, expected_v[v].position, 1e-5f) &&
                       near_v3(gpu_v[v].normal, expected_v[v].normal, 1e-5f),
                   "updated persistent VB bytes match new bone pose");
        }

        // Frame 5: bone stops again -> immediate persistent VB hit with zero writes!
        present_frame();
        const int writes_f5_before = dev.write_buffer_calls;
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "frame 5 pose hit after intermittent move");
        expect_eq(dev.write_buffer_calls, writes_f5_before, "frame 5 zero writes");

        // Mesh revision change invalidates cached pose & updates vertex data.
        present_frame();
        mesh->changed();
        const int writes_rev_before = dev.write_buffer_calls;
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "mesh revision change re-skins");
        expect(dev.write_buffer_calls > writes_rev_before, "mesh revision change forces upload");

        // Re-promote if detached, then test sustained per-frame motion (4 consecutive changes) -> demotes to ring!
        present_frame();
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "re-promote on repeated pose");
        expect(skin.skin_cache_.persistent_buf != nullptr, "persistent VB active before sustained motion test");
        for (int step = 0; step < 5; ++step) {
            present_frame();
            b1.local_position.x += 1.0f;
            b1.mark_transform_changed();
            expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "moving frame skins");
        }
        expect(skin.skin_cache_.persistent_buf == nullptr,
               "sustained per-frame motion demotes persistent VB back to transient ring");

        // Re-promote, then test forget_mesh_in_sprites releases persistent VB immediately.
        present_frame();
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "re-promote for forget_mesh test");
        expect(skin.skin_cache_.persistent_buf != nullptr, "persistent VB active before forget_mesh");
        const int live_before_forget = dev.live_buffers;
        forget_mesh_in_sprites(mesh.get());
        expect(skin.skin_cache_.persistent_buf == nullptr, "forget_mesh_in_sprites releases persistent VB");
        expect_eq(dev.live_buffers, live_before_forget - 1, "live GPU buffer count drops on forget_mesh");

        // Re-promote, then advance > 16 frames without drawing `skin` -> idle eviction releases persistent VB!
        present_frame();
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "frame A warm");
        present_frame();
        expect(detail::skin_mesh_renderer_once(&skin, shift, stream, large), "frame B promote");
        expect(skin.skin_cache_.persistent_buf != nullptr, "persistent VB active before idle test");
        SkinnedMeshRenderer other_skin;
        other_skin.mesh_id = mesh->instance_id;
        other_skin.bone_ids = skin.bone_ids;
        for (int f = 0; f < 20; ++f) present_frame();
        // Trigger sync_context via another renderer.
        expect(detail::skin_mesh_renderer_once(&other_skin, shift, stream, large), "other skin triggers idle sweep");
        expect(skin.skin_cache_.persistent_buf == nullptr, "idle renderer evicted after >16 unseen frames");
        (void)dyn_before;
    }

    // Budget cap test: create enough large persistent renderers to exceed 4 MiB and verify LRU eviction bounds live VBs.
    {
        auto big_mesh = make_rigged_mesh(20000, false);  // 20000 * 24 = 480,000 B (< 512 KiB single cap)
        Transform b0, b1;
        b1.local_position = {1, 0, 0};
        constexpr int kCount = 12;  // 12 * 480 KiB = 5.76 MiB > 4 MiB cap
        std::vector<std::unique_ptr<SkinnedMeshRenderer>> skins;
        gfx::VertexStream stream{};
        std::unique_ptr<gfx::Buffer> large;
        for (int i = 0; i < kCount; ++i) {
            auto s = std::make_unique<SkinnedMeshRenderer>();
            s->mesh_id = big_mesh->instance_id;
            s->bone_ids = {b0.instance_id, b1.instance_id};
            // Warm on one frame, promote on the next frame so each gets a distinct last_used_frame.
            present_frame();
            expect(detail::skin_mesh_renderer_once(s.get(), Matrix4::identity(), stream, large), "budget warm");
            present_frame();
            expect(detail::skin_mesh_renderer_once(s.get(), Matrix4::identity(), stream, large), "budget promote");
            skins.push_back(std::move(s));
        }
        size_t total_held = 0;
        int persistent_count = 0;
        for (const auto& s : skins) {
            if (s->skin_cache_.persistent_buf) {
                ++persistent_count;
                total_held += s->skin_cache_.persistent_bytes;
            }
        }
        expect(total_held <= 4 * 1024 * 1024, "persistent skinned VB cache respects 4 MiB total budget");
        expect(persistent_count > 0 && persistent_count < kCount, "LRU evicted oldest entries to fit budget");
        expect(skins[0]->skin_cache_.persistent_buf == nullptr, "oldest renderer was evicted first");
        expect(skins.back()->skin_cache_.persistent_buf != nullptr, "newest renderer stayed resident");
    }

    // Clean up test device (rings + any remaining cache buffers).
    set_device_for_test(nullptr);
    expect_eq(dev.live_buffers, 0, "all GPU buffers released cleanly on teardown");
}

void test_parallel_scene_skins() {
    SpyDevice dev;
    dev.direct = true;
    set_device_for_test(&dev);
    shutdown_skin_workers();
    detail::set_parallel_skin_for_test(1);
    {
        GameObject go;
        Transform root, bones[4];
        Mesh compact, tangent, rigid, tiny;
        SkinnedMeshRenderer a, b, c, d;
        auto init = [&](SkinnedMeshRenderer& skin, Mesh& mesh, int n, bool tangents, bool single) {
            init_basic_mesh(mesh, n, true, tangents, std::vector<Matrix4>(4, Matrix4::identity()));
            std::vector<uint8_t> ids(n * 4);
            std::vector<float> weights(n * 4);
            for (int v = 0; v < n; ++v) {
                const int influences = single ? 1 : (v / 7) % 5;
                for (int k = 0; k < influences; ++k) {
                    ids[v * 4 + k] = uint8_t(single ? 2 : (k + v / 19) % 4);
                    weights[v * 4 + k] = float(k + 1);
                }
            }
            mesh.set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<uint8_t*>(weights.data()), n);
            mesh.set_channel(13, gfx::AttribFormat::UInt8, 4, ids.data(), n);
            skin.game_object = &go;
            skin.mesh_id = mesh.instance_id;
            for (auto& bone : bones) skin.bone_ids.push_back(bone.instance_id);
        };
        bones[0].local_position = {2, 1, 3};
        bones[2].local_scale = {0.5f, 2, 3};
        init(a, compact, 4099, false, false);
        init(b, tangent, 2053, true, false);
        init(c, rigid, 27, false, true);
        init(d, tiny, 513, false, false);
        detail::TransformWorldCache cache(false);
        unsigned pass = 0;
        auto preskin = [&](std::initializer_list<SkinnedMeshRenderer*> skins) {
            cache.begin_pass(true, ++pass);
            const uint32_t idx = cache.resolve_idx(&root);
            std::vector<detail::Drawable> list;
            for (auto* skin : skins) list.push_back({detail::Drawable::MeshR, false, skin, idx});
            detail::preskin_visible_skinned_meshes(list, cache);
        };
        auto read = [&](SkinnedMeshRenderer& skin) {
            gfx::VertexStream stream{};
            std::unique_ptr<gfx::Buffer> large;
            const int maps = dev.maps, writes = dev.write_buffer_calls;
            const uint32_t idx = cache.resolve_idx(&root);
            expect(detail::skin_mesh_renderer_once(&skin, Matrix4::identity(), stream, large, &cache, idx),
                   "pre-skinned stream can be drawn");
            expect(!large && maps == dev.maps && writes == dev.write_buffer_calls, "draw hits prepass cache");
            const auto* buf = static_cast<const TrackingBuffer*>(stream.buffer);
            const auto* first = buf->data.data() + stream.offset;
            return std::vector<uint8_t>(first, first + skin.active_mesh()->vertex_count() * stream.stride);
        };

        auto expect_workers = [](const char* message) {
            if (std::thread::hardware_concurrency() > 1) expect(detail::skin_worker_count_for_test() > 0, message);
        };
        auto check_serial = [&](SkinnedMeshRenderer& skin) {
            std::vector<uint8_t> expected;
            uint32_t stride = 0;
            expect(skin_vertices_packed(*skin.active_mesh(), skin.skin_cache_.poses, expected, stride),
                   "serial reference for cached pose");
            expect(read(skin) == expected, "prepass matches serial bytes");
        };

        preskin({&d, &c});
        expect(!c.skin_cache_.has_poses && d.skin_cache_.has_poses, "exclude rigid, skin tiny mesh");
        expect_eq(detail::skin_worker_count_for_test(), size_t(0), "513 vertices avoid waking workers");
        detail::set_parallel_skin_for_test(0);
        preskin({&a, &b});
        const auto ref_a = read(a), ref_b = read(b);
        expect_eq(detail::skin_worker_count_for_test(), size_t(0), "disabled dispatch stays serial");
        expect_eq(ref_a.size(), size_t(4099 * 24), "compact stream size");
        expect_eq(ref_b.size(), size_t(2053 * 40), "tangent stream size");
        a.release_skin_cache();
        b.release_skin_cache();
        detail::set_parallel_skin_for_test(1);
        const int before = dev.maps;
        preskin({&a, &c, &b, &a});
        expect_eq(detail::skin_chunk_count_for_test(), size_t(14), "two meshes, duplicate excluded");
        expect(dev.maps == before + 1 && dev.unmaps == dev.maps && dev.write_buffer_calls == 0,
               "one direct reservation, no second copy");
        expect(read(a) == ref_a && read(b) == ref_b, "parallel mixed streams bit-identical to serial");
        expect_workers("large batch starts workers");
        detail::set_parallel_skin_for_test(0);
        expect_eq(detail::skin_worker_count_for_test(), size_t(0), "disabled skinning ignores live shared workers");
        detail::set_parallel_skin_for_test(1);
        preskin({&a, &b});
        expect_eq(dev.maps, before + 1, "same-epoch cache hits skip work");
        a.release_skin_cache();
        preskin({&a});
        expect_eq(detail::skin_chunk_count_for_test(), size_t(9), "one large mesh split at 512 vertices");
        expect(read(a) == ref_a, "single mesh chunk parity");

        {
            Mesh empty, one_chunk, two_chunks, fallback;
            SkinnedMeshRenderer zero, one, two, missing;
            init(zero, empty, 0, false, false);
            init(one, one_chunk, 512, false, false);
            init(two, two_chunks, 1024, false, false);
            init(missing, fallback, 513, true, false);
            missing.bone_ids[2] = 0;  // A referenced missing joint forces the serial fallback.
            shutdown_skin_workers();
            const int maps = dev.maps;
            preskin({&zero});
            gfx::VertexStream stream{};
            std::unique_ptr<gfx::Buffer> large;
            expect(empty.vertex_count() == 0 && empty.submesh_count() == 1 && !zero.skin_cache_.has_poses &&
                       !detail::skin_mesh_renderer_once(&zero, Matrix4::identity(), stream, large) && dev.maps == maps,
                   "zero vertices skip the prepass and draw without a reservation");
            preskin({&one});
            expect_eq(detail::skin_chunk_count_for_test(), size_t(1), "512 vertices form exactly one chunk");
            expect_eq(detail::skin_worker_count_for_test(), size_t(0), "one chunk stays serial");
            check_serial(one);
            preskin({&two});
            expect_eq(detail::skin_chunk_count_for_test(), size_t(2), "1024 vertices form exactly two chunks");
            expect_workers("1024 vertices start workers");
            check_serial(two);

            two.release_skin_cache();
            shutdown_skin_workers();
            const int mixed_maps = dev.maps;
            preskin({&missing, &two});
            const auto& first = missing.skin_cache_.stream;
            const auto& second = two.skin_cache_.stream;
            constexpr size_t fallback_bytes = (513 * sizeof(SkinnedVertex) + 15) & ~size_t(15);
            expect(dev.maps == mixed_maps + 1 && dev.unmaps == dev.maps && first.buffer &&
                       first.buffer == second.buffer && second.offset == first.offset + fallback_bytes &&
                       dev.mapped_bytes == fallback_bytes + 1024 * sizeof(SkinnedPosNormal),
                   "fallback and packed outputs share one aligned reservation");
            expect_eq(detail::skin_chunk_count_for_test(), size_t(2), "only packed vertices enter the queue");
            expect_workers("fallback neighbor permits parallel dispatch");
            check_serial(missing);
            check_serial(two);
        }

        present_frame();
        preskin({&a, &b});
        expect(a.skin_cache_.persistent_buf && b.skin_cache_.persistent_buf, "repeat pose promotes both streams");
        expect(read(a) == ref_a && read(b) == ref_b, "persistent streams preserve bytes");
        present_frame();
        const int old_writes = dev.write_buffer_calls;
        preskin({&a, &b});
        expect_eq(dev.write_buffer_calls, old_writes, "persistent hits skip uploads");
        for (int f = 1; f <= 80; ++f) {
            present_frame();
            bones[1].local_position.x = float(f) * 0.5f;
            bones[1].mark_transform_changed();
            if (f == 10) dev.direct = false;
            if (f == 20) dev.direct = true;
            if (f == 40) {
                shutdown_skin_workers();
                shutdown_skin_workers();
                expect_eq(detail::skin_worker_count_for_test(), size_t(0), "idempotent shutdown");
            }
            preskin({&a, &b, &a});
            expect(bool(a.skin_cache_.persistent_buf) == (f < 4), "four changing frames demote");
            if (f == 40) expect_workers("lazy worker restart");
            for (auto* skin : {&a, &b}) check_serial(*skin);
        }

        const auto expected = read(b);
        const auto ep = transient_ring_epoch(gfx::BufferKind::Vertex);
        gfx::Buffer* buf = nullptr;
        uint32_t off = 0;
        const size_t capacity = a.skin_cache_.stream.buffer->size;
        expect(!reserve_transient_bytes(gfx::BufferKind::Vertex, capacity, false, buf, off),
               "no-rollover reservation refuses full ring");
        expect_eq(transient_ring_epoch(gfx::BufferKind::Vertex), ep, "refusal preserves existing slices");
        expect(reserve_transient_bytes(gfx::BufferKind::Vertex, capacity, true, buf, off), "force mid-pass rollover");
        expect(transient_ring_epoch(gfx::BufferKind::Vertex) != ep, "ring epoch changed");
        gfx::VertexStream recovered{};
        std::unique_ptr<gfx::Buffer> large;
        expect(detail::skin_mesh_renderer_once(&b, Matrix4::identity(), recovered, large),
               "draw recovers invalidated stream");
        expect(!b.skin_cache_.persistent_buf && recovered.buffer == b.skin_cache_.stream.buffer,
               "same-frame rollover recovery stays transient");
        expect(read(b) == expected, "rollover recovery restores exact bytes");

        // Leave room for the smaller sibling only, while the recovered stream is still live.
        const auto recovered_epoch = transient_ring_epoch(gfx::BufferKind::Vertex);
        const size_t used = recovered.offset + dev.mapped_bytes;
        const size_t remaining = (tiny.vertex_count() * sizeof(SkinnedPosNormal) + 15) & ~size_t(15);
        expect(reserve_transient_bytes(gfx::BufferKind::Vertex, capacity - used - remaining, false, buf, off),
               "fill ring up to the final small slice");
        a.release_skin_cache();
        d.release_skin_cache();
        preskin({&a, &d});
        expect(!a.skin_cache_.has_poses && d.skin_cache_.stream.buffer == recovered.buffer,
               "prepass skips only the mesh that cannot fit");
        expect_eq(transient_ring_epoch(gfx::BufferKind::Vertex), recovered_epoch, "partial batch preserves live slices");
        check_serial(d);
        expect(read(b) == expected, "partial batch preserves the recovered stream");
        expect(detail::skin_mesh_renderer_once(&a, Matrix4::identity(), recovered, large) && !large,
               "draw starts new ring after prepass refusal");

        // Stage one promotion next to one direct write in the same batch.
        present_frame();
        b.release_skin_cache();
        preskin({&a, &b});
        expect(a.skin_cache_.persistent_buf && b.skin_cache_.stream.buffer,
               "promotion and transient work coexist");
        expect(read(b) == expected, "staged neighbor does not corrupt direct output");

        // Each mesh fits the packed cache, but together they evict the first while its
        // chunks are queued. Exercise this separately from the ring capacity limit.
        Mesh heavy[2];
        SkinnedMeshRenderer rigs[2];
        SkinBonePoses poses[2];
        std::vector<uint8_t> reference[2], result[2];
        detail::SkinJob jobs[2]{};
        for (int i = 0; i < 2; ++i) {
            init(rigs[i], heavy[i], 70001, true, false);
            expect(compute_skin_bone_poses(heavy[i], rigs[i], Matrix4::identity(), poses[i]),
                   "prepare eviction stress pose");
            uint32_t stride = 0;
            expect(skin_vertices_packed(heavy[i], poses[i], reference[i], stride), "serial eviction reference");
            result[i].resize(reference[i].size());
            jobs[i] = {&heavy[i], &poses[i], result[i].data()};
        }
        detail::skin_vertex_batch(jobs, 2, true);
        expect_eq(detail::skin_chunk_count_for_test(), size_t(274), "both large jobs use packed chunks");
        expect(jobs[0].success && jobs[1].success && result[0] == reference[0] && result[1] == reference[1],
               "queued packed inputs survive cache eviction");

        Mesh oversized;
        SkinnedMeshRenderer huge;
        // Few bone runs keep this oversized output within the packed input cache.
        const int n = int(capacity / sizeof(SkinnedVertex) + 1);
        init(huge, oversized, n, true, true);
        std::vector<uint8_t> ids(n, 2);
        ids.front() = 0;
        oversized.set_channel(13, gfx::AttribFormat::UInt8, 1, ids.data(), n);
        a.release_skin_cache();
        b.release_skin_cache();
        shutdown_skin_workers();
        const int sibling_maps = dev.maps;
        preskin({&a, &huge, &b});
        expect(!huge.skin_cache_.has_poses && dev.maps == sibling_maps + 1 &&
                   a.skin_cache_.stream.buffer && b.skin_cache_.stream.buffer == a.skin_cache_.stream.buffer,
               "oversized mesh defers while both siblings share a reservation");
        expect_eq(detail::skin_chunk_count_for_test(), size_t(14), "both siblings contribute packed chunks");
        expect_workers("oversized neighbor permits parallel dispatch");
        check_serial(a);
        check_serial(b);
        shutdown_skin_workers();
        expect(detail::skin_mesh_renderer_once(&huge, Matrix4::identity(), recovered, large) &&
                   large && recovered.buffer == large.get() && !huge.skin_cache_.stream.buffer,
               "oversized stream retains draw-owned buffer lifetime");
        expect_workers("oversized draw can use workers");

        present_frame();
        shutdown_skin_workers();
        large.reset();
        expect(detail::skin_mesh_renderer_once(&a, Matrix4::identity(), recovered, large) &&
                   a.skin_cache_.persistent_buf, "individual draw promotes a repeated pose");
        expect_workers("staged promotion can use workers");
        check_serial(a);
        present_frame();
        shutdown_skin_workers();
        bones[1].local_position.x += 1.0f;
        bones[1].mark_transform_changed();
        expect(detail::skin_mesh_renderer_once(&a, Matrix4::identity(), recovered, large) &&
                   recovered.buffer == a.skin_cache_.persistent_buf.get(), "individual draw updates the persistent buffer");
        expect_workers("staged update can use workers");
        check_serial(a);
    }
    shutdown_skin_workers();
    detail::set_parallel_skin_for_test(-1);
    set_device_for_test(nullptr);
    expect_eq(dev.live_buffers, 0, "parallel test releases GPU buffers");
}

void test_packed_skin_stream_parity() {
    enum class RigMode { Orthonormal, UniformOrtho, General };
    auto run_packed_case = [](const char* label, RigMode mode, int dim, gfx::AttribFormat idx_fmt,
                              bool with_weights, bool with_tangents) {
        std::vector<Matrix4> binds(5);
        std::vector<Transform> bones(5);
        if (mode == RigMode::Orthonormal) {
            binds[0] = Matrix4::trs({0.5f, -0.2f, 0.1f}, quat_axis_angle({1, 0, 0}, 0.25f), {1, 1, 1});
            binds[1] = Matrix4::trs({-0.3f, 0.7f, -0.4f}, quat_axis_angle({0, 1, 0}, -0.6f), {1, 1, 1});
            binds[2] = Matrix4::trs({0.1f, 0.2f, 0.9f}, quat_axis_angle({0, 0, 1}, 0.85f), {1, 1, 1});
            binds[3] = Matrix4::trs({-0.8f, -0.5f, 0.3f}, quat_axis_angle({1, 1, 0}, 0.4f), {1, 1, 1});
            binds[4] = Matrix4::trs({0.4f, 0.6f, -0.7f}, quat_axis_angle({0, 1, 1}, -0.5f), {1, 1, 1});
            bones[0].local_position = {1.2f, 2.3f, -0.5f};
            bones[0].local_rotation = quat_axis_angle({0, 1, 0}, 0.55f);
            bones[1].local_position = {-2.1f, 0.8f, 1.4f};
            bones[1].local_rotation = quat_axis_angle({1, 0, 1}, -0.75f);
            bones[1].local_scale = {-1.0f, 1.0f, 1.0f};  // reflection with unit scale
            bones[2].local_position = {0.2f, -3.0f, 1.5f};
            bones[2].local_rotation = quat_axis_angle({0, 0, 1}, 1.25f);
            bones[3].local_position = {3.1f, -0.4f, -1.2f};
            bones[3].local_rotation = quat_axis_angle({1, 1, 1}, -0.35f);
            bones[4].local_position = {-1.5f, 2.0f, 2.5f};
            bones[4].local_rotation = quat_axis_angle({1, 0, 0}, 0.9f);
        } else if (mode == RigMode::UniformOrtho) {
            binds[0] = Matrix4::trs({0.5f, -0.2f, 0.1f}, quat_axis_angle({1, 0, 0}, 0.2f), {1, 1, 1});
            binds[1] = Matrix4::trs({-0.3f, 0.7f, -0.4f}, quat_axis_angle({0, 1, 0}, -0.6f), {1, 1, 1});
            binds[2] = Matrix4::trs({0.1f, 0.2f, 0.9f}, quat_axis_angle({0, 0, 1}, 0.9f), {1, 1, 1});
            binds[3] = Matrix4::trs({-0.8f, -0.5f, 0.3f}, quat_axis_angle({1, 1, 0}, 0.4f), {1, 1, 1});
            binds[4] = Matrix4::trs({0.4f, 0.6f, -0.7f}, quat_axis_angle({0, 1, 1}, -0.5f), {1, 1, 1});
            for (int i = 0; i < 5; ++i) bones[i].local_scale = {2.4f, 2.4f, 2.4f};
            bones[2].local_scale = {-2.4f, 2.4f, 2.4f};  // reflected uniform scale
            bones[0].local_position = {1, 2, 3};
            bones[0].local_rotation = quat_axis_angle({0, 1, 0}, 0.5f);
            bones[1].local_position = {-2, 1, 0.5f};
            bones[1].local_rotation = quat_axis_angle({1, 0, 1}, -0.8f);
            bones[2].local_position = {0.2f, -3, 1.5f};
            bones[2].local_rotation = quat_axis_angle({0, 0, 1}, 1.3f);
            bones[3].local_position = {3, 0, -1};
            bones[3].local_rotation = quat_axis_angle({1, 1, 1}, -0.3f);
            bones[4].local_position = {-1, -2, 2};
            bones[4].local_rotation = quat_axis_angle({0, 1, 1}, 0.7f);
        } else {
            binds[0] = Matrix4::trs({0.2f, 0.1f, -0.3f}, quat_axis_angle({1, 0, 0}, 0.3f), {1.0f, 2.0f, 0.5f});
            binds[1] = Matrix4::trs({-0.5f, 0.4f, 0.2f}, quat_axis_angle({0, 1, 0}, 0.7f), {0.7f, 1.3f, 2.1f});
            binds[2] = Matrix4::trs({0.3f, -0.6f, 0.5f}, quat_axis_angle({0, 0, 1}, -0.5f), {2.0f, 0.5f, 1.5f});
            binds[3] = Matrix4::trs({-0.1f, 0.8f, -0.7f}, quat_axis_angle({1, 0, 1}, 1.0f), {1.1f, 0.8f, 0.9f});
            binds[4] = Matrix4::trs({0.6f, -0.2f, 0.4f}, quat_axis_angle({0, 1, 1}, -0.8f), {0.9f, 1.7f, 0.6f});
            bones[0].local_position = {2, -1, 4};
            bones[0].local_rotation = quat_axis_angle({0, 1, 1}, 0.9f);
            bones[0].local_scale = {1.5f, 0.6f, 2.2f};
            bones[1].local_position = {-1, 3, -2};
            bones[1].local_rotation = quat_axis_angle({1, 0, 0}, -1.1f);
            bones[1].local_scale = {0.8f, 1.9f, 0.7f};
            bones[2].local_position = {0.5f, 0.5f, 2.5f};
            bones[2].local_rotation = quat_axis_angle({0, 0, 1}, 0.4f);
            bones[2].local_scale = {1.2f, 1.2f, 1.2f};
            bones[3].local_position = {-3, -2, 1};
            bones[3].local_rotation = quat_axis_angle({0, 1, 0}, -0.2f);
            bones[3].local_scale = {0.5f, 2.5f, 1.0f};
            bones[4].local_position = {1.5f, 1.5f, -3};
            bones[4].local_rotation = quat_axis_angle({1, 1, 0}, 0.6f);
            bones[4].local_scale = {1.8f, 0.9f, 1.1f};
        }

        constexpr size_t kVerts = 28;
        Mesh mesh;
        init_basic_mesh(mesh, kVerts, true, with_tangents, binds);
        // Inject non-unit source normals AND degenerate zero normals across buckets to verify pack-time normalization.
        std::vector<Vector3> nrm(kVerts);
        std::vector<Vector4> tan(kVerts);
        for (size_t v = 0; v < kVerts; ++v) {
            const float f = float(v) * 0.41f + 0.3f;
            nrm[v] = ref_unit({std::cos(f), std::sin(f * 0.7f), 0.5f});
            tan[v] = {nrm[v].z, 0.25f * std::sin(f), -nrm[v].x, (v & 1) ? -1.0f : 1.0f};
        }
        nrm[1] = {3.0f, 4.0f, 0.0f};         // non-unit normal on 1-bone vertex
        nrm[2] = {0.0f, 0.0f, 0.0f};         // zero normal on 1-bone vertex
        nrm[7] = {0.02f, -0.01f, 0.05f};     // tiny non-unit normal on 2-bone vertex
        nrm[8] = {0.0f, 0.0f, 0.0f};         // zero normal on 2-bone vertex
        nrm[14] = {0.0f, 0.0f, 0.0f};        // zero normal on 3-bone / 2-bone vertex
        nrm[21] = {5.0f, -2.0f, 1.0f};       // non-unit normal on 4-bone / 2-bone vertex
        nrm[26] = {2.0f, 0.0f, 0.0f};        // non-unit normal on 0-bone fallback (must stay raw!)
        mesh.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), int(kVerts));
        if (with_tangents) {
            tan[1] = {0.0f, 3.0f, 4.0f, 1.0f};     // non-unit tangent on 1-bone vertex
            tan[2] = {0.0f, 0.0f, 0.0f, -1.0f};    // zero tangent on 1-bone vertex
            tan[7] = {0.03f, -0.04f, 0.0f, 1.0f};  // tiny non-unit tangent on 2-bone vertex
            tan[8] = {0.0f, 0.0f, 0.0f, 1.0f};     // zero tangent on 2-bone vertex
            tan[14] = {0.0f, 0.0f, 0.0f, -1.0f};   // zero tangent on 3-bone vertex
            tan[21] = {6.0f, 0.0f, -8.0f, 1.0f};   // non-unit tangent on 4-bone vertex
            tan[26] = {3.0f, 0.0f, 0.0f, -1.0f};   // non-unit tangent on 0-bone fallback (must stay raw!)
            mesh.set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tan.data()),
                             int(kVerts));
        }

        std::vector<float> wt(kVerts * size_t(dim), 0.0f);
        std::vector<uint32_t> idx32(kVerts * size_t(dim), 0u);
        auto set_v = [&](size_t v, std::initializer_list<uint32_t> bi, std::initializer_list<float> bw) {
            size_t j = 0;
            for (uint32_t id : bi)
                if (j < size_t(dim)) idx32[v * size_t(dim) + j++] = id;
            j = 0;
            for (float w : bw)
                if (j < size_t(dim)) wt[v * size_t(dim) + j++] = w;
        };
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        if (dim == 2) {
            for (size_t v = 0; v < 6; ++v) set_v(v, {uint32_t(v % 3), 4}, {1.0f, 0.0f});
            for (size_t v = 6; v < 12; ++v) set_v(v, {1, 2}, {0.15f * float(v - 5), 1.0f - 0.15f * float(v - 5)});
            for (size_t v = 12; v < 18; ++v) set_v(v, {2, 1}, {0.3f, 0.5f});  // reversed pair + unnormalized
            set_v(18, {3, 3}, {0.4f, 0.6f});                                 // duplicate bone -> merges to 1-bone!
            set_v(19, {0, 4}, {-0.5f, 0.8f});                                // negative weight filtered
            set_v(20, {1, 3}, {qnan, 0.9f});                                 // NaN weight filtered
            set_v(21, {2, 0}, {inf, 0.5f});                                  // +Inf weight filtered
            set_v(22, {99, 1}, {0.5f, 0.5f});                                // OOB bone filtered
            set_v(23, {4, 0}, {0.25f, 0.75f});
            set_v(24, {4, 0}, {0.6f, 0.4f});
            set_v(25, {3, 2}, {0.0f, 0.7f});
            set_v(26, {99, 0}, {0.5f, 0.0f});                                // 0-bone fallback
            set_v(27, {0, 1}, {0.0f, 0.0f});                                 // 0-bone fallback
        } else {
            // 1-bone vertices (including duplicate bone merge)
            for (size_t v = 0; v < 5; ++v) set_v(v, {uint32_t(v % 4), 1, 2, 3}, {1.0f, 0.0f, 0.0f, 0.0f});
            set_v(5, {2, 2, 0, 1}, {0.3f, 0.7f, 0.0f, 0.0f});                // duplicate -> 1-bone
            // 2-bone vertices (5+ in same pair run for 4-wide batch + remainder)
            for (size_t v = 6; v < 12; ++v) {
                const float w1 = 0.12f * float(v - 5);
                set_v(v, {3, 1, 0, 0}, {1.0f - w1, w1, 0.0f, 0.0f});         // reversed (3,1) -> sorted (1,3)
            }
            // 3-bone vertices (6 verts -> exercises 4-wide batch + 2 remainder)
            for (size_t v = 12; v < 18; ++v) {
                set_v(v, {0, 2, 4, 1}, {0.5f, 0.3f, 0.2f + 0.05f * float(v - 12), 0.0f});
            }
            // 4-bone vertices (6 verts -> exercises 4-wide batch + 2 remainder)
            for (size_t v = 18; v < 24; ++v) {
                set_v(v, {4, 1, 3, 0}, {0.1f, 0.25f, 0.35f, 0.3f + 0.1f * float(v - 18)});
            }
            set_v(24, {0, 1, 2, 3}, {-0.2f, qnan, 0.6f, inf});               // filtered to 1-bone (bone 2)
            set_v(25, {99, 1, 2, 99}, {0.4f, 0.3f, 0.3f, 0.2f});             // OOB filtered -> 2-bone (1,2)
            set_v(26, {99, 0, 1, 2}, {0.5f, 0.0f, -1.0f, qnan});             // 0-bone fallback (keeps raw nrm!)
            set_v(27, {1, 2, 3, 4}, {0.0f, 0.0f, 0.0f, 0.0f});               // 0-bone fallback
        }

        if (with_weights) {
            mesh.set_channel(12, gfx::AttribFormat::Float32, dim, reinterpret_cast<const uint8_t*>(wt.data()),
                             int(kVerts));
        }
        if (idx_fmt == gfx::AttribFormat::UInt32) {
            mesh.set_channel(13, idx_fmt, dim, reinterpret_cast<const uint8_t*>(idx32.data()), int(kVerts));
        } else if (idx_fmt == gfx::AttribFormat::UInt16) {
            std::vector<uint16_t> idx16(idx32.begin(), idx32.end());
            mesh.set_channel(13, idx_fmt, dim, reinterpret_cast<const uint8_t*>(idx16.data()), int(kVerts));
        } else if (idx_fmt == gfx::AttribFormat::UInt8) {
            std::vector<uint8_t> idx8(idx32.begin(), idx32.end());
            mesh.set_channel(13, idx_fmt, dim, idx8.data(), int(kVerts));
        } else {
            std::vector<float> idxf(idx32.size());
            for (size_t i = 0; i < idx32.size(); ++i) idxf[i] = float(idx32[i]);
            mesh.set_channel(13, gfx::AttribFormat::Float32, dim, reinterpret_cast<const uint8_t*>(idxf.data()),
                             int(kVerts));
        }

        SkinnedMeshRenderer skin;
        skin.mesh_id = mesh.instance_id;
        // All 5 bones valid so PackedSkin fast path runs directly.
        skin.bone_ids = {bones[0].instance_id, bones[1].instance_id, bones[2].instance_id, bones[3].instance_id,
                         bones[4].instance_id};
        const Matrix4 world = Matrix4::trs({1.5f, -2.0f, 0.5f}, quat_axis_angle({0, 1, 0}, -0.35f), {1, 1, 1});

        const std::vector<SkinnedVertex> ref = reference_skin(mesh, skin, world);
        std::vector<SkinnedVertex> got;
        expect(skin_vertices(mesh, skin, world, got), label);
        expect_eq(got.size(), ref.size(), "packed skin vertex count matches reference");

        SkinBonePoses poses;
        expect(compute_skin_bone_poses(mesh, skin, world, poses), "packed skin compute_skin_bone_poses");
        std::vector<uint8_t> packed;
        uint32_t stride = 0;
        expect(skin_vertices_packed(mesh, poses, packed, stride), "packed skin_vertices_packed");
        expect_eq(stride, uint32_t(with_tangents ? sizeof(SkinnedVertex) : sizeof(SkinnedPosNormal)),
                  "packed stride is 24B without tangents and 40B with tangents");

        for (size_t v = 0; v < kVerts; ++v) {
            expect(near_v3(got[v].position, ref[v].position, 1e-4f), label);
            expect(near_v3(got[v].normal, ref[v].normal, 1e-4f), label);
            if (with_tangents) {
                expect(near_v4(got[v].tangent, ref[v].tangent, 1e-4f), label);
                const auto* pv = reinterpret_cast<const SkinnedVertex*>(packed.data()) + v;
                expect(std::memcmp(pv, &got[v], sizeof(SkinnedVertex)) == 0,
                       "packed SkinnedVertex matches skin_vertices bit-for-bit");
            } else {
                const auto* pn = reinterpret_cast<const SkinnedPosNormal*>(packed.data()) + v;
                expect(std::memcmp(&pn->position, &got[v].position, sizeof(Vector3)) == 0 &&
                           std::memcmp(&pn->normal, &got[v].normal, sizeof(Vector3)) == 0,
                       "packed SkinnedPosNormal matches skin_vertices bit-for-bit");
            }
        }
    };

    run_packed_case("packed orthonormal dim2 u32", RigMode::Orthonormal, 2, gfx::AttribFormat::UInt32, true, false);
    run_packed_case("packed uniform-ortho dim2 u16", RigMode::UniformOrtho, 2, gfx::AttribFormat::UInt16, true, false);
    run_packed_case("packed general dim2 u32", RigMode::General, 2, gfx::AttribFormat::UInt32, true, false);
    run_packed_case("packed orthonormal dim4 u32", RigMode::Orthonormal, 4, gfx::AttribFormat::UInt32, true, false);
    run_packed_case("packed uniform-ortho dim4 u16", RigMode::UniformOrtho, 4, gfx::AttribFormat::UInt16, true, false);
    run_packed_case("packed general dim4 u8", RigMode::General, 4, gfx::AttribFormat::UInt8, true, false);
    run_packed_case("packed orthonormal dim4 float-idx", RigMode::Orthonormal, 4, gfx::AttribFormat::Float32, true,
                    false);
    run_packed_case("packed orthonormal no-weights", RigMode::Orthonormal, 2, gfx::AttribFormat::UInt16, false, false);
    // Tangent-bearing PackedSkin stream (40-byte SkinnedVertex) across all rig modes and bone-count buckets.
    run_packed_case("packed+tan orthonormal dim2 u32", RigMode::Orthonormal, 2, gfx::AttribFormat::UInt32, true, true);
    run_packed_case("packed+tan uniform-ortho dim4 u16", RigMode::UniformOrtho, 4, gfx::AttribFormat::UInt16, true,
                    true);
    run_packed_case("packed+tan general dim4 u8", RigMode::General, 4, gfx::AttribFormat::UInt8, true, true);
    run_packed_case("packed+tan orthonormal dim4 u32", RigMode::Orthonormal, 4, gfx::AttribFormat::UInt32, true, true);
    run_packed_case("packed+tan orthonormal no-weights", RigMode::Orthonormal, 2, gfx::AttribFormat::UInt16, false,
                    true);

    // Verify Mesh::revision() invalidates PackedSkinCache on channel/bind_poses edits, and
    // BoneResolveCache re-resolves cleanly when skin.bone_ids changes.
    {
        std::vector<Matrix4> binds = {Matrix4::identity(), Matrix4::trs({1, 0, 0}, {0, 0, 0, 1}, {1, 1, 1})};
        Mesh mesh;
        init_basic_mesh(mesh, 4, true, false, binds);
        const uint32_t idx[8] = {0, 1, 0, 1, 1, 0, 0, 1};
        const float wt[8] = {1, 0, 0.5f, 0.5f, 1, 0, 0.25f, 0.75f};
        mesh.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt), 4);
        mesh.set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(idx), 4);

        Transform b0, b1, b2;
        b0.local_position = {1, 0, 0};
        b1.local_position = {0, 2, 0};
        b2.local_position = {0, 0, -5};
        SkinnedMeshRenderer skin;
        skin.mesh_id = mesh.instance_id;
        skin.bone_ids = {b0.instance_id, b1.instance_id};
        const Matrix4 world = Matrix4::identity();

        // Warm PackedSkinCache + BoneResolveCache.
        std::vector<SkinnedVertex> got;
        expect(skin_vertices(mesh, skin, world, got), "initial packed skin");
        const Vector3 v0_before = got[0].position;

        // Mutate vertex 0 position -> revision bumps -> PackedSkinCache must rebuild!
        const Vector3 new_pos[4] = {{10, 20, 30}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(new_pos), 4);
        const std::vector<SkinnedVertex> ref_after_pos = reference_skin(mesh, skin, world);
        expect(skin_vertices(mesh, skin, world, got), "skin after pos edit");
        expect(!near_v3(got[0].position, v0_before, 1e-2f), "pos edit invalidated PackedSkinCache");
        for (size_t v = 0; v < 4; ++v) {
            expect(near_v3(got[v].position, ref_after_pos[v].position, 1e-4f), "pos edit matches reference");
        }

        // Mutate skin.bone_ids[1] -> b2 (and then 0 = null) -> BoneResolveCache must re-resolve!
        skin.bone_ids[1] = b2.instance_id;
        const std::vector<SkinnedVertex> ref_b2 = reference_skin(mesh, skin, world);
        expect(skin_vertices(mesh, skin, world, got), "skin after bone_ids swap");
        for (size_t v = 0; v < 4; ++v) {
            expect(near_v3(got[v].position, ref_b2[v].position, 1e-4f), "bone_ids swap matches reference");
        }

        skin.bone_ids[1] = 0;
        const std::vector<SkinnedVertex> ref_null = reference_skin(mesh, skin, world);
        expect(skin_vertices(mesh, skin, world, got), "skin after bone_ids nulled");
        for (size_t v = 0; v < 4; ++v) {
            expect(near_v3(got[v].position, ref_null[v].position, 1e-4f), "bone_ids null matches reference");
        }
    }
}

void test_pose_epsilon_tolerance() {
    // 1. Direct SkinBonePoses::matches(other, eps) checks.
    {
        SkinBonePoses a, b;
        a.poses = {Matrix4::identity(), Matrix4::trs({1, 2, 3}, {0, 0, 0, 1}, {1, 1, 1})};
        a.valid = {1, 1};
        b = a;
        expect(a.matches(b, 0.0f), "exact match with eps=0");
        b.poses[0].m[1] = -0.0f;
        expect(a.matches(b), "exact dense match ignores the sign of zero");
        b.poses[1].m[12] += 1e-5f;
        expect(!a.matches(b, 0.0f), "1e-5 drift fails exact comparison (eps=0)");
        expect(a.matches(b, 0.002f), "1e-5 drift hits with eps=0.002");
        b.poses[1].m[12] = a.poses[1].m[12] + 0.0019f;
        expect(a.matches(b, 0.002f), "0.0019 drift hits with eps=0.002");
        b.poses[1].m[12] = a.poses[1].m[12] + 0.0021f;
        expect(!a.matches(b, 0.002f), "0.0021 drift misses with eps=0.002");
        b.poses[1].m[12] = std::numeric_limits<float>::quiet_NaN();
        expect(!a.matches(b, 0.002f), "NaN rejects match with eps>0");
        b = a;
        b.valid[1] = 0;
        expect(!a.matches(b, 0.002f), "valid mask mismatch rejects with eps>0");
        a.valid[1] = 0;
        b.poses[1].m[12] = 999.0f;
        expect(a.matches(b, 0.002f), "invalid bone pose ignored with eps>0");
        a.sparse = b.sparse = true;
        b.poses[0].m[1] = -0.0f;
        expect(a.matches(b), "exact sparse match ignores unused slots and the sign of zero");
        b.poses[0].m[1] = 1e-7f;
        expect(!a.matches(b), "exact sparse match rejects nonzero drift");
    }

    // 2. End-to-end SkinnedVBCache behavior with eps=0 vs eps=0.002 (promotion, hits, cumulative drift).
    SpyDevice dev;
    set_device_for_test(&dev);

    auto mesh = std::make_unique<Mesh>();
    std::vector<Matrix4> binds = {Matrix4::identity(), Matrix4::trs({1, 0, 0}, {0, 0, 0, 1}, {1, 1, 1})};
    init_basic_mesh(*mesh, 16, true, false, binds);
    std::vector<uint32_t> idx(16 * 2);
    std::vector<float> wt(16 * 2);
    for (size_t v = 0; v < 16; ++v) {
        idx[v * 2 + 0] = 0;
        idx[v * 2 + 1] = 1;
        wt[v * 2 + 0] = 0.5f;
        wt[v * 2 + 1] = 0.5f;
    }
    mesh->set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt.data()), 16);
    mesh->set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(idx.data()), 16);

    GameObject owner;
    Transform root, b0, b1;
    owner.add_component(&root);
    b0.set_parent(&root, false);
    b1.set_parent(&root, false);
    b1.local_position = {2.0f, 0.0f, 0.0f};
    SkinnedMeshRenderer skin;
    skin.game_object = &owner;
    skin.mesh_id = mesh->instance_id;
    skin.bone_ids = {b0.instance_id, b1.instance_id};
    const Matrix4 world = Matrix4::identity();
    gfx::VertexStream stream{};
    std::unique_ptr<gfx::Buffer> large;

    // Default eps=0.0f: 0.0005f slow-mo nudge misses every frame and does NOT promote.
    set_skin_pose_epsilon_for_test(0.0f);
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0 frame 0");
    present_frame();
    b1.local_position.x += 0.0005f;
    b1.mark_transform_changed();
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0 frame 1");
    expect(skin.skin_cache_.persistent_buf == nullptr, "eps=0 does not promote on 0.0005f drift");

    // The identity root's inverse can give the world path signed zeros absent from the local pose.
    const auto& c = skin.skin_cache_;
    expect(!c.poses.sparse && !c.world_stamp.local_plan, "dense rig starts on the world path");
    detail::TransformWorldCache cache(false);
    present_frame();
    cache.begin_pass(true, 1);
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large, &cache, cache.resolve_idx(&root)),
           "dense rig switches to local poses");
    const auto* persistent = c.persistent_buf.get();
    expect(!c.poses.sparse && c.world_stamp.local_plan && persistent, "dense world-to-local hit promotes the stream");
    const int writes = dev.write_buffer_calls;
    present_frame();
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "dense rig returns to world poses");
    expect(!c.world_stamp.local_plan && stream.buffer == persistent && !c.consecutive_changes,
           "dense local-to-world hit preserves the persistent stream");
    expect_eq(dev.write_buffer_calls, writes, "dense fallback needs no upload");

    // Opt-in eps=0.002f: slow-mo nudges promote cleanly, hit while cumulative drift <= eps,
    // and update in-place via write_buffer(0) once cumulative drift > eps (never freezing!).
    skin.release_skin_cache();
    set_skin_pose_epsilon_for_test(0.002f);

    present_frame();
    b1.local_position = {2.0f, 0.0f, 0.0f};
    b1.mark_transform_changed();
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0.002 frame 0 warm");
    expect(skin.skin_cache_.persistent_buf == nullptr, "frame 0 stays on ring before repeat");

    // A lost slice must be rebuilt with the current pose even for a sub-epsilon change.
    gfx::Buffer* buf = nullptr;
    uint32_t offset = 0;
    expect(reserve_transient_bytes(gfx::BufferKind::Vertex, stream.buffer->size, true, buf, offset),
           "roll over the warm stream");
    b1.local_position.x -= 0.0005f;
    b1.mark_transform_changed();
    SkinBonePoses rebuilt;
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large) && !skin.skin_cache_.persistent_buf &&
               compute_skin_bone_poses(*mesh, skin, world, rebuilt) && skin.skin_cache_.poses.matches(rebuilt),
           "same-frame rollover refreshes the exact reference pose without promoting");

    // Frame 1: +0.001f <= 0.002f -> promotes into persistent VB!
    present_frame();
    b1.local_position.x = 2.0005f;
    b1.mark_transform_changed();
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0.002 frame 1 promote");
    expect(skin.skin_cache_.persistent_buf != nullptr, "slow-mo drift <= eps promotes to persistent VB");

    // Frames 2, 3, 4: cumulative drift from Frame 1 (2.0005) is 0.0005, 0.0010, 0.0015 (all <= 0.002) -> 0 writes!
    const int writes_after_promote = dev.write_buffer_calls;
    for (int f = 0; f < 3; ++f) {
        present_frame();
        b1.local_position.x += 0.0005f;  // 2.0010, 2.0015, 2.0020
        b1.mark_transform_changed();
        expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0.002 slow-mo hit");
        expect(stream.buffer == skin.skin_cache_.persistent_buf.get(), "slow-mo hit reuses persistent VB");
    }
    expect_eq(dev.write_buffer_calls, writes_after_promote, "cumulative drift <= eps performs zero writes");

    // Frame 5: +0.0006f -> cumulative drift = 0.0021f > 0.002f -> MISS & in-place write_buffer(0)!
    present_frame();
    b1.local_position.x += 0.0006f;  // 2.0026
    b1.mark_transform_changed();
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0.002 cumulative drift miss");
    expect(skin.skin_cache_.persistent_buf != nullptr, "slow-mo update keeps persistent VB resident");
    expect_eq(dev.write_buffer_calls, writes_after_promote + 1, "cumulative drift > eps triggers in-place write_buffer");
    expect(dev.last_written_buf == skin.skin_cache_.persistent_buf.get() && dev.last_written_offset == 0,
           "cumulative drift updated persistent VB at offset 0");

    // Verify GPU bytes match the fresh pose at 2.0026 (slow-mo character actually moved!).
    std::vector<SkinnedVertex> expected_v;
    expect(skin_vertices(*mesh, skin, world, expected_v), "reference skin after cumulative drift");
    const auto* gpu_v = reinterpret_cast<const SkinnedPosNormal*>(
        static_cast<const TrackingBuffer*>(skin.skin_cache_.persistent_buf.get())->data.data());
    for (size_t v = 0; v < expected_v.size(); ++v) {
        expect(near_v3(gpu_v[v].position, expected_v[v].position, 1e-5f) &&
                   near_v3(gpu_v[v].normal, expected_v[v].normal, 1e-5f),
               "updated persistent VB bytes match new cumulative pose");
    }

    // Frame 6: +0.0005f from Frame 5 (2.0031, drift from updated ref 2.0026 is 0.0005 <= 0.002) -> HIT again!
    present_frame();
    b1.local_position.x += 0.0005f;
    b1.mark_transform_changed();
    const int writes_before_f6 = dev.write_buffer_calls;
    expect(detail::skin_mesh_renderer_once(&skin, world, stream, large), "eps=0.002 hit after ref update");
    expect_eq(dev.write_buffer_calls, writes_before_f6, "next slow-mo step hits updated reference pose");
    expect_eq(int(skin.skin_cache_.consecutive_changes), 0, "hit resets consecutive_changes (no demotion)");

    set_skin_pose_epsilon_for_test(-1.0f);
    skin.release_skin_cache();
    set_device_for_test(nullptr);
    expect_eq(dev.live_buffers, 0, "all GPU buffers released cleanly after epsilon test");
}

void test_bake_skinned_mesh() {
    // 1. Skinned mesh with scaled renderer Transform: verify use_scale=false cancels Transform scale
    //    while use_scale=true bakes Transform scale into output vertices, preserving UVs and submeshes.
    auto* go = new GameObject();
    go->name = "SkinnedActor";
    auto* tr = new Transform();
    go->add_component(tr, false);
    tr->local_position = {10.0f, 0.0f, 0.0f};
    tr->local_scale = {2.0f, 2.0f, 2.0f};

    auto* bone_go = new GameObject();
    bone_go->name = "Bone0";
    auto* bone_tr = new Transform();
    bone_go->add_component(bone_tr, false);
    bone_tr->set_parent(tr, false);
    bone_tr->local_position = {0.0f, 3.0f, 0.0f};  // shifted +3 in local space (+6 world due to 2x parent scale)

    auto* src = new Mesh();
    const Vector3 pos[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const Vector3 nrm[3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    const Vector4 tan[3] = {{1, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 0, 1}};
    const float uv0[6] = {0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 1.0f};
    const float weights[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    const uint32_t bind_idx[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint32_t tris[3] = {0, 1, 2};
    src->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
    src->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 3, false);
    src->set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tan), 3, false);
    src->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv0), 3, false);
    src->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(weights), 3, false);
    src->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bind_idx), 3, false);
    src->set_bind_poses({Matrix4::identity()});
    src->set_indices(0, 0, tris, 3, true, 0);

    auto* skin = new SkinnedMeshRenderer();
    go->add_component(skin, false);
    skin->mesh_id = src->instance_id;
    skin->bone_ids = {bone_tr->instance_id};

    Mesh dst_unscaled;
    expect(bake_skinned_mesh(*skin, dst_unscaled, false), "BakeMesh(useScale=false) succeeds");
    expect_eq(dst_unscaled.vertex_count(), 3, "BakeMesh preserves vertex count");
    expect_eq(dst_unscaled.submesh_count(), 1, "BakeMesh preserves submesh count");
    expect(dst_unscaled.has_channel(1) && dst_unscaled.has_channel(2) && dst_unscaled.has_channel(4),
           "BakeMesh preserves normals, tangents, and UV0");
    expect(!dst_unscaled.has_channel(12) && !dst_unscaled.has_channel(13),
           "BakeMesh strips bone weights and indices");

    std::vector<uint8_t> out_pos, out_uv;
    std::vector<uint32_t> out_idx;
    expect(dst_unscaled.get_channel(0, gfx::AttribFormat::Float32, 3, out_pos), "read baked unscaled positions");
    expect(dst_unscaled.get_channel(4, gfx::AttribFormat::Float32, 2, out_uv), "read baked UVs");
    expect(dst_unscaled.get_indices(0, false, out_idx), "read baked indices");
    const auto* vp = reinterpret_cast<const Vector3*>(out_pos.data());
    expect(near_v3(vp[0], {1.0f, 3.0f, 0.0f}, 1e-4f) && near_v3(vp[1], {0.0f, 4.0f, 0.0f}, 1e-4f) &&
               near_v3(vp[2], {0.0f, 3.0f, 1.0f}, 1e-4f),
           "BakeMesh(useScale=false) deforms by bone without baking Transform scale");
    expect(out_uv.size() == sizeof(uv0) && std::memcmp(out_uv.data(), uv0, sizeof(uv0)) == 0,
           "BakeMesh preserves UV0 bytes");
    expect(out_idx.size() == 3 && out_idx[0] == 0 && out_idx[1] == 1 && out_idx[2] == 2,
           "BakeMesh preserves triangle indices");

    Mesh dst_scaled;
    expect(bake_skinned_mesh(*skin, dst_scaled, true), "BakeMesh(useScale=true) succeeds");
    out_pos.clear();
    expect(dst_scaled.get_channel(0, gfx::AttribFormat::Float32, 3, out_pos), "read baked scaled positions");
    const auto* vp_s = reinterpret_cast<const Vector3*>(out_pos.data());
    expect(near_v3(vp_s[0], {2.0f, 6.0f, 0.0f}, 1e-4f) && near_v3(vp_s[1], {0.0f, 8.0f, 0.0f}, 1e-4f) &&
               near_v3(vp_s[2], {0.0f, 6.0f, 2.0f}, 1e-4f),
           "BakeMesh(useScale=true) bakes 2x Transform scale into vertices");

    // 2. Non-readable source mesh (still retaining CPU data for deformation) still bakes cleanly.
    src->readable = false;
    Mesh dst_from_nonreadable;
    expect(bake_skinned_mesh(*skin, dst_from_nonreadable, false), "BakeMesh reads non-readable skinned source");
    expect_eq(dst_from_nonreadable.vertex_count(), 3, "non-readable source bakes all vertices");

    // 3. In-place bake (&dst == src) does not lose source data before reading.
    src->readable = true;
    expect(bake_skinned_mesh(*skin, *src, true), "BakeMesh in-place (&dst == src) succeeds");
    expect_eq(src->vertex_count(), 3, "in-place bake preserves vertex count");
    out_pos.clear();
    expect(src->get_channel(0, gfx::AttribFormat::Float32, 3, out_pos), "read in-place baked positions");
    expect(near_v3(reinterpret_cast<const Vector3*>(out_pos.data())[0], {2.0f, 6.0f, 0.0f}, 1e-4f),
           "in-place bake matches scaled deformed position");
}

void test_local_bone_chain() {
    GameObject go;
    Transform parent, root, chain[32], unused, external;
    RectTransform rect;
    go.add_component(&root);
    root.set_parent(&parent, false);
    parent.local_scale = {1.2f, 0.85f, 1.1f};
    root.local_rotation = quat_axis_angle({0, 1, 0}, 0.63f);
    root.local_scale = {-2, 1, 0.75f};
    root.set_local_position({1, -2, 3});
    for (int i = 0; i < 32; ++i) {
        chain[i].set_parent(i ? &chain[i - 1] : &root, false);
        chain[i].local_position = {0.01f * i, -0.025f, 0.015f};
        chain[i].set_local_rotation(quat_axis_angle({1, 2, 3}, 0.015f * i));
    }
    unused.set_parent(&root, false);
    Mesh mesh;
    SkinnedMeshRenderer skin;
    skin.game_object = &go;
    skin.mesh_id = mesh.instance_id;
    skin.bone_ids = {chain[31].instance_id, unused.instance_id, chain[5].instance_id, root.instance_id,
                     chain[20].instance_id, chain[0].instance_id};
    std::vector<Matrix4> binds(6, Matrix4::identity());
    binds[0] = Matrix4::trs({-0.5f, 0.1f, 0}, quat_axis_angle({0, 1, 0}, 0.3f), {1, 1, 1});
    init_basic_mesh(mesh, 4, true, false, binds);
    const uint8_t ids[] = {0, 3, 4, 0};
    mesh.set_channel(13, gfx::AttribFormat::UInt8, 1, ids, 4);
    detail::TransformWorldCache cache(false);
    SkinBonePoses poses;
    SkinBoneWorldStamp stamp;
    uint32_t version = 0;
    Matrix4 world;
    int pass = 0;
    auto resolve = [&]() {
        cache.begin_pass(true, ++pass);
        const auto slot = cache.resolve_idx(skin.render_transform());
        world = cache.world_at(slot);
        version = cache.world_ver_at(slot);
    };
    auto hit = [&]() {
        resolve();
        return check_skin_bones_unchanged(mesh, skin, 0, version, &cache, stamp);
    };
    auto evaluate = [&](bool local) {
        resolve();
        expect(compute_skin_bone_poses(mesh, skin, world, poses, &cache, 0, version, &stamp), "chain evaluation");
        expect((stamp.local_plan != 0) == local, "expected local or world path");
        detail::TransformWorldCache reference(false);
        reference.begin_pass(true, pass);
        SkinBonePoses ref;
        expect(compute_skin_bone_poses(mesh, skin, world, ref, &reference), "world reference");
        for (uint8_t i : ids) {
            expect(poses.valid[i] == ref.valid[i], "used slot validity");
            if (ref.valid[i]) expect(near_m4(poses.poses[i], ref.poses[i], 1e-5f), "local/world matrix parity");
        }
    };
    evaluate(true);
    expect(cache.hot.size() == 2 && stamp.local_versions.size() == 32, "no world lookups for internal bones");
    expect(poses.all_affine_row3 && poses.valid == std::vector<uint8_t>({1, 0, 0, 1, 1, 0}),
           "skip unused outputs including required ancestors");
    const auto original_plan = stamp.local_plan;
    auto* unrelated = new Transform();
    unrelated->set_parent(&external, false);
    expect(hit(), "unrelated reparent preserves local stamp");
    evaluate(true);
    expect_eq(stamp.local_plan, original_plan, "unrelated reparent reuses the rig and plan");
    const auto before_retire = transform_reparent_generation();
    retire_object(unrelated);
    expect(transform_reparent_generation() != before_retire, "retirement detached an unrelated child");
    expect(hit(), "unrelated retirement preserves local stamp");
    evaluate(true);
    expect_eq(stamp.local_plan, original_plan, "unrelated retirement reuses the rig and plan");
    const auto original = poses;
    root.set_local_position({-4, 2, -1});
    root.set_local_rotation(quat_axis_angle({0, 0, 1}, -0.4f));
    root.local_scale = {1, 2, 0.9f};
    root.mark_transform_changed();
    unused.set_local_position({1, 2, 3});
    expect(hit(), "movement of root and unused branch leaves local versions unchanged");
    evaluate(true);
    expect(poses.matches(original), "local pose bit-stable through rigid motion and scale changes");
    chain[5].set_local_position({0.75f, 0, 0});
    expect(!hit(), "unused ancestor contributes to used child");
    evaluate(true);
    chain[10].set_local_position({-0.2f, 0, 0});
    expect(!hit(), "non-bone intermediate contributes to stamp");
    evaluate(true);
    chain[20].set_parent(&chain[7], false);
    expect(!hit(), "internal reparent invalidates topology");
    evaluate(true);
    chain[20].set_parent(&external, false);
    expect(!hit(), "external reparent invalidates local stamp");
    evaluate(false);
    rect.set_parent(&root, false);
    chain[20].set_parent(&rect, false);
    evaluate(false);
    chain[20].set_parent(&root, false);
    evaluate(true);
    rect.set_parent(nullptr, false);
    root.set_parent(&rect, false);
    expect(!hit(), "layout-driven ancestor prevents root cancellation");
    evaluate(false);
    root.set_parent(&parent, false);
    evaluate(true);
    root.local_scale = {1, 0, 1};
    root.mark_transform_changed();
    expect(!hit(), "singular root must not reuse cancelled transform");
    evaluate(false);
    root.local_scale = {1, 1, 1};
    root.mark_transform_changed();
    evaluate(true);
    parent.local_scale = {0, 1, 1};
    parent.mark_transform_changed();
    expect(!hit(), "zero-scale ancestor prevents root cancellation");
    evaluate(false);
    parent.local_scale = {1, 1, 1};
    parent.mark_transform_changed();
    evaluate(true);
    skin.root_bone_id = parent.instance_id;
    expect(!hit(), "renderer root identity invalidates local plan");
    evaluate(true);
    binds[0].m[3] = 0.125f;
    mesh.set_bind_poses(binds);
    expect(!hit(), "mesh edit invalidates local plan");
    evaluate(true);
    expect(!poses.all_affine_row3, "projective bind needs masked NEON lanes");
    auto* replacement = new Transform();
    replacement->set_parent(&root, false);
    skin.bone_ids[0] = replacement->instance_id;
    expect(!hit(), "bone list edit invalidates stamp");
    evaluate(true);
    retire_object(replacement);
    expect(!hit(), "retired bone invalidates stamp before graveyard flush");
    evaluate(false);
    expect(!poses.valid[0], "retired bone has no pose");
    flush_graveyard();
    expect(!hit(), "flush invalidates cached pointers");
    evaluate(false);
}

void test_local_pose_batch() {
    SpyDevice dev;
    dev.direct = true;
    set_device_for_test(&dev);
    shutdown_skin_workers();
    {
        constexpr int rigs = 4, parts = rigs + 1, count = 51, vertices = 1025;
        GameObject owners[rigs];
        Transform roots[rigs], bones[rigs][count];
        Mesh meshes[parts];
        SkinnedMeshRenderer skins[parts];
        for (int r = 0; r < rigs; ++r) {
            owners[r].add_component(&roots[r]);
            roots[r].set_local_position({float(r), -2, 1});
            for (int j = 0; j < count; ++j) {
                auto& b = bones[r][j];
                b.set_parent(j ? &bones[r][(j - 1) / 2] : &roots[r], false);
                b.set_local_position({0.05f * j, 0.125f, -0.05f});
            }
            if (r & 1) bones[r][0].local_scale = {0.7f, 1.5f, -1};
        }
        for (int p = 0; p < parts; ++p) {
            auto& mesh = meshes[p];
            auto& skin = skins[p];
            const int r = p % rigs;
            skin.game_object = &owners[r];
            skin.mesh_id = mesh.instance_id;
            for (auto& b : bones[r]) skin.bone_ids.push_back(b.instance_id);
            init_basic_mesh(mesh, vertices, true, p & 1, std::vector<Matrix4>(count, Matrix4::identity()));
            std::vector<uint8_t> ids(vertices * 2);
            std::vector<float> weights(vertices * 2, 0.5f);
            for (int i = 0; i < vertices * 2; ++i)
                ids[i] = uint8_t(r ? i % count : (p ? 37 : 20) + i % 12);
            mesh.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<uint8_t*>(weights.data()), vertices);
            mesh.set_channel(13, gfx::AttribFormat::UInt8, 2, ids.data(), vertices);
        }
        detail::TransformWorldCache cache(false);
        std::vector<uint8_t> expected[parts];
        for (int frame = 0; frame < 20; ++frame) {
            for (int r = 0; r < rigs; ++r)
                bones[r][0].set_local_rotation(quat_axis_angle({1, 2, 1}, 0.05f * (frame + r)));
            for (int parallel : {0, 1}) {
                detail::set_parallel_skin_for_test(parallel);
                // Force a fresh evaluation for both modes, even with identical input.
                if (parallel) roots[0].mark_transform_changed();
                cache.begin_pass(true, 2 * frame + parallel + 1);
                std::vector<detail::Drawable> list;
                for (int p = 0; p < parts; ++p) {
                    if (parallel) skins[p].release_skin_cache();
                    list.push_back({detail::Drawable::MeshR, false, &skins[p], cache.resolve_idx(&roots[p % rigs])});
                }
                detail::preskin_visible_skinned_meshes(list, cache);
                expect_eq(detail::skin_pose_groups_for_test(), size_t(rigs), "one pose task per shared skeleton");
                expect_eq(cache.hot.size(), size_t(rigs), "only roots use transform world cache");
                for (int p = 0; p < parts; ++p) {
                    const auto& c = skins[p].skin_cache_;
                    expect(c.world_stamp.local_plan && c.stream.buffer, "local batch writes transient vertices");
                    const auto* buf = static_cast<const TrackingBuffer*>(c.stream.buffer);
                    const auto* bytes = buf->data.data() + c.stream.offset;
                    const size_t size = vertices * c.stream.stride;
                    if (!parallel) {
                        expected[p].assign(bytes, bytes + size);
                        std::vector<uint8_t> reference;
                        uint32_t stride = 0;
                        expect(skin_vertices_packed(meshes[p], c.poses, reference, stride) && reference == expected[p],
                               "prepared normals agree with standalone preparation");
                    } else {
                        expect(expected[p].size() == size && !std::memcmp(expected[p].data(), bytes, size),
                               "serial and parallel skin bytes match across frames");
                    }
                }
                present_frame();
            }
        }
    }
    shutdown_skin_workers();
    detail::set_parallel_skin_for_test(-1);
    set_device_for_test(nullptr);
    expect_eq(dev.live_buffers, 0, "local pose batch releases GPU buffers");
}

void test_sparse_pose_transitions() {
    SpyDevice dev;
    set_device_for_test(&dev);
    {
        GameObject owner;
        Transform root, bone, external, unused;
        owner.add_component(&root);
        bone.set_parent(&root, false);
        bone.set_local_position({1, 2, 0});
        external.set_local_position({0, 3, 0});
        unused.set_parent(&root, false);
        Mesh meshes[2];
        SkinnedMeshRenderer parts[2];
        std::vector<Matrix4> binds(4, Matrix4::identity());
        binds[2].m[12] = 4;
        const uint8_t ids[2][4] = {{0, 2, 0, 2}, {0, 1, 0, 1}};
        detail::TransformWorldCache cache(false);
        cache.begin_pass(true, 1);
        const auto slot = cache.resolve_idx(&root);
        std::vector<detail::Drawable> list;
        for (int i = 0; i < 2; ++i) {
            init_basic_mesh(meshes[i], 4, true, false, binds);
            meshes[i].set_channel(13, gfx::AttribFormat::UInt8, 1, ids[i], 4);
            parts[i].game_object = &owner;
            parts[i].mesh_id = meshes[i].instance_id;
            parts[i].bone_ids = {bone.instance_id, external.instance_id, bone.instance_id, unused.instance_id};
            list.push_back({detail::Drawable::MeshR, false, &parts[i], slot});
        }
        detail::preskin_visible_skinned_meshes(list, cache);
        const auto& local = parts[0].skin_cache_;
        const auto& fallback = parts[1].skin_cache_;
        const auto plan = local.world_stamp.local_plan;
        expect(plan && local.world_stamp.local_versions.size() == 1, "duplicate slots share one local node");
        expect(fallback.world_stamp.valid && !fallback.world_stamp.local_plan, "external bone uses world path");
        expect_eq(detail::skin_pose_groups_for_test(), size_t(1), "mixed batch has one local group");
        expect(cache.lookup_slot(&unused) == cache.kInvalid, "fallback skips unused world lookups");
        const std::vector<uint8_t> masks[] = {{1, 0, 1, 0}, {1, 1, 0, 0}};
        for (int i = 0; i < 2; ++i) {
            const auto& c = parts[i].skin_cache_;
            expect(c.poses.sparse && c.poses.valid == masks[i], "each part evaluates only its own slots");
            const auto ref = reference_skin(meshes[i], parts[i], Matrix4::identity());
            const auto* buf = static_cast<const TrackingBuffer*>(c.stream.buffer);
            expect(buf != nullptr, "mixed batch publishes each stream");
            if (!buf) continue;
            const auto* vertices = reinterpret_cast<const SkinnedPosNormal*>(buf->data.data() + c.stream.offset);
            for (size_t v = 0; v < ref.size(); ++v)
                expect(near_v3(vertices[v].position, ref[v].position), "mixed batch applies each slot's bind pose");
        }
        expect(check_skin_bones_unchanged(meshes[1], parts[1], 0, cache.world_ver_at(slot), &cache,
                                          fallback.world_stamp), "sparse world stamp skips unused bones");

        // The successful part refreshes the shared rig first. The other part must still retry its missing slot.
        present_frame();
        external.set_parent(&root, false);
        cache.begin_pass(true, 2);
        cache.resolve_idx(&root);
        detail::preskin_visible_skinned_meshes(list, cache);
        expect_eq(local.world_stamp.local_plan, plan, "adding a sibling bone preserves the first plan");
        expect(fallback.world_stamp.local_plan != 0, "formerly external bone joins the local path");
        const auto* persistent = local.persistent_buf.get();
        expect(persistent && fallback.persistent_buf, "both unchanged parts promote across the path change");
        const int writes = dev.write_buffer_calls;
        gfx::VertexStream stream{};
        std::unique_ptr<gfx::Buffer> large;
        for (int frame = 0; frame < 8; ++frame) {
            present_frame();
            // Force a fresh stamp on the return from an invalidated pass.
            if (frame % 4 == 3) cache.reset_all();
            cache.begin_pass(true, frame + 3);
            const auto root_slot = cache.resolve_idx(&root);
            if (frame % 4 == 2) {
                unused.set_local_position({float(frame), 0, 0});
                cache.invalidate_checked_stamp();
            }
            auto* tcache = frame % 4 == 0 ? nullptr : &cache;
            expect(detail::skin_mesh_renderer_once(&parts[0], Matrix4::identity(), stream, large, tcache, root_slot),
                   "sparse draw across local and fallback paths");
            expect(local.world_stamp.valid == bool(tcache) && local.world_stamp.local_plan == (frame % 2 ? plan : 0),
                   "draw alternates between fallback and the original local plan");
            expect(stream.buffer == persistent && local.persistent_buf.get() == persistent && !local.consecutive_changes,
                   "path changes keep the persistent stream without counting motion");
            expect_eq(dev.write_buffer_calls, writes, "path changes do not re-skin or upload");
        }
    }
    set_device_for_test(nullptr);
    expect_eq(dev.live_buffers, 0, "sparse draws release GPU buffers");
}

void test_skin_bone_world_stamp() {
    std::vector<Matrix4> binds = {Matrix4::identity(), Matrix4::trs({1, 0, 0}, {0, 0, 0, 1}, {1, 1, 1})};
    Mesh mesh;
    init_basic_mesh(mesh, 4, true, false, binds);
    const uint32_t idx[8] = {0, 1, 0, 1, 0, 1, 0, 1};
    const float wt[8] = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
    mesh.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt), 4);
    mesh.set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(idx), 4);

    Transform root, b0, b1, unrelated;
    b0.local_position = {1, 0, 0};
    b1.local_position = {0, 2, 0};

    SkinnedMeshRenderer skin;
    skin.mesh_id = mesh.instance_id;
    skin.bone_ids = {b0.instance_id, b1.instance_id};

    detail::TransformWorldCache tcache(/*inline_slots=*/false);
    tcache.begin_pass(true, 1);

    auto resolve_root = [&](uint32_t& ver) -> Matrix4 {
        const uint32_t idx = tcache.resolve_idx(&root);
        ver = tcache.hot[idx].world_ver;
        return tcache.world_at(idx);
    };

    uint32_t root_ver = 0;
    Matrix4 world = resolve_root(root_ver);
    SkinBonePoses poses;
    SkinBoneWorldStamp stamp;
    expect(compute_skin_bone_poses(mesh, skin, world, poses, &tcache, 0, root_ver, &stamp),
           "world stamp: compute_skin_bone_poses populates stamp");
    expect(stamp.valid && stamp.bone_world_vers.size() == 2, "world stamp: stamp populated for 2 bones");

    // Next pass with no changes -> fast check hits.
    tcache.begin_pass(true, 2);
    world = resolve_root(root_ver);
    expect(check_skin_bones_unchanged(mesh, skin, 0, root_ver, &tcache, stamp),
           "world stamp: unchanged root and bones hit");

    // Unrelated transform moves -> still hits!
    unrelated.local_position = {9, 9, 9};
    unrelated.mark_transform_changed();
    tcache.begin_pass(true, 3);
    world = resolve_root(root_ver);
    expect(check_skin_bones_unchanged(mesh, skin, 0, root_ver, &tcache, stamp),
           "world stamp: unrelated transform motion still hits");

    // Bound bone moves -> misses!
    b1.local_position = {0, 3, 0};
    b1.mark_transform_changed();
    tcache.begin_pass(true, 4);
    world = resolve_root(root_ver);
    expect(!check_skin_bones_unchanged(mesh, skin, 0, root_ver, &tcache, stamp),
           "world stamp: bound bone motion invalidates stamp");

    // Recompute stamp on new pose -> hits again!
    expect(compute_skin_bone_poses(mesh, skin, world, poses, &tcache, 0, root_ver, &stamp),
           "world stamp: refresh after bone motion");
    expect(check_skin_bones_unchanged(mesh, skin, 0, root_ver, &tcache, stamp),
           "world stamp: hits immediately after refresh");

    // Root moves -> root_world_ver changes -> misses!
    root.local_position = {5, 0, 0};
    root.mark_transform_changed();
    tcache.begin_pass(true, 5);
    world = resolve_root(root_ver);
    expect(!check_skin_bones_unchanged(mesh, skin, 0, root_ver, &tcache, stamp),
           "world stamp: root motion invalidates stamp");

    // Refresh, then reset tcache (epoch bump) -> misses!
    expect(compute_skin_bone_poses(mesh, skin, world, poses, &tcache, 0, root_ver, &stamp),
           "world stamp: refresh after root motion");
    tcache.reset_all();
    world = resolve_root(root_ver);
    expect(!check_skin_bones_unchanged(mesh, skin, 0, root_ver, &tcache, stamp),
           "world stamp: tcache epoch reset invalidates stamp");
}

void test_bone_ids_hash_cache() {
    auto ref_fnv = [](std::initializer_list<int32_t> vals) {
        uint64_t h = 14695981039346656037ull;
        for (int32_t id : vals) {
            h ^= uint64_t(uint32_t(id));
            h *= 1099511628211ull;
        }
        return h;
    };

    SkinnedMeshRenderer skin;
    expect(!skin.bone_ids.hash_cached_for_test(), "bone_ids hash: starts uncached");
    expect_eq(skin.bone_ids_hash(), ref_fnv({}), "bone_ids hash: empty FNV-1a matches");
    expect(skin.bone_ids.hash_cached_for_test(), "bone_ids hash: cached after query");

    // Initializer list assignment invalidates and recomputes cleanly.
    skin.bone_ids = {11, 22, 33};
    expect(!skin.bone_ids.hash_cached_for_test(), "bone_ids hash: invalidated by assignment");
    const uint64_t h123 = skin.bone_ids_hash();
    expect_eq(h123, ref_fnv({11, 22, 33}), "bone_ids hash: 3-bone FNV-1a matches");
    expect(skin.bone_ids.hash_cached_for_test(), "bone_ids hash: cached after 3-bone query");

    // Const reads preserve cached hash.
    const SkinnedMeshRenderer& cskin = skin;
    int32_t sum = 0;
    for (int32_t id : cskin.bone_ids) sum += id;
    expect_eq(sum, 66, "bone_ids hash: const range-for reads values");
    expect_eq(cskin.bone_ids[1], 22, "bone_ids hash: const operator[] reads element");
    expect(skin.bone_ids.hash_cached_for_test(), "bone_ids hash: const reads keep cache hot");
    expect_eq(skin.bone_ids_hash(), h123, "bone_ids hash: repeated query returns cached value");

    // Non-const operator[] mutation invalidates cleanly.
    skin.bone_ids[1] = 99;
    expect(!skin.bone_ids.hash_cached_for_test(), "bone_ids hash: operator[] invalidates");
    expect_eq(skin.bone_ids_hash(), ref_fnv({11, 99, 33}), "bone_ids hash: updated after operator[]");

    // push_back invalidates cleanly.
    skin.bone_ids.push_back(44);
    expect(!skin.bone_ids.hash_cached_for_test(), "bone_ids hash: push_back invalidates");
    expect_eq(skin.bone_ids_hash(), ref_fnv({11, 99, 33, 44}), "bone_ids hash: updated after push_back");

    // Non-const range-for (Instantiate/clone remap pattern) invalidates cleanly.
    for (int32_t& id : skin.bone_ids) id += 1;
    expect(!skin.bone_ids.hash_cached_for_test(), "bone_ids hash: non-const range-for invalidates");
    expect_eq(skin.bone_ids_hash(), ref_fnv({12, 100, 34, 45}), "bone_ids hash: updated after remap loop");

    // clear invalidates cleanly.
    skin.bone_ids.clear();
    expect(!skin.bone_ids.hash_cached_for_test(), "bone_ids hash: clear invalidates");
    expect_eq(skin.bone_ids_hash(), ref_fnv({}), "bone_ids hash: empty after clear");
}

void test_pose_bounds_cache_and_invalidation() {
    std::vector<Matrix4> binds = {Matrix4::identity(), Matrix4::identity()};
    Mesh mesh;
    init_basic_mesh(mesh, 4, true, false, binds);
    mesh.set_bone_bounds({{{-1, -1, -1}, {1, 1, 1}}, {{-1, -1, -1}, {1, 1, 1}}});

    Transform root_a, root_b;
    root_a.set_local_position({0, 0, 0});
    root_b.set_local_position({50, 0, 0});

    auto* b0 = new Transform();
    auto* b1 = new Transform();
    b0->set_local_position({0, 0, 0});
    b1->set_local_position({10, 0, 0});

    SkinnedMeshRenderer skin;
    skin.mesh_id = mesh.instance_id;
    skin.root_bone_id = root_a.instance_id;
    skin.bone_ids = {b0->instance_id, b1->instance_id};
    skin.update_when_offscreen = true;

    Vector3 wc, we, lc, le;
    // Initial world & local bounds (union of [-1,1] and [9,11] -> center (5,0,0), extents (6,1,1)).
    skin.compute_world_bounds(wc, we);
    expect(near_v3(wc, {5, 0, 0}, 1e-4f) && near_v3(we, {6, 1, 1}, 1e-4f),
           "pose_bounds cache: initial world bounds");
    skin.compute_local_bounds(lc, le);
    expect(near_v3(lc, {5, 0, 0}, 1e-4f) && near_v3(le, {6, 1, 1}, 1e-4f),
           "pose_bounds cache: initial local bounds");

    // Repeated calls with unchanged state hit cache and return identical bounds.
    Vector3 wc2, we2, lc2, le2;
    skin.compute_world_bounds(wc2, we2);
    skin.compute_local_bounds(lc2, le2);
    expect(near_v3(wc2, wc, 0.0f) && near_v3(we2, we, 0.0f), "pose_bounds cache: repeat world bounds hit");
    expect(near_v3(lc2, lc, 0.0f) && near_v3(le2, le, 0.0f), "pose_bounds cache: repeat local bounds hit");

    // Moving a bone invalidates both world and local cached bounds.
    b1->set_local_position({20, 0, 0});
    skin.compute_world_bounds(wc, we);
    expect(near_v3(wc, {10, 0, 0}, 1e-4f) && near_v3(we, {11, 1, 1}, 1e-4f),
           "pose_bounds cache: bone move invalidates world bounds");
    skin.compute_local_bounds(lc, le);
    expect(near_v3(lc, {10, 0, 0}, 1e-4f) && near_v3(le, {11, 1, 1}, 1e-4f),
           "pose_bounds cache: bone move invalidates local bounds");

    // Swapping root_bone_id invalidates local bounds (shifted by -50 in root_b local space).
    skin.root_bone_id = root_b.instance_id;
    skin.compute_local_bounds(lc, le);
    expect(near_v3(lc, {-40, 0, 0}, 1e-4f) && near_v3(le, {11, 1, 1}, 1e-4f),
           "pose_bounds cache: root_bone_id swap invalidates local bounds");

    // Mesh::set_bone_bounds() invalidates cached pose bounds even without bumping mesh revision.
    mesh.set_bone_bounds({{{-2, -2, -2}, {2, 2, 2}}, {{-2, -2, -2}, {2, 2, 2}}});
    skin.compute_world_bounds(wc, we);
    expect(near_v3(wc, {10, 0, 0}, 1e-4f) && near_v3(we, {12, 2, 2}, 1e-4f),
           "pose_bounds cache: set_bone_bounds invalidates cached bounds");

    // Retiring a bone invalidates cached bounds immediately (even before flush_graveyard()).
    retire_object(b1);
    skin.compute_world_bounds(wc, we);
    // Destroyed b1 slot falls back to identity [-2, 2], unioned with b0 at origin [-2, 2].
    expect(near_v3(wc, {0, 0, 0}, 1e-4f) && near_v3(we, {2, 2, 2}, 1e-4f),
           "pose_bounds cache: retiring bone invalidates cached bounds before graveyard flush");

    retire_object(b0);
    flush_graveyard();
}

void test_pose_bounds_tcache_and_invalidation() {
    std::vector<Matrix4> binds = {Matrix4::identity(), Matrix4::identity()};
    Mesh mesh;
    init_basic_mesh(mesh, 4, true, false, binds);
    mesh.set_bone_bounds({{{-1, -1, -1}, {1, 1, 1}}, {{-1, -1, -1}, {1, 1, 1}}});

    auto* gp = new Transform();
    auto* parent = new Transform();
    auto* b0 = new Transform();
    auto* b1 = new Transform();
    auto* b2 = new Transform();
    auto* unrelated = new Transform();

    gp->set_local_position({2.0f, 0.0f, 0.0f});
    parent->set_parent(gp, false);
    parent->set_local_position({0.0f, 3.0f, 0.0f});
    b0->set_parent(parent, false);
    b0->set_local_position({0.0f, 0.0f, 0.0f});
    b1->set_parent(parent, false);
    b1->set_local_position({10.0f, 0.0f, 0.0f});
    b2->set_local_position({-20.0f, 0.0f, 0.0f});

    SkinnedMeshRenderer skin;
    skin.mesh_id = mesh.instance_id;
    skin.root_bone_id = parent->instance_id;
    skin.bone_ids = {b0->instance_id, b1->instance_id};
    skin.update_when_offscreen = true;

    detail::TransformWorldCache tcache(/*inline_slots=*/false);
    reset_pose_bounds_recomputes_for_test();

    // Pass 1: populates pose bounds using TransformWorldCache (matches null-tcache reference).
    // b0 world = (2,3,0), b1 world = (12,3,0) -> union x=[1,13], y=[2,4], z=[-1,1] -> c=(7,3,0), e=(6,1,1).
    tcache.begin_pass(true, 1);
    Vector3 wc, we;
    skin.compute_world_bounds(wc, we, &tcache);
    expect(near_v3(wc, {7, 3, 0}, 1e-4f) && near_v3(we, {6, 1, 1}, 1e-4f),
           "pose_bounds tcache: initial hierarchical world bounds");
    expect_eq(pose_bounds_recomputes_for_test(), uint64_t(1),
              "pose_bounds tcache: first evaluation performs 1 recompute");

    // Pass 2: unrelated transform moves AND an unrelated Transform is created+retired+flushed
    // (bumping global transform_change_generation, class_generation, and graveyard_flush_epoch):
    // stationary rig must hit per-bone world_ver stamp with ZERO recomputations!
    unrelated->set_local_position({123.0f, -45.0f, 67.0f});
    auto* temp_tf = new Transform();
    retire_object(temp_tf);
    flush_graveyard();

    tcache.begin_pass(true, 2);
    Vector3 wc2, we2;
    skin.compute_world_bounds(wc2, we2, &tcache);
    expect(near_v3(wc2, wc, 0.0f) && near_v3(we2, we, 0.0f),
           "pose_bounds tcache: cross-frame stationary hit returns exact cached bounds");
    expect_eq(pose_bounds_recomputes_for_test(), uint64_t(1),
              "pose_bounds tcache: unrelated transform motion and graveyard flush perform 0 recomputes");

    // Pass 3: moving a bound bone invalidates immediately.
    b1->set_local_position({20.0f, 0.0f, 0.0f});
    tcache.begin_pass(true, 3);
    skin.compute_world_bounds(wc, we, &tcache);
    // b0 world = (2,3,0), b1 world = (22,3,0) -> c=(12,3,0), e=(11,1,1).
    expect(near_v3(wc, {12, 3, 0}, 1e-4f) && near_v3(we, {11, 1, 1}, 1e-4f),
           "pose_bounds tcache: bone local move recomputes world bounds");
    expect_eq(pose_bounds_recomputes_for_test(), uint64_t(2),
              "pose_bounds tcache: bone move increments recompute count to 2");

    // Pass 4: moving an ancestor (grandparent) while bone local TRS stays constant invalidates immediately.
    gp->set_local_position({10.0f, 0.0f, 0.0f});
    tcache.begin_pass(true, 4);
    skin.compute_world_bounds(wc, we, &tcache);
    // b0 world = (10,3,0), b1 world = (30,3,0) -> c=(20,3,0), e=(11,1,1).
    expect(near_v3(wc, {20, 3, 0}, 1e-4f) && near_v3(we, {11, 1, 1}, 1e-4f),
           "pose_bounds tcache: ancestor move invalidates bone world_ver and updates bounds");
    expect_eq(pose_bounds_recomputes_for_test(), uint64_t(3),
              "pose_bounds tcache: ancestor move increments recompute count to 3");

    // Pass 5: mesh revision mutation (mesh.changed()) invalidates cached bounds.
    // Note: mesh.changed() clears synthetic set_bone_bounds() on this unweighted mesh, so
    // compute_world_bounds() falls back through compute_local_bounds() (1 world + 1 local recompute).
    const uint64_t before_rev = pose_bounds_recomputes_for_test();
    mesh.changed();
    tcache.begin_pass(true, 5);
    skin.compute_world_bounds(wc, we, &tcache);
    const uint64_t after_rev = pose_bounds_recomputes_for_test();
    expect(after_rev > before_rev, "pose_bounds tcache: mesh revision bump forces recompute");

    // Pass 6: Mesh::set_bone_bounds() invalidates cached bounds even without mesh revision bump.
    mesh.set_bone_bounds({{{-2, -2, -2}, {2, 2, 2}}, {{-2, -2, -2}, {2, 2, 2}}});
    tcache.begin_pass(true, 6);
    skin.compute_world_bounds(wc, we, &tcache);
    expect(near_v3(wc, {20, 3, 0}, 1e-4f) && near_v3(we, {12, 2, 2}, 1e-4f),
           "pose_bounds tcache: set_bone_bounds updates cached world bounds");
    expect_eq(pose_bounds_recomputes_for_test(), after_rev + 1,
              "pose_bounds tcache: set_bone_bounds increments recompute count by 1");

    // Pass 7: replacing a bone in bone_ids invalidates cached bounds.
    skin.bone_ids[1] = b2->instance_id;
    tcache.begin_pass(true, 7);
    skin.compute_world_bounds(wc, we, &tcache);
    // b0 world = (10,3,0) [-2,2] -> x=[8,12],y=[1,5]; b2 world = (-20,0,0) [-2,2] -> x=[-22,-18],y=[-2,2].
    // Union: x=[-22,12] (c=-5,e=17), y=[-2,5] (c=1.5,e=3.5), z=[-2,2] (c=0,e=2).
    expect(near_v3(wc, {-5, 1.5f, 0}, 1e-4f) && near_v3(we, {17, 3.5f, 2}, 1e-4f),
           "pose_bounds tcache: bone_ids replacement invalidates and updates bounds");
    expect_eq(pose_bounds_recomputes_for_test(), after_rev + 2,
              "pose_bounds tcache: bone_ids mutation increments recompute count by 1");

    // Pass 8: retiring a bone invalidates cached bounds immediately (even before flush_graveyard()).
    retire_object(b2);
    tcache.begin_pass(true, 8);
    skin.compute_world_bounds(wc, we, &tcache);
    // b0 at (10,3,0) [-2,2] unioned with identity [-2,2] -> x=[-2,12] (c=5,e=7), y=[-2,5] (c=1.5,e=3.5).
    expect(near_v3(wc, {5, 1.5f, 0}, 1e-4f) && near_v3(we, {7, 3.5f, 2}, 1e-4f),
           "pose_bounds tcache: retiring bone invalidates before graveyard flush");
    expect_eq(pose_bounds_recomputes_for_test(), after_rev + 3,
              "pose_bounds tcache: retiring bone increments recompute count by 1");

    // Pass 9: tcache.reset_all() bumps tcache_epoch and forces a clean recompute when tgen advances.
    tcache.reset_all();
    unrelated->set_local_position({99.0f, 0.0f, 0.0f});
    tcache.begin_pass(true, 9);
    skin.compute_world_bounds(wc, we, &tcache);
    expect_eq(pose_bounds_recomputes_for_test(), after_rev + 4,
              "pose_bounds tcache: tcache.reset_all() invalidates stamp");

    // Pass 10: Parity check with rotated+scaled hierarchy against tcache == nullptr fallback.
    gp->set_local_rotation(quat_axis_angle({0, 0, 1}, 0.7f));
    parent->local_scale = {1.5f, 2.0f, 0.5f};
    parent->mark_transform_changed();
    skin.bone_ids[1] = b1->instance_id;
    tcache.begin_pass(true, 10);
    Vector3 wc_tc, we_tc, wc_ref, we_ref;
    skin.compute_world_bounds(wc_tc, we_tc, &tcache);
    // Force a fresh null-tcache evaluation by toggling a different mesh_rev-independent path via another skin.
    SkinnedMeshRenderer skin_ref;
    skin_ref.mesh_id = mesh.instance_id;
    skin_ref.root_bone_id = parent->instance_id;
    skin_ref.bone_ids = {b0->instance_id, b1->instance_id};
    skin_ref.update_when_offscreen = true;
    skin_ref.compute_world_bounds(wc_ref, we_ref, nullptr);
    expect(near_v3(wc_tc, wc_ref, 1e-4f) && near_v3(we_tc, we_ref, 1e-4f),
           "pose_bounds tcache: rotated/scaled hierarchy matches null-tcache reference");

    for (Object* o : std::initializer_list<Object*>{b0, b1, parent, gp, unrelated}) retire_object(o);
    flush_graveyard();
}

void test_shared_skeleton_frame_pose_cache() {
    // Multi-part rigged character: 3 SkinnedMeshRenderers sharing the same root Transform and
    // 4-bone skeleton hierarchy in the same frame/pass. Verify:
    //  1) Root-inverse cache hits and shared (root, bone) local-pose cache hits occur for parts 2 & 3;
    //  2) Resulting SkinBonePoses, SkinBoneWorldStamp, and skinned vertices are BIT-IDENTICAL to
    //     uncached evaluation (tcache == nullptr);
    //  3) Mutating a bone or advancing pass_stamp invalidates the cache immediately.
    auto* root = new Transform();
    root->set_local_position({4.0f, -1.5f, 2.25f});
    root->set_local_rotation(quat_axis_angle({0, 1, 0}, 0.65f));
    root->local_scale = {1.25f, 1.25f, 1.25f};
    root->mark_transform_changed();

    Transform* bones[4];
    for (int i = 0; i < 4; ++i) {
        bones[i] = new Transform();
        bones[i]->set_parent(i == 0 ? root : bones[i - 1], false);
        bones[i]->set_local_position({0.5f * float(i + 1), 0.25f, -0.3f});
        bones[i]->set_local_rotation(quat_axis_angle({float(i == 0), float(i == 1), float(i >= 2)}, 0.4f * float(i + 1)));
        bones[i]->mark_transform_changed();
    }

    auto make_part_mesh = [](float offset_x) {
        auto* m = new Mesh();
        const Vector3 pos[4] = {{offset_x, 0, 0}, {offset_x + 1, 0, 0}, {offset_x, 1, 0}, {offset_x, 0, 1}};
        const Vector3 nrm[4] = {{0, 1, 0}, {1, 0, 0}, {0, 0, 1}, {0.6f, 0.8f, 0}};
        const Vector4 wt[4] = {{0.7f, 0.3f, 0, 0}, {0.5f, 0.5f, 0, 0}, {0.25f, 0.25f, 0.5f, 0}, {0.4f, 0.2f, 0.2f, 0.2f}};
        const uint32_t bi[4][4] = {{0, 1, 0, 0}, {1, 2, 0, 0}, {1, 2, 3, 0}, {0, 1, 2, 3}};
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, true);
        m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 4, false);
        m->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(wt), 4, false);
        m->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bi), 4, false);
        std::vector<Matrix4> binds(4);
        for (int b = 0; b < 4; ++b) {
            binds[size_t(b)] =
                Matrix4::trs({-0.2f * float(b) - offset_x * 0.1f, 0.1f * float(b), 0.0f},
                             quat_axis_angle({0, 0, 1}, -0.15f * float(b)), {1, 1, 1});
        }
        m->set_bind_poses(binds);
        const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        m->set_indices(0, 0, idx, 6, true, 0);
        return m;
    };

    Mesh* meshes[3] = {make_part_mesh(0.0f), make_part_mesh(1.5f), make_part_mesh(-2.0f)};
    SkinnedMeshRenderer* parts[3];
    for (int p = 0; p < 3; ++p) {
        parts[p] = new SkinnedMeshRenderer();
        parts[p]->mesh_id = meshes[p]->instance_id;
        parts[p]->root_bone_id = root->instance_id;
        parts[p]->bone_ids = {bones[0]->instance_id, bones[1]->instance_id, bones[2]->instance_id, bones[3]->instance_id};
    }

    detail::TransformWorldCache tcache(false);
    tcache.begin_pass(true, 100);
    const uint32_t root_slot = tcache.resolve_idx(root);
    const Matrix4 root_world = tcache.world_at(root_slot);
    const uint32_t root_wver = tcache.world_ver_at(root_slot);

    reset_skin_frame_cache_stats_for_test();

    SkinBonePoses cached_poses[3];
    SkinBoneWorldStamp stamps[3];
    for (int p = 0; p < 3; ++p) {
        expect(compute_skin_bone_poses(*meshes[p], *parts[p], root_world, cached_poses[p], &tcache, 0, root_wver,
                                       &stamps[p]),
               "shared skeleton cached compute_skin_bone_poses succeeds");
    }
    // Part 0 populates root_inv + 4 bones; Parts 1 & 2 hit root_inv (2 hits) and all 4 bones each (8 hits).
    expect_eq(skin_root_inv_cache_hits_for_test(), uint64_t(2),
              "shared skeleton: parts 2 & 3 hit root-inverse cache");
    expect_eq(skin_bone_local_cache_hits_for_test(), uint64_t(8),
              "shared skeleton: parts 2 & 3 hit shared (root, bone) local-pose cache for all 4 bones");

    // Verify bit-for-bit identical poses & skinned vertices against uncached tcache path (root_world_ver = 0).
    for (int p = 0; p < 3; ++p) {
        reset_skin_frame_cache_stats_for_test();
        SkinBonePoses ref_poses;
        expect(compute_skin_bone_poses(*meshes[p], *parts[p], root_world, ref_poses, &tcache, 0, 0u, nullptr),
               "shared skeleton uncached reference succeeds");
        expect(cached_poses[p].matches(ref_poses, 0.0f),
               "shared skeleton cached SkinBonePoses is bit-identical to uncached reference");
        std::vector<uint8_t> bytes_cached, bytes_ref;
        uint32_t sc = 0, sr = 0;
        expect(skin_vertices_packed(*meshes[p], cached_poses[p], bytes_cached, sc) &&
                   skin_vertices_packed(*meshes[p], ref_poses, bytes_ref, sr),
               "skin_vertices_packed succeeds for cached and uncached poses");
        expect_eq(sc, sr, "skinned stride identical");
        expect(bytes_cached.size() == bytes_ref.size() &&
                   std::memcmp(bytes_cached.data(), bytes_ref.data(), bytes_ref.size()) == 0,
               "shared skeleton cached skinned vertex bytes are bit-identical to uncached");
        expect(stamps[p].valid && stamps[p].bone_world_vers.size() == 4, "world stamp populated on cache hit");
        expect(check_skin_bones_unchanged(*meshes[p], *parts[p], 0, root_wver, &tcache, stamps[p]),
               "world stamp populated from cache hit validates unchanged");
    }

    // Mutate bone 2 -> must invalidate bone cache on next pass and produce bit-identical updated pose.
    bones[2]->set_local_rotation(quat_axis_angle({1, 0, 0}, -1.2f));
    tcache.begin_pass(true, 101);
    const uint32_t root_slot2 = tcache.resolve_idx(root);
    const Matrix4 root_world2 = tcache.world_at(root_slot2);
    const uint32_t root_wver2 = tcache.world_ver_at(root_slot2);
    SkinBonePoses after_cached, after_ref;
    expect(compute_skin_bone_poses(*meshes[1], *parts[1], root_world2, after_cached, &tcache, 0, root_wver2, nullptr),
           "post-mutation cached compute_skin_bone_poses succeeds");
    reset_skin_frame_cache_stats_for_test();
    expect(compute_skin_bone_poses(*meshes[1], *parts[1], root_world2, after_ref, &tcache, 0, 0u, nullptr),
           "post-mutation uncached reference succeeds");
    expect(after_cached.matches(after_ref, 0.0f), "post-mutation cached pose is bit-identical to uncached");
    expect(!after_cached.matches(cached_poses[1], 0.0f), "post-mutation pose reflects updated bone 2");

    for (int p = 0; p < 3; ++p) {
        retire_object(parts[p]);
        retire_object(meshes[p]);
    }
    for (int i = 0; i < 4; ++i) retire_object(bones[i]);
    retire_object(root);
    flush_graveyard();
}

// Regression test for PackedSkinCache multi-core race: concurrent independent sparse rigs in
// detail::prepare_skin_poses(..., pack_palette=true) must resolve PackedSkin on the main thread
// before FrameWorkers::dispatch and perform ZERO global packed_skin_cache() lookups on workers.
void test_parallel_sparse_palette_packing_no_cache_race() {
    constexpr int kRigs = 6;
    struct SparseRig {
        GameObject* root_go = nullptr;
        Transform* root = nullptr;
        Transform* bones[4] = {};
        Mesh* mesh = nullptr;
        SkinnedMeshRenderer* smr = nullptr;
        std::vector<Vector4> palette;
        detail::SkinPoseJob job;
    };
    std::vector<SparseRig> rigs(kRigs);
    for (int r = 0; r < kRigs; ++r) {
        auto& rig = rigs[r];
        rig.root_go = new GameObject();
        rig.root = new Transform();
        rig.root_go->add_component(rig.root);
        rig.root->set_local_position({float(r) * 5.0f, 0.0f, 0.0f});
        for (int b = 0; b < 4; ++b) {
            auto* bgo = new GameObject();
            rig.bones[b] = new Transform();
            bgo->add_component(rig.bones[b]);
            rig.bones[b]->set_parent(b == 0 ? rig.root : rig.bones[b - 1], false);
            rig.bones[b]->set_local_position({0.5f * float(b + 1), 0.1f * float(r + 1), 0.0f});
            rig.bones[b]->set_local_rotation(quat_axis_angle({0, 1, 0}, 0.2f * float(b + r + 1)));
        }
        rig.mesh = new Mesh();
        // 2 vertices weighted ONLY to bones 0 and 2 (bones 1 and 3 unused -> sparse!).
        const Vector3 pos[2] = {{0, 0, 0}, {1, 0, 0}};
        const Vector3 nrm[2] = {{0, 0, 1}, {0, 0, 1}};
        const Vector4 wt[2] = {{1, 0, 0, 0}, {0.4f, 0.6f, 0, 0}};
        const uint32_t bi[8] = {0, 0, 0, 0, 0, 2, 0, 0};
        rig.mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 2, true);
        rig.mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 2, false);
        rig.mesh->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(wt), 2, false);
        rig.mesh->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bi), 2, false);
        rig.mesh->set_submesh_count(1);
        const uint32_t idx[3] = {0, 1, 0};
        rig.mesh->set_indices(0, 0, idx, 3, true, 0);
        std::vector<Matrix4> binds(4, Matrix4::identity());
        rig.mesh->set_bind_poses(std::move(binds));

        rig.smr = new SkinnedMeshRenderer();
        rig.smr->mesh_id = rig.mesh->instance_id;
        rig.smr->root_bone_id = rig.root->instance_id;
        rig.smr->bone_ids = {rig.bones[0]->instance_id, rig.bones[1]->instance_id,
                             rig.bones[2]->instance_id, rig.bones[3]->instance_id};
        rig.root_go->add_component(rig.smr);
    }

    detail::set_parallel_skin_for_test(1);
    const uint64_t worker_lookups_before = detail::packed_skin_worker_lookups_for_test();
    detail::TransformWorldCache tcache;

    for (int iter = 0; iter < 4; ++iter) {
        tcache.begin_pass(true, uint32_t(200 + iter));
        std::vector<detail::SkinPoseJob*> ptrs;
        for (int r = 0; r < kRigs; ++r) {
            auto& rig = rigs[r];
            rig.bones[2]->set_local_position({1.0f + 0.25f * float(iter), float(r), 0.0f});
            const uint32_t rslot = tcache.resolve_idx(rig.root);
            rig.job = {};
            rig.job.skin = rig.smr;
            rig.job.mesh = rig.mesh;
            rig.job.world = tcache.world_at(rslot);
            rig.job.root_world_ver = tcache.world_ver_at(rslot);
            rig.job.skip_normals = true;
            rig.job.pack_palette = true;
            rig.job.allow_scaled_palette = true;
            rig.job.palette_rows = &rig.palette;
            ptrs.push_back(&rig.job);
        }
        detail::prepare_skin_poses(ptrs.data(), ptrs.size(), &tcache);
        expect_eq(detail::skin_pose_groups_for_test(), size_t(kRigs),
                  "parallel sparse palette: all independent rigs dispatched as separate groups");
        for (int r = 0; r < kRigs; ++r) {
            auto& rig = rigs[r];
            expect(rig.job.success && rig.job.poses.sparse && rig.job.palette_ok,
                   "parallel sparse palette: sparse rig packed successfully");
            expect_eq(rig.palette.size(), size_t(12), "parallel sparse palette: 4 bones x 3 rows");
            // Reference serial pack must match bit-for-bit, and unused bones 1 & 3 must be zero.
            std::vector<Vector4> ref_rows;
            bool ref_scaled = false;
            expect(pack_skin_palette(*rig.mesh, rig.job.poses, ref_rows, &ref_scaled),
                   "parallel sparse palette: serial reference pack succeeds");
            expect(ref_scaled == rig.job.palette_needs_scaled && ref_rows.size() == rig.palette.size() &&
                       std::memcmp(ref_rows.data(), rig.palette.data(), ref_rows.size() * sizeof(Vector4)) == 0,
                   "parallel sparse palette: worker palette matches serial reference bit-for-bit");
            for (int u : {1, 3}) {
                for (int row = 0; row < 3; ++row) {
                    const Vector4& v = rig.palette[size_t(u * 3 + row)];
                    expect(v.x == 0.0f && v.y == 0.0f && v.z == 0.0f && v.w == 0.0f,
                           "parallel sparse palette: unused bone slot zeroed");
                }
            }
        }
    }
    expect_eq(detail::packed_skin_worker_lookups_for_test(), worker_lookups_before,
              "parallel sparse palette: ZERO global PackedSkinCache lookups from worker threads");
    detail::set_parallel_skin_for_test(-1);

    for (auto& rig : rigs) {
        retire_object(rig.smr);
        retire_object(rig.mesh);
        for (int b = 0; b < 4; ++b) {
            retire_object(rig.bones[b]->game_object);
            retire_object(rig.bones[b]);
        }
        retire_object(rig.root_go);
        retire_object(rig.root);
    }
    flush_graveyard();
}

void test_incremental_local_rig_and_palette_pack() {
    // Verify incremental LocalRig/LocalPlan dirty-node caching, multi-part LPT dispatch, and
    // single-pass pack_skin_palette() across:
    //  1) Partial rig motion (moving only leaf bone 3 leaves bones 0..2 cached and bit-exact),
    //  2) Ancestor motion (moving bone 1 propagates dirty local_rev to bones 2..3),
    //  3) Multi-part shared rig (2 meshes on same root) + a second smaller rig dispatched together,
    //  4) Single-pass pack_skin_palette() with uniform scale, mixed uniform scales (needs_scaled),
    //     non-uniform scale rejection, and NaN rejection.
    auto* go_a = new GameObject();
    auto* root_a = new Transform();
    go_a->add_component(root_a);
    root_a->set_local_position({2.0f, -1.0f, 3.0f});
    root_a->set_local_rotation(quat_axis_angle({0, 1, 0}, 0.5f));

    Transform* ba[4];
    for (int i = 0; i < 4; ++i) {
        ba[i] = new Transform();
        ba[i]->set_parent(i == 0 ? root_a : ba[i - 1], false);
        ba[i]->set_local_position({0.4f * float(i + 1), 0.1f, -0.2f});
        ba[i]->set_local_rotation(quat_axis_angle({0, 0, 1}, 0.2f * float(i + 1)));
    }

    auto* go_b = new GameObject();
    auto* root_b = new Transform();
    go_b->add_component(root_b);
    auto* bb0 = new Transform();
    bb0->set_parent(root_b, false);
    bb0->set_local_position({0.0f, 1.0f, 0.0f});

    auto make_mesh_n = [](size_t nb, float scale_bind) {
        auto* m = new Mesh();
        std::vector<Vector3> pos(nb), nrm(nb, {0, 1, 0});
        std::vector<Vector4> wt(nb, {1, 0, 0, 0});
        std::vector<uint32_t> bi(nb * 4, 0);
        std::vector<Matrix4> binds(nb);
        for (size_t i = 0; i < nb; ++i) {
            pos[i] = {float(i), 0, 0};
            bi[i * 4] = uint32_t(i);
            if (nb >= 3 && i == 2) {
                // Blend bones 1 and 2 on vertex 2 so scaling bone 2 spans a shared influence group.
                wt[i] = {0.5f, 0.5f, 0, 0};
                bi[i * 4 + 0] = 1;
                bi[i * 4 + 1] = 2;
            }
            binds[i] = Matrix4::trs({-0.1f * float(i), 0, 0}, Quaternion{0, 0, 0, 1},
                                    {scale_bind, scale_bind, scale_bind});
        }
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), nb, true);
        m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm.data()), nb, false);
        m->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(wt.data()), nb, false);
        m->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bi.data()), nb, false);
        m->set_bind_poses(binds);
        const uint32_t idx[3] = {0, nb > 1 ? 1u : 0u, nb > 2 ? 2u : 0u};
        m->set_indices(0, 0, idx, 3, true, 0);
        return m;
    };

    Mesh* ma0 = make_mesh_n(4, 1.0f);
    Mesh* ma1 = make_mesh_n(4, 1.0f);
    Mesh* mb0 = make_mesh_n(1, 1.0f);

    auto* sa0 = new SkinnedMeshRenderer();
    go_a->add_component(sa0);
    sa0->mesh_id = ma0->instance_id;
    sa0->bone_ids = {ba[0]->instance_id, ba[1]->instance_id, ba[2]->instance_id, ba[3]->instance_id};

    auto* sa1 = new SkinnedMeshRenderer();
    go_a->add_component(sa1);
    sa1->mesh_id = ma1->instance_id;
    sa1->bone_ids = sa0->bone_ids;

    auto* sb0 = new SkinnedMeshRenderer();
    go_b->add_component(sb0);
    sb0->mesh_id = mb0->instance_id;
    sb0->bone_ids = {bb0->instance_id};

    auto* ref_go_a = new GameObject();
    auto* ref_root_a = new Transform();
    ref_go_a->add_component(ref_root_a);
    Transform* ref_ba[4];
    for (int i = 0; i < 4; ++i) {
        ref_ba[i] = new Transform();
        ref_ba[i]->set_parent(i == 0 ? ref_root_a : ref_ba[i - 1], false);
    }
    auto* ref_go_b = new GameObject();
    auto* ref_root_b = new Transform();
    ref_go_b->add_component(ref_root_b);
    auto* ref_bb0 = new Transform();
    ref_bb0->set_parent(ref_root_b, false);
    auto sync_ref_rig = [&]() {
        auto copy_trs = [](const Transform* src, Transform* dst) {
            dst->local_position = src->local_position;
            dst->local_rotation = src->local_rotation;
            dst->local_scale = src->local_scale;
            dst->mark_transform_changed();
        };
        copy_trs(root_a, ref_root_a);
        for (int i = 0; i < 4; ++i) copy_trs(ba[i], ref_ba[i]);
        copy_trs(root_b, ref_root_b);
        copy_trs(bb0, ref_bb0);
    };

    detail::TransformWorldCache tcache(false);
    auto verify_batch = [&](uint32_t pass, const char* label) {
        sync_ref_rig();
        tcache.begin_pass(true, pass);
        const uint32_t slot_a = tcache.resolve_idx(root_a);
        const uint32_t slot_b = tcache.resolve_idx(root_b);
        const uint32_t rslot_a = tcache.resolve_idx(ref_root_a);
        const uint32_t rslot_b = tcache.resolve_idx(ref_root_b);
        detail::SkinPoseJob jobs[3];
        std::vector<Vector4> rows[3];
        const SkinnedMeshRenderer* skins[3] = {sb0, sa0, sa1};
        const Mesh* meshes[3] = {mb0, ma0, ma1};
        const uint32_t slots[3] = {slot_b, slot_a, slot_a};
        GameObject* ref_gos[3] = {ref_go_b, ref_go_a, ref_go_a};
        const uint32_t rslots[3] = {rslot_b, rslot_a, rslot_a};
        detail::SkinPoseJob* ptrs[3] = {&jobs[0], &jobs[1], &jobs[2]};
        for (int k = 0; k < 3; ++k) {
            jobs[k].skin = skins[k];
            jobs[k].mesh = meshes[k];
            jobs[k].world = tcache.world_at(slots[k]);
            jobs[k].root_world_ver = tcache.world_ver_at(slots[k]);
            jobs[k].skip_normals = true;
            jobs[k].pack_palette = true;
            jobs[k].allow_scaled_palette = true;
            jobs[k].palette_rows = &rows[k];
        }
        detail::prepare_skin_poses(ptrs, 3, &tcache);
        expect_eq(detail::skin_pose_groups_for_test(), size_t(2), label);
        for (int k = 0; k < 3; ++k) {
            expect(jobs[k].success && jobs[k].palette_ok, label);
            expect(jobs[k].poses.all_affine_row3, label);
            // Evaluate a truly independent, freshly built LocalRig/LocalPlan on the twin hierarchy
            // (zero rig sharing) and verify BYTE-FOR-BYTE equality of poses, valid flags, and all_affine_row3.
            SkinnedMeshRenderer fresh_skin;
            fresh_skin.game_object = ref_gos[k];
            fresh_skin.mesh_id = meshes[k]->instance_id;
            if (k == 0) fresh_skin.bone_ids = {ref_bb0->instance_id};
            else fresh_skin.bone_ids = {ref_ba[0]->instance_id, ref_ba[1]->instance_id,
                                        ref_ba[2]->instance_id, ref_ba[3]->instance_id};
            forget_skinned_renderer_cache(&fresh_skin);
            SkinBonePoses fresh_poses;
            expect(compute_skin_bone_poses(*meshes[k], fresh_skin, tcache.world_at(rslots[k]), fresh_poses, &tcache, 0,
                                           tcache.world_ver_at(rslots[k]), nullptr),
                   label);
            forget_skinned_renderer_cache(&fresh_skin);
            expect(jobs[k].poses.all_affine_row3 == fresh_poses.all_affine_row3, label);
            expect(jobs[k].poses.valid == fresh_poses.valid, label);
            expect(jobs[k].poses.poses.size() == fresh_poses.poses.size() &&
                       std::memcmp(jobs[k].poses.poses.data(), fresh_poses.poses.data(),
                                   jobs[k].poses.poses.size() * sizeof(Matrix4)) == 0,
                   label);
        }
    };

    verify_batch(200, "incremental local rig: initial batch");
    // Move ONLY leaf bone ba[3]: ba[0..2] reuse cached local & output poses; ba[3] updates.
    ba[3]->set_local_rotation(quat_axis_angle({1, 0, 0}, 0.9f));
    verify_batch(201, "incremental local rig: leaf bone move");
    // Move mid-chain bone ba[1]: must propagate local_rev invalidation to ba[2] and ba[3].
    ba[1]->set_local_position({0.9f, -0.3f, 0.5f});
    verify_batch(202, "incremental local rig: ancestor bone move propagates");
    // Distinct uniform scale on bone 2 triggers palette_needs_scaled = true cleanly.
    ba[2]->local_scale = {2.0f, 2.0f, 2.0f};
    ba[2]->mark_transform_changed();
    {
        tcache.begin_pass(true, 203);
        const uint32_t slot_a = tcache.resolve_idx(root_a);
        detail::SkinPoseJob job;
        std::vector<Vector4> rows;
        job.skin = sa0;
        job.mesh = ma0;
        job.world = tcache.world_at(slot_a);
        job.root_world_ver = tcache.world_ver_at(slot_a);
        job.skip_normals = true;
        job.pack_palette = true;
        job.allow_scaled_palette = true;
        job.palette_rows = &rows;
        detail::SkinPoseJob* ptr = &job;
        detail::prepare_skin_poses(&ptr, 1, &tcache);
        expect(job.success && job.palette_ok && job.palette_needs_scaled && job.poses.all_affine_row3,
               "single-pass pack_skin_palette: distinct uniform scale sets needs_scaled");
        // Disallowing scaled palette must reject mixed uniform scales cleanly.
        std::vector<Vector4> rows_strict;
        expect(!pack_skin_palette(*ma0, job.poses, rows_strict, nullptr),
               "single-pass pack_skin_palette: strict mode rejects mixed uniform scales");
    }
    // Mirrored (negative uniform scale) bone must be accepted with needs_scaled = true.
    ba[2]->local_scale = {-1.5f, -1.5f, -1.5f};
    ba[2]->mark_transform_changed();
    {
        tcache.begin_pass(true, 204);
        const uint32_t slot_a = tcache.resolve_idx(root_a);
        SkinBonePoses poses;
        expect(compute_skin_bone_poses(*ma0, *sa0, tcache.world_at(slot_a), poses, &tcache, 0,
                                       tcache.world_ver_at(slot_a), nullptr),
               "incremental local rig: mirrored bone pose computes");
        expect(poses.all_affine_row3, "incremental local rig: mirrored bone preserves all_affine_row3");
        std::vector<Vector4> rows;
        bool scaled = false;
        expect(pack_skin_palette(*ma0, poses, rows, &scaled) && scaled,
               "single-pass pack_skin_palette: accepts mirrored uniform negative scale with needs_scaled");
        expect(!pack_skin_palette(*ma0, poses, rows, nullptr),
               "single-pass pack_skin_palette: strict mode rejects mirrored distinct scale");
    }
    // Non-uniform scale must be rejected even with allow_scaled_palette = true.
    ba[2]->local_scale = {2.0f, 1.0f, 1.0f};
    ba[2]->mark_transform_changed();
    {
        tcache.begin_pass(true, 205);
        const uint32_t slot_a = tcache.resolve_idx(root_a);
        SkinBonePoses poses;
        expect(compute_skin_bone_poses(*ma0, *sa0, tcache.world_at(slot_a), poses, &tcache, 0,
                                       tcache.world_ver_at(slot_a), nullptr),
               "incremental local rig: non-uniform scale pose computes");
        std::vector<Vector4> rows;
        bool scaled = false;
        expect(!pack_skin_palette(*ma0, poses, rows, &scaled),
               "single-pass pack_skin_palette: rejects non-uniform scale");

        // NaN, +Inf, and non-affine row-3 rejection (testing both all_affine_row3=true and false).
        ba[2]->local_scale = {1.0f, 1.0f, 1.0f};
        ba[2]->mark_transform_changed();
        tcache.begin_pass(true, 206);
        const uint32_t slot_ok = tcache.resolve_idx(root_a);
        SkinBonePoses base_poses;
        expect(compute_skin_bone_poses(*ma0, *sa0, tcache.world_at(slot_ok), base_poses, &tcache, 0,
                                       tcache.world_ver_at(slot_ok), nullptr) &&
                   base_poses.all_affine_row3,
               "incremental local rig: clean pose has all_affine_row3=true");
        for (bool affine_flag : {true, false}) {
            SkinBonePoses p_nan = base_poses;
            p_nan.all_affine_row3 = affine_flag;
            p_nan.poses[1].m[12] = std::numeric_limits<float>::quiet_NaN();
            expect(!pack_skin_palette(*ma0, p_nan, rows, &scaled),
                   "single-pass pack_skin_palette: rejects NaN translation");

            SkinBonePoses p_inf = base_poses;
            p_inf.all_affine_row3 = affine_flag;
            p_inf.poses[1].m[0] = std::numeric_limits<float>::infinity();
            expect(!pack_skin_palette(*ma0, p_inf, rows, &scaled),
                   "single-pass pack_skin_palette: rejects +Inf matrix element");
        }
        SkinBonePoses p_bad_row3 = base_poses;
        p_bad_row3.all_affine_row3 = false;
        p_bad_row3.poses[0].m[3] = 0.25f;
        expect(!pack_skin_palette(*ma0, p_bad_row3, rows, &scaled),
               "single-pass pack_skin_palette: rejects non-affine row 3 when all_affine_row3=false");
    }
    // Sparse multi-rig palette: mesh referencing only bones {0, 2} (bone 1 unused) dispatched
    // alongside rig B -> verify palette_ok, zeroed unused slot 1, and byte-for-byte fresh parity.
    {
        auto* m_sparse = new Mesh();
        const Vector3 pos[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        const Vector3 nrm[3] = {{0, 1, 0}, {0, 1, 0}, {0, 1, 0}};
        const Vector4 wt[3] = {{1, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 0, 0}};
        const uint32_t bi[3][4] = {{0, 0, 0, 0}, {2, 0, 0, 0}, {0, 0, 0, 0}};
        m_sparse->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
        m_sparse->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 3, false);
        m_sparse->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(wt), 3, false);
        m_sparse->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bi), 3, false);
        m_sparse->set_bind_poses({Matrix4::identity(), Matrix4::identity(), Matrix4::identity(), Matrix4::identity()});
        const uint32_t idx[3] = {0, 1, 2};
        m_sparse->set_indices(0, 0, idx, 3, true, 0);

        auto* s_sparse = new SkinnedMeshRenderer();
        go_a->add_component(s_sparse);
        s_sparse->mesh_id = m_sparse->instance_id;
        s_sparse->bone_ids = sa0->bone_ids;

        tcache.begin_pass(true, 207);
        const uint32_t slot_a = tcache.resolve_idx(root_a);
        const uint32_t slot_b = tcache.resolve_idx(root_b);
        detail::SkinPoseJob sjobs[2];
        std::vector<Vector4> srows[2];
        sjobs[0].skin = sb0; sjobs[0].mesh = mb0; sjobs[0].world = tcache.world_at(slot_b);
        sjobs[0].root_world_ver = tcache.world_ver_at(slot_b); sjobs[0].skip_normals = true;
        sjobs[0].pack_palette = true; sjobs[0].allow_scaled_palette = true; sjobs[0].palette_rows = &srows[0];
        sjobs[1].skin = s_sparse; sjobs[1].mesh = m_sparse; sjobs[1].world = tcache.world_at(slot_a);
        sjobs[1].root_world_ver = tcache.world_ver_at(slot_a); sjobs[1].skip_normals = true;
        sjobs[1].pack_palette = true; sjobs[1].allow_scaled_palette = true; sjobs[1].palette_rows = &srows[1];
        detail::SkinPoseJob* sptrs[2] = {&sjobs[0], &sjobs[1]};
        detail::prepare_skin_poses(sptrs, 2, &tcache);
        expect(sjobs[0].success && sjobs[0].palette_ok && sjobs[1].success && sjobs[1].palette_ok,
               "sparse multi-rig palette: batch prepare_skin_poses succeeds");
        expect(sjobs[1].poses.sparse && sjobs[1].poses.all_affine_row3 &&
                   sjobs[1].poses.valid[0] == 1 && sjobs[1].poses.valid[1] == 0 && sjobs[1].poses.valid[2] == 1 &&
                   sjobs[1].poses.valid[3] == 0,
               "sparse multi-rig palette: sparse valid mask preserves bone indices");
        expect(srows[1].size() == 12 &&
                   srows[1][3].x == 0.f && srows[1][3].y == 0.f && srows[1][3].z == 0.f && srows[1][3].w == 0.f &&
                   srows[1][4].x == 0.f && srows[1][5].x == 0.f,
               "sparse multi-rig palette: unused bone slot 1 palette rows zeroed");
        // Verify byte-for-byte against fresh rebuild on twin hierarchy after moving bone 2.
        ba[2]->set_local_position({0.75f, 0.2f, -0.4f});
        sync_ref_rig();
        tcache.begin_pass(true, 208);
        const uint32_t slot_a2 = tcache.resolve_idx(root_a);
        const uint32_t rslot_a2 = tcache.resolve_idx(ref_root_a);
        sjobs[1].world = tcache.world_at(slot_a2);
        sjobs[1].root_world_ver = tcache.world_ver_at(slot_a2);
        detail::SkinPoseJob* one = &sjobs[1];
        detail::prepare_skin_poses(&one, 1, &tcache);
        SkinnedMeshRenderer fresh_sparse;
        fresh_sparse.game_object = ref_go_a;
        fresh_sparse.mesh_id = m_sparse->instance_id;
        fresh_sparse.bone_ids = {ref_ba[0]->instance_id, ref_ba[1]->instance_id,
                                 ref_ba[2]->instance_id, ref_ba[3]->instance_id};
        forget_skinned_renderer_cache(&fresh_sparse);
        SkinBonePoses fresh_sp_poses;
        expect(compute_skin_bone_poses(*m_sparse, fresh_sparse, tcache.world_at(rslot_a2), fresh_sp_poses, &tcache, 0,
                                       tcache.world_ver_at(rslot_a2), nullptr),
               "sparse multi-rig palette: fresh rebuild succeeds");
        forget_skinned_renderer_cache(&fresh_sparse);
        expect(sjobs[1].poses.valid == fresh_sp_poses.valid &&
                   sjobs[1].poses.all_affine_row3 == fresh_sp_poses.all_affine_row3 &&
                   std::memcmp(&sjobs[1].poses.poses[0], &fresh_sp_poses.poses[0], sizeof(Matrix4)) == 0 &&
                   std::memcmp(&sjobs[1].poses.poses[2], &fresh_sp_poses.poses[2], sizeof(Matrix4)) == 0,
               "sparse multi-rig palette: cached poses match freshly rebuilt poses byte-for-byte");

        retire_object(m_sparse);
    }

    retire_object(ma0);
    retire_object(ma1);
    retire_object(mb0);
    for (int i = 0; i < 4; ++i) {
        retire_object(ba[i]);
        retire_object(ref_ba[i]);
    }
    retire_object(bb0);
    retire_object(ref_bb0);
    retire_object(go_a);
    retire_object(go_b);
    retire_object(ref_go_a);
    retire_object(ref_go_b);
    flush_graveyard();
}

void test_palette_min_max_range_and_worker_skin_groups() {
    // 1) Connected group with bone scales whose squared lengths are {1.0, 0.99992, 1.00008}:
    //    each bone is within 1e-4 of bone 0, yet max - min = 1.6e-4 > 1e-4 * min, so unscaled
    //    palette packing MUST reject it (and scaled packing MUST set needs_scaled = true) in
    //    BOTH pack_skin_palette() and worker prepare_skin_poses().
    {
        auto* mesh = new Mesh();
        const Vector3 pos[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        const Vector3 nrm[3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        const uint32_t idx[12] = {0, 1, 2, 0, 0, 1, 2, 0, 0, 1, 2, 0};
        const float wt[12] = {0.4f, 0.3f, 0.3f, 0.0f, 0.4f, 0.3f, 0.3f, 0.0f, 0.4f, 0.3f, 0.3f, 0.0f};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3);
        mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 3);
        mesh->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(wt), 3);
        mesh->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(idx), 3);
        mesh->set_bind_poses({Matrix4::identity(), Matrix4::identity(), Matrix4::identity()});

        const float s0 = 1.0f;
        const float s1 = std::sqrt(0.99992f);
        const float s2 = std::sqrt(1.00008f);

        SkinBonePoses poses;
        poses.poses = {Matrix4::scale(s0, s0, s0), Matrix4::scale(s1, s1, s1), Matrix4::scale(s2, s2, s2)};
        poses.valid = {1, 1, 1};
        poses.all_affine_row3 = true;

        std::vector<Vector4> rows;
        expect(!pack_skin_palette(*mesh, poses, rows, true, nullptr),
               "palette min..max range: connected {1.0, 0.99992, 1.00008} rejected without scaled shader");
        bool needs_scaled = false;
        expect(pack_skin_palette(*mesh, poses, rows, true, &needs_scaled) && needs_scaled,
               "palette min..max range: connected {1.0, 0.99992, 1.00008} requires needs_scaled=true");

        // Same test through worker prepare_skin_poses() with two rigs so FrameWorkers runs in parallel.
        auto make_rig = [&](float sx0, float sx1, float sx2, GameObject*& out_go, std::vector<Transform*>& out_bones,
                            SkinnedMeshRenderer& out_skin) {
            out_go = new GameObject();
            auto* root = new Transform();
            out_go->add_component(root);
            out_bones.clear();
            const float sc[3] = {sx0, sx1, sx2};
            for (int b = 0; b < 3; ++b) {
                auto* bt = new Transform();
                bt->set_parent(root, false);
                bt->local_scale = {sc[b], sc[b], sc[b]};
                out_bones.push_back(bt);
            }
            out_skin.game_object = out_go;
            out_skin.mesh_id = mesh->instance_id;
            out_skin.root_bone_id = root->instance_id;
            out_skin.bone_ids = {out_bones[0]->instance_id, out_bones[1]->instance_id, out_bones[2]->instance_id};
        };
        GameObject *go0 = nullptr, *go1 = nullptr;
        std::vector<Transform*> b0, b1;
        SkinnedMeshRenderer sk0, sk1;
        make_rig(s0, s1, s2, go0, b0, sk0);
        make_rig(s0, s1, s2, go1, b1, sk1);

        detail::set_parallel_skin_for_test(1);
        detail::TransformWorldCache tcache(false);
        tcache.begin_pass(false, 401);
        const uint32_t sl0 = tcache.resolve_idx(go0->transform());
        const uint32_t sl1 = tcache.resolve_idx(go1->transform());

        std::vector<Vector4> r0, r1;
        detail::SkinPoseJob j0{}, j1{};
        j0.mesh = j1.mesh = mesh;
        j0.skin = &sk0;
        j1.skin = &sk1;
        j0.world = tcache.world_at(sl0);
        j1.world = tcache.world_at(sl1);
        j0.root_world_ver = tcache.world_ver_at(sl0);
        j1.root_world_ver = tcache.world_ver_at(sl1);
        j0.pack_palette = j1.pack_palette = true;
        j0.allow_scaled_palette = false;
        j1.allow_scaled_palette = true;
        j0.palette_rows = &r0;
        j1.palette_rows = &r1;
        detail::SkinPoseJob* list[2] = {&j0, &j1};
        detail::prepare_skin_poses(list, 2, &tcache);
        expect(j0.success && !j0.palette_ok,
               "worker palette min..max range: connected {1.0, 0.99992, 1.00008} rejected when allow_scaled=false");
        expect(j1.success && j1.palette_ok && j1.palette_needs_scaled,
               "worker palette min..max range: connected {1.0, 0.99992, 1.00008} sets palette_needs_scaled=true");

        detail::set_parallel_skin_for_test(-1);
        forget_skinned_renderer_cache(&sk0);
        forget_skinned_renderer_cache(&sk1);
        for (Transform* t : b0) retire_object(t);
        for (Transform* t : b1) retire_object(t);
        retire_object(go0);
        retire_object(go1);
        retire_object(mesh);
        flush_graveyard();
    }

    // 2) Disjoint SkinGroups in worker prepare_skin_poses(): bone 0 (scale 1.0) and bone 1 (scale 2.0)
    //    never share a vertex, so worker packing MUST succeed with palette_needs_scaled == false even when
    //    allow_scaled_palette is false (and must NOT unnecessarily set palette_needs_scaled when true).
    {
        auto* mesh = new Mesh();
        const Vector3 pos[2] = {{0, 0, 0}, {1, 0, 0}};
        const Vector3 nrm[2] = {{0, 0, 1}, {0, 0, 1}};
        const uint32_t idx[4] = {0, 0, 1, 0};
        const float wt[4] = {1.0f, 0.0f, 1.0f, 0.0f};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 2);
        mesh->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 2);
        mesh->set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(wt), 2);
        mesh->set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(idx), 2);
        mesh->set_bind_poses({Matrix4::identity(), Matrix4::identity()});

        auto make_disjoint_rig = [&](GameObject*& out_go, Transform*& b0, Transform*& b1,
                                     SkinnedMeshRenderer& out_skin) {
            out_go = new GameObject();
            auto* root = new Transform();
            out_go->add_component(root);
            b0 = new Transform();
            b0->set_parent(root, false);
            b0->local_scale = {1.0f, 1.0f, 1.0f};
            b1 = new Transform();
            b1->set_parent(root, false);
            b1->local_scale = {2.0f, 2.0f, 2.0f};
            out_skin.game_object = out_go;
            out_skin.mesh_id = mesh->instance_id;
            out_skin.root_bone_id = root->instance_id;
            out_skin.bone_ids = {b0->instance_id, b1->instance_id};
        };
        GameObject *go0 = nullptr, *go1 = nullptr;
        Transform *b00 = nullptr, *b01 = nullptr, *b10 = nullptr, *b11 = nullptr;
        SkinnedMeshRenderer sk0, sk1;
        make_disjoint_rig(go0, b00, b01, sk0);
        make_disjoint_rig(go1, b10, b11, sk1);

        detail::set_parallel_skin_for_test(1);
        detail::TransformWorldCache tcache(false);
        tcache.begin_pass(false, 402);
        const uint32_t sl0 = tcache.resolve_idx(go0->transform());
        const uint32_t sl1 = tcache.resolve_idx(go1->transform());

        std::vector<Vector4> r0, r1;
        detail::SkinPoseJob j0{}, j1{};
        j0.mesh = j1.mesh = mesh;
        j0.skin = &sk0;
        j1.skin = &sk1;
        j0.world = tcache.world_at(sl0);
        j1.world = tcache.world_at(sl1);
        j0.root_world_ver = tcache.world_ver_at(sl0);
        j1.root_world_ver = tcache.world_ver_at(sl1);
        j0.pack_palette = j1.pack_palette = true;
        j0.allow_scaled_palette = false;
        j1.allow_scaled_palette = true;
        j0.palette_rows = &r0;
        j1.palette_rows = &r1;
        detail::SkinPoseJob* list[2] = {&j0, &j1};
        detail::prepare_skin_poses(list, 2, &tcache);
        expect(j0.success && j0.palette_ok && !j0.palette_needs_scaled,
               "worker SkinGroups: disjoint uniform scales (1.0 vs 2.0) pass when allow_scaled=false");
        expect(j1.success && j1.palette_ok && !j1.palette_needs_scaled,
               "worker SkinGroups: disjoint uniform scales keep palette_needs_scaled=false when allow_scaled=true");

        detail::set_parallel_skin_for_test(-1);
        forget_skinned_renderer_cache(&sk0);
        forget_skinned_renderer_cache(&sk1);
        retire_object(b00);
        retire_object(b01);
        retire_object(b10);
        retire_object(b11);
        retire_object(go0);
        retire_object(go1);
        retire_object(mesh);
        flush_graveyard();
    }
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    test_gpu_skin();
    test_gpu_skin_affine();
    test_gpu_skin_groups();
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) benchmark_gpu_skin_groups();
    test_secondary_buffers();
    test_rigid_single_bone_any_k();
    test_skinning_math_parity();
    test_packed_skin_stream_parity();
    test_skin_bone_world_stamp();
    test_local_bone_chain();
    test_local_pose_batch();
    test_sparse_pose_transitions();
    test_bone_ids_hash_cache();
    test_pose_bounds_cache_and_invalidation();
    test_pose_bounds_tcache_and_invalidation();
    test_pose_cache_and_persistent_vb();
    test_parallel_scene_skins();
    test_pose_epsilon_tolerance();
    test_bake_skinned_mesh();
    test_shared_skeleton_frame_pose_cache();
    test_parallel_sparse_palette_packing_no_cache_race();
    test_incremental_local_rig_and_palette_pack();
    test_palette_min_max_range_and_worker_skin_groups();
    return radical::test::summary("skinning");
}
