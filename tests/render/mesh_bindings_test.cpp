// Unity 2020 MeshFilter and Mesh instance calls take managed wrappers, including the Bounds calls.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "bindings/marshal.h"
#include "gfx/device.h"
#include "render/geometry_pool.h"
#include "render/mesh_decode.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::render;
using namespace radical::test;
using bindings::Bounds;
using Obj = Il2CppObject*;

namespace {
struct Array {
    void* data;
    uint32_t length;
    Il2CppArray* managed() { return reinterpret_cast<Il2CppArray*>(this); }
};

void install_fakes() {
    il2cpp::il2cpp_object_get_class = [](Obj) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Obj, void** p, void* v) { *p = v; };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) { return reinterpret_cast<Array*>(a)->data; };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<Array*>(a)->length; };
}

void test_world_bounds() {
    auto bounds = test_icall<void (*)(Obj, Bounds*)>("UnityEngine.Renderer::get_bounds_Injected(UnityEngine.Bounds&)");
    auto contains = test_icall<bool (*)(const Bounds*, const Vector3*)>(
        "UnityEngine.Bounds::Contains_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&)");
    if (!bounds || !contains) return;
    MeshRenderer renderer;
    renderer.set_custom_bounds({-3, 4, 2}, {1, 2, 3});
    intptr_t cached = reinterpret_cast<intptr_t>(&renderer);
    Bounds b{};
    bounds(reinterpret_cast<Obj>(&cached), &b);
    expect(b.center.x == -3 && b.center.y == 4 && b.extents.z == 3, "renderer bounds from a managed wrapper");
    Vector3 low{-4, 2, -1}, high{-2, 6, 5}, outside{-2, 7, 5};
    expect(contains(&b, &low) && contains(&b, &high) && !contains(&b, &outside), "inclusive bounds corners");
    b.extents = {};
    expect(contains(&b, &b.center), "point bounds contain the center");
    b.extents = {1, -1, 2};
    expect(!contains(&b, &b.center), "negative extent excludes the center");
}

void test_filter(Obj mesh) {
    auto shared = test_icall<Obj (*)(Obj)>("UnityEngine.MeshFilter::get_sharedMesh()");
    auto active = test_icall<Obj (*)(Obj)>("UnityEngine.MeshFilter::get_mesh()");
    auto set_shared = test_icall<void (*)(Obj, Obj)>("UnityEngine.MeshFilter::set_sharedMesh(UnityEngine.Mesh)");
    auto set = test_icall<void (*)(Obj, Obj)>("UnityEngine.MeshFilter::set_mesh(UnityEngine.Mesh)");
    if (g_failures) return;

    intptr_t filter_ptr = 0, other_ptr = 0;
    Obj self = reinterpret_cast<Obj>(&filter_ptr), other = reinterpret_cast<Obj>(&other_ptr);
    MeshFilter filter;
    Mesh instance;
    managed::bind_wrapper(&filter, self);
    managed::bind_wrapper(&instance, other);
    expect(!shared(self) && !active(self), "empty filter returns null");
    set_shared(self, mesh);
    expect(shared(self) == mesh && active(self) == mesh, "both getters return the assigned wrapper");
    set(self, other);
    expect(active(self) == other && filter.active_mesh() == &instance, "set_mesh updates the native filter");
    set_shared(self, nullptr);
    expect(!shared(self) && !active(self), "clearing sharedMesh also clears the active instance");
    set(self, mesh);
    expect(shared(self) == mesh, "set_mesh populates an empty filter's shared slot");
}

void test_mesh(Obj self, Mesh& mesh) {
    auto access = test_icall<bool (*)(Obj)>("UnityEngine.Mesh::get_canAccess()");
    auto readable = test_icall<bool (*)(Obj)>("UnityEngine.Mesh::get_isReadable()");
    auto vertices = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::get_vertexCount()");
    auto count = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::get_subMeshCount()");
    auto resize = test_icall<void (*)(Obj, int32_t)>("UnityEngine.Mesh::set_subMeshCount(System.Int32)");
    auto recalc = test_icall<void (*)(Obj, int32_t)>(
        "UnityEngine.Mesh::RecalculateBoundsImpl(UnityEngine.Rendering.MeshUpdateFlags)");
    auto bounds = test_icall<void (*)(Obj, Bounds*)>("UnityEngine.Mesh::get_bounds_Injected(UnityEngine.Bounds&)");
    auto set_bounds = test_icall<void (*)(Obj, const Bounds*)>("UnityEngine.Mesh::set_bounds_Injected(UnityEngine.Bounds&)");
    auto native_bounds = test_icall<void (*)(intptr_t, Bounds*)>(
        "UnityEngine.Mesh::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)");
    auto clear = test_icall<void (*)(Obj, bool)>("UnityEngine.Mesh::ClearImpl(System.Boolean)");
    auto has = test_icall<bool (*)(Obj, int32_t)>(
        "UnityEngine.Mesh::HasVertexAttribute(UnityEngine.Rendering.VertexAttribute)");
    auto set_channel = test_icall<void (*)(Obj, int32_t, int32_t, int32_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetArrayForChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto get_channel = test_icall<void (*)(Obj, int32_t, int32_t, int32_t, Il2CppArray*)>(
        "UnityEngine.Mesh::GetArrayFromChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array)");
    auto set_indices = test_icall<void (*)(Obj, int32_t, int32_t, int32_t, Il2CppArray*, int32_t, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::SetIndicesImpl(System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.Array,System.Int32,System.Int32,System.Boolean,System.Int32)");
    auto indices = test_icall<uint32_t (*)(Obj, int32_t)>("UnityEngine.Mesh::GetIndexCountImpl(System.Int32)");
    auto topology = test_icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Mesh::GetTopologyImpl(System.Int32)");
    if (g_failures) return;

    expect(access(self) && readable(self), "new mesh allows CPU access");
    mesh.readable = false;
    expect(!access(self) && !readable(self), "both getters follow native readability");
    mesh.readable = true;
    resize(self, 2);
    expect(count(self) == 2 && mesh.submesh_count() == 2, "subMeshCount changes native state");
    Bounds input{{1, 2, 3}, {4, 5, 6}}, direct{}, native{};
    set_bounds(self, &input);
    bounds(self, &direct);
    native_bounds(managed::cached_ptr(self), &native);
    expect(!std::memcmp(&input, &direct, sizeof input) && !std::memcmp(&input, &native, sizeof input),
           "both bounds signatures see the same center and extents");

    Vector3 points[] = {{99, 99, 99}, {0, 0, 0}, {4, 6, 8}}, result[2]{};
    Array source{points, 3}, dest{result, 2};
    set_channel(self, 0, 0, 3, source.managed(), 3, 1, 2, 8);  // DontRecalculateBounds
    get_channel(self, 0, 0, 3, dest.managed());
    bounds(self, &direct);
    expect(vertices(self) == 2 && has(self, 0) && !std::memcmp(points + 1, result, sizeof result) &&
               direct.center.x == 1 && direct.extents.z == 6, "position slice round trips and respects update flags");
    recalc(self, 0);
    bounds(self, &direct);
    expect(direct.center.x == 2 && direct.extents.z == 4, "explicit recalculation uses the new positions");
    uint32_t line[] = {99, 0, 1};
    Array elements{line, 3};
    set_indices(self, 1, 3, 1, elements.managed(), 1, 2, true, 0);
    auto index_start = test_icall<uint32_t (*)(Obj, int32_t)>("UnityEngine.Mesh::GetIndexStartImpl(System.Int32)");
    auto base_vertex = test_icall<uint32_t (*)(Obj, int32_t)>("UnityEngine.Mesh::GetBaseVertexImpl(System.Int32)");
    expect(indices(self, 0) == 0 && indices(self, 1) == 2 && topology(self, 1) == 3,
           "index slice populates only the requested line submesh");
    if (index_start && base_vertex) {
        uint32_t tri0[] = {0, 1, 0};
        Array tri0_arr{tri0, 3};
        set_indices(self, 0, 0, 1, tri0_arr.managed(), 0, 3, false, 0);
        set_indices(self, 1, 3, 1, elements.managed(), 1, 2, false, 0);
        expect(index_start(self, 0) == 0 && index_start(self, 1) == 3 && base_vertex(self, 0) == 0,
               "GetIndexStart accumulates preceding submesh index counts");
    }
    // Clear preserves bounds (matching Unity 6000.3).
    Bounds before_clear{};
    bounds(self, &before_clear);
    clear(self, true);
    Bounds after_clear{};
    bounds(self, &after_clear);
    expect(!vertices(self) && count(self) == 1 && has(self, 0) &&
               !std::memcmp(&before_clear, &after_clear, sizeof before_clear),
           "Clear(true) keeps the layout and preserves bounds");
    clear(self, false);
    expect(!has(self, 0), "Clear(false) drops the layout");

    // RecalculateBounds bounds all vertices (including unreferenced), and RecalculateNormals is area-weighted.
    {
        Mesh m;
        const Vector3 v[5] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 4}, {0, 4, 0}};
        const uint32_t tris[6] = {0, 1, 2, 0, 3, 4};
        m.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v), 5, false);
        m.set_indices(0, 0, tris, 3, false, 0);  // only refs 0,1,2
        m.recalculate_bounds();
        expect(m.center.z == 2.0f && m.extents.z == 2.0f, "RecalculateBounds covers unreferenced vertices");
        m.set_indices(0, 0, tris, 6, false, 0);
        m.recalculate_normals();
        std::vector<uint8_t> nbuf;
        expect(m.get_channel(1, gfx::AttribFormat::Float32, 3, nbuf) && nbuf.size() == 5 * 12,
               "RecalculateNormals produces normals for all vertices");
        Vector3 n0{};
        std::memcpy(&n0, nbuf.data(), sizeof n0);
        // Area-weighted sum: (0,0,1) + (-16,0,0) normalized -> x ~ -0.99805, z ~ 0.06238
        expect(n0.x < -0.99f && n0.z > 0.05f && n0.z < 0.07f, "RecalculateNormals uses area-weighted face cross products");
    }
}

void test_float16_channel_conversion() {
    // Halfway ties: normal (+/- (1 + 2^-11)) and subnormal (+/- 2^-25) must round away from zero.
    const float pos[3] = {0.0f, 0.0f, 0.0f};
    const float src[4] = {1.00048828125f, -1.00048828125f, 1.0f / 33554432.0f, -1.0f / 33554432.0f};
    Mesh mesh;
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 1);
    mesh.set_channel(4, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(src), 1);
    std::vector<uint8_t> half_bytes;
    expect(mesh.read_channel(4, gfx::AttribFormat::Float16, 4, half_bytes) && half_bytes.size() == 8,
           "Float32 -> Float16 read_channel produces 4 halfs");
    if (half_bytes.size() != 8) return;
    uint16_t h[4]{};
    std::memcpy(h, half_bytes.data(), sizeof(h));
    expect(h[0] == 0x3C01u && h[1] == 0xBC01u, "normal halfway ties round away from zero");
    expect(h[2] == 0x0001u && h[3] == 0x8001u, "subnormal halfway ties round away from zero");

    // Decode path (unity_math::half_to_float): verify Float16 -> Float32 round-trip for normals & subnormals.
    Mesh decoded;
    decoded.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 1);
    decoded.set_channel(4, gfx::AttribFormat::Float16, 4, half_bytes.data(), 1);
    std::vector<uint8_t> float_bytes;
    expect(decoded.read_channel(4, gfx::AttribFormat::Float32, 4, float_bytes) && float_bytes.size() == 16,
           "Float16 -> Float32 read_channel produces 4 floats");
    if (float_bytes.size() != 16) return;
    float dst[4]{};
    std::memcpy(dst, float_bytes.data(), sizeof(dst));
    expect(dst[0] == 1.0009765625f && dst[1] == -1.0009765625f && dst[2] == 1.0f / 16777216.0f &&
               dst[3] == -1.0f / 16777216.0f,
           "Float16 -> Float32 decodes normal and subnormal values accurately");
}

struct BoneWeight {
    float w0, w1, w2, w3;
    int32_t i0, i1, i2, i3;
};
static_assert(sizeof(BoneWeight) == 32, "BoneWeight layout");

void test_bone_weights_and_bindposes() {
    auto has_bw = test_icall<bool (*)(Obj)>("UnityEngine.Mesh::HasBoneWeights()");
    auto set_bw = test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.Mesh::SetBoneWeightsImpl(UnityEngine.BoneWeight[])");
    auto get_bw_na =
        test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.Mesh::GetBoneWeightsNonAllocImpl(UnityEngine.BoneWeight[])");
    auto get_bw_6000 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::GetBoneWeightsImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto set_bw_6000 = test_icall<void (*)(intptr_t, const bindings::ManagedSpanWrapper*)>(
        "UnityEngine.Mesh::SetBoneWeightsImpl_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto bp_count = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::GetBindposeCount()");
    auto set_bp = test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.Mesh::set_bindposes(UnityEngine.Matrix4x4[])");
    auto get_bp_na =
        test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.Mesh::GetBindposesNonAllocImpl(UnityEngine.Matrix4x4[])");
    auto get_bp_6000 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::get_bindposes_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto set_bp_6000 = test_icall<void (*)(intptr_t, const bindings::ManagedSpanWrapper*)>(
        "UnityEngine.Mesh::set_bindposes_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    if (g_failures) return;

    intptr_t ptr = 0;
    Obj self = reinterpret_cast<Obj>(&ptr);
    Mesh mesh;
    managed::bind_wrapper(&mesh, self);

    const Vector3 pos[2] = {{0, 0, 0}, {1, 2, 3}};
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 2);
    expect(!has_bw(self) && bp_count(self) == 0, "fresh mesh has no bone weights or bindposes");

    // Single-bone rigid mesh with channel 13 (dim=1) only and no channel 12 (as Unity exports 1-bone parts).
    const uint32_t rigid_idx[2] = {3u, 5u};
    mesh.set_channel(13, gfx::AttribFormat::UInt32, 1, reinterpret_cast<const uint8_t*>(rigid_idx), 2);
    expect(has_bw(self), "channel 13 alone reports HasBoneWeights");
    BoneWeight rigid_out[2]{};
    Array rigid_arr{rigid_out, 2};
    get_bw_na(self, rigid_arr.managed());
    expect(rigid_out[0].w0 == 1.0f && rigid_out[0].w1 == 0.0f && rigid_out[0].i0 == 3 &&
               rigid_out[1].w0 == 1.0f && rigid_out[1].i0 == 5,
           "channel 13 dim=1 without channel 12 synthesizes weight0=1.0");

    // Direct Unity 2020 round-trip of 4-bone weights + bindposes.
    BoneWeight bw_in[2] = {
        {0.75f, 0.25f, 0.0f, 0.0f, 1, 2, 0, 0},
        {0.5f, 0.3f, 0.15f, 0.05f, 0, 1, 2, 3},
    };
    Array bw_in_arr{bw_in, 2};
    set_bw(self, bw_in_arr.managed());
    expect(mesh.has_channel(12) && mesh.has_channel(13), "SetBoneWeightsImpl writes channels 12 and 13");
    BoneWeight bw_out[2]{};
    Array bw_out_arr{bw_out, 2};
    get_bw_na(self, bw_out_arr.managed());
    expect(!std::memcmp(bw_in, bw_out, sizeof(bw_in)), "boneWeights direct non-alloc round-trip matches");

    Matrix4 bp_in[2] = {Matrix4::identity(), Matrix4::identity()};
    bp_in[0].m[12] = 1.5f;
    bp_in[1].m[13] = -2.25f;
    Array bp_in_arr{bp_in, 2};
    set_bp(self, bp_in_arr.managed());
    expect(bp_count(self) == 2 && mesh.bind_poses().size() == 2, "set_bindposes stores native bind poses");
    Matrix4 bp_out[2]{};
    Array bp_out_arr{bp_out, 2};
    get_bp_na(self, bp_out_arr.managed());
    expect(!std::memcmp(bp_in, bp_out, sizeof(bp_in)), "bindposes direct non-alloc round-trip matches");

    // Unity 6000 _Injected span/blittable round-trip.
    bindings::ManagedSpanWrapper bw_span{bw_in, 2};
    set_bw_6000(managed::cached_ptr(self), &bw_span);
    bindings::BlittableArrayWrapper bw_ret{};
    get_bw_6000(managed::cached_ptr(self), &bw_ret);
    expect(bw_ret.size == 2 && bw_ret.data != nullptr, "Unity 6000 GetBoneWeightsImpl_Injected returns 2 weights");
    if (bw_ret.data) {
        const auto* owned = static_cast<const bindings::NativeOwnedMemory*>(bw_ret.data);
        expect(!std::memcmp(bw_in, owned->data, sizeof(bw_in)), "Unity 6000 boneWeights payload matches");
        managed::bindings_free(bw_ret.data);
    }

    bindings::ManagedSpanWrapper bp_span{bp_in, 2};
    set_bp_6000(managed::cached_ptr(self), &bp_span);
    bindings::BlittableArrayWrapper bp_ret{};
    get_bp_6000(managed::cached_ptr(self), &bp_ret);
    expect(bp_ret.size == 2 && bp_ret.data != nullptr, "Unity 6000 get_bindposes_Injected returns 2 matrices");
    if (bp_ret.data) {
        const auto* owned = static_cast<const bindings::NativeOwnedMemory*>(bp_ret.data);
        expect(!std::memcmp(bp_in, owned->data, sizeof(bp_in)), "Unity 6000 bindposes payload matches");
        managed::bindings_free(bp_ret.data);
    }

    // Non-readable mesh hides boneWeights and rejects writes.
    mesh.readable = false;
    expect(!has_bw(self), "non-readable mesh hides HasBoneWeights");
    mesh.readable = true;

    // Empty array clears channels 12/13 and bindposes.
    set_bw(self, nullptr);
    set_bp(self, nullptr);
    expect(!has_bw(self) && !mesh.has_channel(12) && !mesh.has_channel(13) && bp_count(self) == 0,
           "null boneWeights and bindposes clear native skin data");
}

struct MockBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct MockDevice final : gfx::Device {
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<MockBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<MockBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<MockBuffer*>(buf)->data.data() + offset, data, size);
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
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

void test_submesh_local_aabb_and_auto_cpu_drop() {
    // 1. SubMesh.localAABB decode & static_batch_bounds
    {
        SerializedMesh s;
        s.vertex_count = 4;
        s.channels.assign(14, {});
        s.channels[0] = {0, 0, uint8_t(gfx::AttribFormat::Float32), 3};
        const Vector3 verts[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
        s.vertex_data.assign(reinterpret_cast<const uint8_t*>(verts),
                             reinterpret_cast<const uint8_t*>(verts) + sizeof(verts));
        const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        s.index_buffer.assign(reinterpret_cast<const uint8_t*>(idx),
                              reinterpret_cast<const uint8_t*>(idx) + sizeof(idx));
        s.submeshes = {
            {0, 3, 0, 0, 0, 3, Vector3{10.f, 20.f, 30.f}, Vector3{1.f, 2.f, 3.f}},
            {6, 3, 0, 0, 0, 4, Vector3{20.f, 20.f, 30.f}, Vector3{2.f, 2.f, 3.f}},
        };
        s.center = {15.f, 20.f, 30.f};
        s.extents = {7.f, 2.f, 3.f};
        Mesh m;
        expect(decode_serialized_mesh(s, &m, nullptr), "localAABB: decode_serialized_mesh succeeds");
        Vector3 c, e;
        expect(m.static_batch_bounds(0, 1, c, e) && c.x == 10.f && e.x == 1.f && e.z == 3.f,
               "localAABB: submesh 0 returns serialized localAABB");
        expect(m.static_batch_bounds(0, 2, c, e) && c.x == 15.5f && e.x == 6.5f,
               "localAABB: multi-submesh union uses serialized submesh localAABBs");
    }

    // 2. Automatic post-upload CPU drop in Mesh::geometry()
    MockDevice dev;
    set_device_for_test(&dev);

    auto make_grid_mesh = [](Mesh& m, int nv, bool readable, int submeshes, bool skinned) {
        std::vector<Vector3> pos(static_cast<size_t>(nv));
        for (int i = 0; i < nv; ++i) pos[size_t(i)] = {float(i), float(i * 2), -float(i)};
        m.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), nv, true);
        if (skinned) {
            std::vector<uint32_t> bi(size_t(nv), 0u);
            m.set_channel(13, gfx::AttribFormat::UInt32, 1, reinterpret_cast<const uint8_t*>(bi.data()), nv, false);
            m.set_bind_poses({Matrix4::identity()});
        }
        m.set_submesh_count(submeshes);
        for (int s = 0; s < submeshes; ++s) {
            const uint32_t tri[3] = {uint32_t((s * 3) % nv), uint32_t((s * 3 + 1) % nv), uint32_t((s * 3 + 2) % nv)};
            m.set_indices(s, 0, tri, 3, false, 0);
        }
        m.readable = readable;
    };

    // 2a. Non-readable >256-vert single-submesh mesh auto-drops CPU data on first geometry() and returns valid GPU data.
    {
        Mesh m;
        make_grid_mesh(m, 300, /*readable=*/false, /*submeshes=*/1, /*skinned=*/false);
        expect(m.has_cpu_data(), "auto-drop: CPU data present before first draw");
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(m.geometry(0, dc, attribs), "auto-drop: first geometry() succeeds");
        expect(!m.has_cpu_data(), "auto-drop: !readable >256-vert non-skinned mesh drops CPU data after GPU upload");
        expect(dc.stream_count == 1 && dc.streams[0].buffer != nullptr && dc.index_buffer != nullptr &&
                   dc.index_count == 3,
               "auto-drop: first geometry() returns live GPU vertex and index spans");
        const auto* vb = static_cast<const MockBuffer*>(dc.streams[0].buffer);
        Vector3 v0{}, v299{};
        if (vb && dc.streams[0].offset + 300 * sizeof(Vector3) <= vb->data.size()) {
            std::memcpy(&v0, vb->data.data() + dc.streams[0].offset, sizeof(Vector3));
            std::memcpy(&v299, vb->data.data() + dc.streams[0].offset + 299 * sizeof(Vector3), sizeof(Vector3));
        }
        expect(v0.x == 0.f && v299.x == 299.f && v299.y == 598.f && v299.z == -299.f,
               "auto-drop: uploaded GPU vertex buffer holds exact positions");
        gfx::DrawCall dc2{};
        gfx::VertexAttrib attribs2[Mesh::kChannels]{};
        expect(m.geometry(0, dc2, attribs2) && dc2.streams[0].buffer == dc.streams[0].buffer &&
                   dc2.streams[0].offset == dc.streams[0].offset && dc2.index_buffer == dc.index_buffer,
               "auto-drop: subsequent geometry() hits geo_cache with identical live GPU spans");
    }

    // 2b. Non-readable >256-vert multi-submesh mesh preserves packed_ib across auto-drop.
    {
        Mesh m;
        make_grid_mesh(m, 300, /*readable=*/false, /*submeshes=*/3, /*skinned=*/false);
        const int subs[3] = {0, 1, 2};
        gfx::DrawCall base{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        std::vector<gfx::DrawIndexRange> ranges;
        expect(m.gather_packed_submesh_runs(subs, 3, base, attribs, ranges) && ranges.size() == 1 &&
                   ranges[0].index_count == 9,
               "auto-drop multi-submesh: gather_packed_submesh_runs coalesces 3 submeshes");
        expect(!m.has_cpu_data(), "auto-drop multi-submesh: CPU data dropped after packed IB + VB upload");
        gfx::DrawCall dc2{};
        expect(m.geometry(2, dc2, attribs) && dc2.index_buffer == base.index_buffer && dc2.index_count == 3,
               "auto-drop multi-submesh: later submesh draw uses preserved packed IB");
        ranges.clear();
        expect(m.gather_packed_submesh_runs(subs, 3, base, attribs, ranges) && ranges.size() == 1 &&
                   ranges[0].index_count == 9,
               "auto-drop multi-submesh: subsequent gather_packed_submesh_runs stays coalesced");
    }

    // 2c. Small (<=256), readable, and skinned meshes retain CPU data.
    {
        Mesh small_m, readable_m, skinned_m;
        make_grid_mesh(small_m, 256, /*readable=*/false, /*submeshes=*/1, /*skinned=*/false);
        make_grid_mesh(readable_m, 300, /*readable=*/true, /*submeshes=*/1, /*skinned=*/false);
        make_grid_mesh(skinned_m, 300, /*readable=*/false, /*submeshes=*/1, /*skinned=*/true);
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(small_m.geometry(0, dc, attribs) && small_m.has_cpu_data(),
               "auto-drop: <=256-vert mesh keeps CPU data for dynamic batching");
        expect(readable_m.geometry(0, dc, attribs) && readable_m.has_cpu_data(),
               "auto-drop: readable >256-vert mesh keeps CPU data");
        expect(skinned_m.geometry(0, dc, attribs) && skinned_m.has_cpu_data(),
               "auto-drop: skinned >256-vert mesh keeps CPU data");
    }

    set_device_for_test(nullptr);
}
}  // namespace

int main() {
    install_fakes();
    intptr_t ptr = 0;
    Obj self = reinterpret_cast<Obj>(&ptr);
    Mesh mesh;
    managed::bind_wrapper(&mesh, self);
    test_world_bounds();
    test_filter(self);
    test_mesh(self, mesh);
    test_float16_channel_conversion();
    test_bone_weights_and_bindposes();
    test_submesh_local_aabb_and_auto_cpu_drop();
    return summary("mesh_bindings");
}
