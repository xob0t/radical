// Unity 2020 MeshFilter and Mesh instance calls take managed wrappers, including the Bounds calls.
#include <cstdlib>
#include <cstring>

#include "bindings/marshal.h"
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
    return summary("mesh_bindings");
}
