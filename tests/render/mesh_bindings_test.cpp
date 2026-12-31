// Unity 2020 MeshFilter and Mesh instance calls take managed wrappers, including the Bounds calls.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "bindings/marshal.h"
#include "gfx/device.h"
#include "render/geometry_pool.h"
#include "render/lighting.h"
#include "render/line.h"
#include "render/mesh_decode.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "test_assert.h"
#include "test_runner.h"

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

struct FakeClass {
    size_t elem_size;
};

struct ManagedLOD {
    float screen_relative_transition_height;
    float fade_transition_width;
    Il2CppArray* renderers;
};

struct VertexAttributeDescriptor {
    int32_t attribute;
    int32_t format;
    int32_t dimension;
    int32_t stream;
};

struct SubMeshDescriptor {
    Bounds bounds;
    int32_t topology;
    int32_t index_start;
    int32_t index_count;
    int32_t base_vertex;
    int32_t first_vertex;
    int32_t vertex_count;
};

struct BoneWeight1 {
    float weight;
    int32_t bone_index;
};

using Text = std::vector<Il2CppChar>;
Il2CppString* make_text(Text& v) { return reinterpret_cast<Il2CppString*>(&v); }

FakeClass g_cls_lod{sizeof(ManagedLOD)};
FakeClass g_cls_renderer{sizeof(void*)};
FakeClass g_cls_cb{sizeof(void*)};
FakeClass g_cls_obj{sizeof(intptr_t)};
Il2CppAssembly* g_fake_asm = reinterpret_cast<Il2CppAssembly*>(1);

void install_fakes() {
    managed::classes.object = reinterpret_cast<Il2CppClass*>(&g_cls_obj);
    il2cpp::il2cpp_object_get_class = [](Obj) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass*) -> Obj { return static_cast<Obj>(std::calloc(1, sizeof(intptr_t))); };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Obj, void** p, void* v) { *p = v; };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) { return reinterpret_cast<Array*>(a)->data; };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<Array*>(a)->length; };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) { return reinterpret_cast<Text*>(s)->data(); };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) { return int32_t(reinterpret_cast<Text*>(s)->size()); };
    il2cpp::il2cpp_string_new_len = [](const char* s, uint32_t n) {
        auto* t = new Text(s, s + n);
        return make_text(*t);
    };
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return reinterpret_cast<Il2CppDomain*>(1); };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        *size = 1;
        return const_cast<const Il2CppAssembly**>(&g_fake_asm);
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(1);
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) -> const char* { return "UnityEngine.CoreModule.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (std::strcmp(ns, "UnityEngine") == 0 && std::strcmp(name, "LOD") == 0)
            return reinterpret_cast<Il2CppClass*>(&g_cls_lod);
        if (std::strcmp(ns, "UnityEngine") == 0 && std::strcmp(name, "Renderer") == 0)
            return reinterpret_cast<Il2CppClass*>(&g_cls_renderer);
        if (std::strcmp(ns, "UnityEngine.Rendering") == 0 && std::strcmp(name, "CommandBuffer") == 0)
            return reinterpret_cast<Il2CppClass*>(&g_cls_cb);
        if (std::strcmp(ns, "UnityEngine") == 0 &&
            (std::strcmp(name, "Mesh") == 0 || std::strcmp(name, "Sprite") == 0))
            return reinterpret_cast<Il2CppClass*>(&g_cls_obj);
        if (std::strcmp(ns, "UnityEngine") == 0 &&
            (std::strcmp(name, "Sprite") == 0 || std::strcmp(name, "Mesh") == 0))
            return reinterpret_cast<Il2CppClass*>(&g_cls_obj);
        return nullptr;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* cls, uintptr_t len) -> Il2CppArray* {
        auto* fc = reinterpret_cast<FakeClass*>(cls);
        auto* a = new Array{len ? std::calloc(len, fc ? fc->elem_size : sizeof(void*)) : nullptr, uint32_t(len)};
        return a->managed();
    };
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
    expect(!shared(self) && !filter.active_mesh(), "sharedMesh and renderer reads do not allocate");
    Obj created = active(self);
    std::unique_ptr<Mesh> owned(filter.active_mesh());
    expect(created && owned && owned->readable && owned->vertex_count() == 0,
           "mesh lazily creates a writable empty mesh");
    expect(active(self) == created && shared(self) == created, "both getters reuse the created mesh");
    set_shared(self, mesh);
    expect(shared(self) == mesh && active(self) == mesh, "both getters return the assigned wrapper");
    set(self, other);
    expect(active(self) == other && filter.active_mesh() == &instance, "set_mesh updates the native filter");
    set_shared(self, nullptr);
    expect(!shared(self) && !filter.active_mesh(), "clearing sharedMesh also clears the active instance");
    Obj recreated = active(self);
    std::unique_ptr<Mesh> replacement(filter.active_mesh());
    expect(recreated && recreated != created && shared(self) == recreated, "next mesh read creates a new instance");
    set_shared(self, nullptr);
    set(self, mesh);
    expect(shared(self) == mesh, "set_mesh populates an empty filter's shared slot");
}

void test_mesh(Obj self, Mesh& mesh) {
    auto access = test_icall<bool (*)(Obj)>("UnityEngine.Mesh::get_canAccess()");
    auto readable = test_icall<bool (*)(Obj)>("UnityEngine.Mesh::get_isReadable()");
    auto vertices = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::get_vertexCount()");
    auto count = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::get_subMeshCount()");
    auto resize = test_icall<void (*)(Obj, int32_t)>("UnityEngine.Mesh::set_subMeshCount(System.Int32)");
    auto recalc_2019 = test_icall<void (*)(Obj)>("UnityEngine.Mesh::RecalculateBoundsImpl()");
    auto set_channel_2019 = test_icall<void (*)(Obj, int32_t, int32_t, int32_t, Il2CppArray*, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetArrayForChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array,System.Int32,System.Int32,System.Int32)");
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
    set_bounds(self, &input);
    set_channel_2019(self, 0, 0, 3, source.managed(), 3, 1, 2);
    bounds(self, &direct);
    expect(vertices(self) == 2 && direct.center.x == 2 && direct.extents.z == 4,
           "2019 channel slice uses default update flags");
    set_bounds(self, &input);
    recalc_2019(self);
    bounds(self, &direct);
    expect(direct.center.x == 2 && direct.extents.z == 4, "2019 no-argument recalculation restores mesh bounds");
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
    auto get_bw_na_6000 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::GetBoneWeightsNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto set_bw_6000 = test_icall<void (*)(intptr_t, const bindings::ManagedSpanWrapper*)>(
        "UnityEngine.Mesh::SetBoneWeightsImpl_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto bp_count = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::GetBindposeCount()");
    auto set_bp = test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.Mesh::set_bindposes(UnityEngine.Matrix4x4[])");
    auto get_bp_na =
        test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.Mesh::GetBindposesNonAllocImpl(UnityEngine.Matrix4x4[])");
    auto get_bp_6000 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::get_bindposes_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    auto get_bp_na_6000 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*)>(
        "UnityEngine.Mesh::GetBindposesNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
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
    BoneWeight bw_na_u6[2]{};
    bindings::BlittableArrayWrapper bw_na_wrap{bw_na_u6, 2, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    get_bw_na_6000(managed::cached_ptr(self), &bw_na_wrap);
    expect(!std::memcmp(bw_in, bw_na_u6, sizeof(bw_in)) &&
               bw_na_wrap.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded,
           "Unity 6000 GetBoneWeightsNonAllocImpl_Injected fills BlittableArrayWrapper in place");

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
    Matrix4 bp_na_u6[2]{};
    bindings::BlittableArrayWrapper bp_na_wrap{bp_na_u6, 2, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    get_bp_na_6000(managed::cached_ptr(self), &bp_na_wrap);
    expect(!std::memcmp(bp_in, bp_na_u6, sizeof(bp_in)) &&
               bp_na_wrap.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded,
           "Unity 6000 GetBindposesNonAllocImpl_Injected fills BlittableArrayWrapper in place");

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

    // 2a. Non-readable >300-vert single-submesh mesh auto-drops CPU data on first geometry() and returns valid GPU data.
    {
        Mesh m;
        make_grid_mesh(m, 301, /*readable=*/false, /*submeshes=*/1, /*skinned=*/false);
        expect(m.has_cpu_data(), "auto-drop: CPU data present before first draw");
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(m.geometry(0, dc, attribs), "auto-drop: first geometry() succeeds");
        expect(!m.has_cpu_data(), "auto-drop: !readable >300-vert non-skinned mesh drops CPU data after GPU upload");
        expect(dc.stream_count == 1 && dc.streams[0].buffer != nullptr && dc.index_buffer != nullptr &&
                   dc.index_count == 3,
               "auto-drop: first geometry() returns live GPU vertex and index spans");
        const auto* vb = static_cast<const MockBuffer*>(dc.streams[0].buffer);
        Vector3 v0{}, v300{};
        if (vb && dc.streams[0].offset + 301 * sizeof(Vector3) <= vb->data.size()) {
            std::memcpy(&v0, vb->data.data() + dc.streams[0].offset, sizeof(Vector3));
            std::memcpy(&v300, vb->data.data() + dc.streams[0].offset + 300 * sizeof(Vector3), sizeof(Vector3));
        }
        expect(v0.x == 0.f && v300.x == 300.f && v300.y == 600.f && v300.z == -300.f,
               "auto-drop: uploaded GPU vertex buffer holds exact positions");
        gfx::DrawCall dc2{};
        gfx::VertexAttrib attribs2[Mesh::kChannels]{};
        expect(m.geometry(0, dc2, attribs2) && dc2.streams[0].buffer == dc.streams[0].buffer &&
                   dc2.streams[0].offset == dc.streams[0].offset && dc2.index_buffer == dc.index_buffer,
               "auto-drop: subsequent geometry() hits geo_cache with identical live GPU spans");
    }

    // 2b. Non-readable >300-vert multi-submesh mesh preserves packed_ib across auto-drop.
    {
        Mesh m;
        make_grid_mesh(m, 301, /*readable=*/false, /*submeshes=*/3, /*skinned=*/false);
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

    // 2c. Small (<=300), readable, and skinned meshes retain CPU data.
    {
        Mesh small_m, readable_m, skinned_m;
        make_grid_mesh(small_m, 300, /*readable=*/false, /*submeshes=*/1, /*skinned=*/false);
        make_grid_mesh(readable_m, 301, /*readable=*/true, /*submeshes=*/1, /*skinned=*/false);
        make_grid_mesh(skinned_m, 301, /*readable=*/false, /*submeshes=*/1, /*skinned=*/true);
        gfx::DrawCall dc{};
        gfx::VertexAttrib attribs[Mesh::kChannels]{};
        expect(small_m.geometry(0, dc, attribs) && small_m.has_cpu_data(),
               "auto-drop: <=300-vert mesh keeps CPU data for dynamic batching");
        expect(readable_m.geometry(0, dc, attribs) && readable_m.has_cpu_data(),
               "auto-drop: readable >300-vert mesh keeps CPU data");
        expect(skinned_m.geometry(0, dc, attribs) && skinned_m.has_cpu_data(),
               "auto-drop: skinned >300-vert mesh keeps CPU data");
    }

    set_device_for_test(nullptr);
}

void test_mesh_triangles_and_vertex_attributes() {
    auto tri_count = test_icall<uint32_t (*)(Obj, int32_t)>("UnityEngine.Mesh::GetTrianglesCountImpl(System.Int32)");
    auto tri_nonalloc = test_icall<void (*)(Obj, Il2CppArray*, int32_t, bool)>(
        "UnityEngine.Mesh::GetTrianglesNonAllocImpl(System.Int32[],System.Int32,System.Boolean)");
    auto attr_count = test_icall<int32_t (*)(Obj)>("UnityEngine.Mesh::GetVertexAttributeCountImpl()");
    auto get_attr = test_icall<void (*)(Obj, int32_t, VertexAttributeDescriptor*)>(
        "UnityEngine.Mesh::GetVertexAttribute_Injected(System.Int32,UnityEngine.Rendering.VertexAttributeDescriptor&)");
    if (g_failures) return;

    intptr_t ptr = 0;
    Obj self = reinterpret_cast<Obj>(&ptr);
    Mesh mesh;
    managed::bind_wrapper(&mesh, self);

    Vector3 pos[14]{};
    Vector3 nrm[14]{};
    Vector2 uv[14]{};
    pos[0] = {0, 0, 0}; pos[1] = {1, 0, 0}; pos[2] = {1, 1, 0}; pos[3] = {0, 1, 0};
    for (int i = 0; i < 14; ++i) {
        nrm[i] = {0, 0, 1};
        uv[i] = {float(i & 1), float((i >> 1) & 1)};
    }
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 14);
    mesh.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(nrm), 14);
    mesh.set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 14);

    expect(attr_count(self) == 3, "GetVertexAttributeCountImpl counts present channels");
    VertexAttributeDescriptor d0{}, d1{}, d2{};
    get_attr(self, 0, &d0);
    get_attr(self, 1, &d1);
    get_attr(self, 2, &d2);
    expect(d0.attribute == 0 && d0.format == 0 && d0.dimension == 3 && d0.stream == 0 &&
               d1.attribute == 1 && d1.dimension == 3 &&
               d2.attribute == 4 && d2.format == 0 && d2.dimension == 2,
           "GetVertexAttribute_Injected returns descriptors in channel order");

    mesh.set_submesh_count(3);
    const uint32_t tri_idx[6] = {0, 1, 2, 0, 2, 3};
    const uint32_t quad_idx[4] = {0, 1, 2, 3};
    const uint32_t line_idx[2] = {0, 1};
    mesh.set_indices(0, 0, tri_idx, 6, false, 10);
    mesh.set_indices(1, 2, quad_idx, 4, false, 0);
    mesh.set_indices(2, 3, line_idx, 2, false, 0);
    expect(tri_count(self, 0) == 2u && tri_count(self, 1) == 2u && tri_count(self, 2) == 0u &&
               tri_count(self, -1) == 4u,
           "GetTrianglesCountImpl returns triangle counts (triangles + quad split, excluding lines)");

    int32_t out_buf[6]{};
    Array out_arr{out_buf, 6};
    tri_nonalloc(self, out_arr.managed(), 0, true);
    expect(out_buf[0] == 10 && out_buf[1] == 11 && out_buf[2] == 12 && out_buf[5] == 13,
           "GetTrianglesNonAllocImpl applies base vertex");
    tri_nonalloc(self, out_arr.managed(), 1, false);
    expect(out_buf[0] == 0 && out_buf[1] == 1 && out_buf[2] == 2 && out_buf[3] == 0 && out_buf[4] == 2 &&
               out_buf[5] == 3,
           "GetTrianglesNonAllocImpl triangulates quad submesh");
}

void test_renderer_sprite_lod_line_light_u2020() {
    // Renderer + MeshRenderer + SkinnedMeshRenderer + StaticBatchingHelper
    auto get_l2w = test_icall<void (*)(Obj, Matrix4*)>(
        "UnityEngine.Renderer::get_localToWorldMatrix_Injected(UnityEngine.Matrix4x4&)");
    auto get_lp = test_icall<int32_t (*)(Obj)>("UnityEngine.Renderer::get_lightProbeUsage()");
    auto set_lp = test_icall<void (*)(Obj, int32_t)>("UnityEngine.Renderer::set_lightProbeUsage(UnityEngine.Rendering.LightProbeUsage)");
    auto get_rp = test_icall<int32_t (*)(Obj)>("UnityEngine.Renderer::get_reflectionProbeUsage()");
    auto set_rp = test_icall<void (*)(Obj, int32_t)>("UnityEngine.Renderer::set_reflectionProbeUsage(UnityEngine.Rendering.ReflectionProbeUsage)");
    auto get_mv = test_icall<int32_t (*)(Obj)>("UnityEngine.Renderer::get_motionVectorGenerationMode()");
    auto set_mv = test_icall<void (*)(Obj, int32_t)>("UnityEngine.Renderer::set_motionVectorGenerationMode(UnityEngine.MotionVectorGenerationMode)");
    auto get_pa = test_icall<Obj (*)(Obj)>("UnityEngine.Renderer::get_probeAnchor()");
    auto set_sb = test_icall<void (*)(Obj, int32_t, int32_t)>("UnityEngine.Renderer::SetStaticBatchInfo(System.Int32,System.Int32)");
    auto get_sbi = test_icall<int32_t (*)(Obj)>("UnityEngine.Renderer::get_staticBatchIndex()");
    auto set_sbr = test_icall<void (*)(Obj, Obj)>("UnityEngine.Renderer::set_staticBatchRootTransform(UnityEngine.Transform)");
    auto get_avs = test_icall<Obj (*)(Obj)>("UnityEngine.MeshRenderer::get_additionalVertexStreams()");
    auto set_avs = test_icall<void (*)(Obj, Obj)>("UnityEngine.MeshRenderer::set_additionalVertexStreams(UnityEngine.Mesh)");
    auto get_evs = test_icall<Obj (*)(Obj)>("UnityEngine.MeshRenderer::get_enlightenVertexStream()");
    auto set_evs = test_icall<void (*)(Obj, Obj)>("UnityEngine.MeshRenderer::set_enlightenVertexStream(UnityEngine.Mesh)");
    auto set_sq = test_icall<void (*)(Obj, int32_t)>("UnityEngine.SkinnedMeshRenderer::set_quality(UnityEngine.SkinQuality)");
    auto is_batchable = test_icall<bool (*)(Obj)>("UnityEngine.StaticBatchingHelper::IsMeshBatchable(UnityEngine.Mesh)");
    auto combine_v = test_icall<Obj (*)(Il2CppArray*, Il2CppString*)>(
        "UnityEngine.StaticBatchingHelper::InternalCombineVertices(UnityEngine.MeshSubsetCombineUtility/MeshInstance[],System.String)");
    auto sl_id_to_name = test_icall<Il2CppString* (*)(int32_t)>("UnityEngine.SortingLayer::IDToName(System.Int32)");
    auto sl_name_to_id = test_icall<int32_t (*)(Il2CppString*)>("UnityEngine.SortingLayer::NameToID(System.String)");
    auto r_get_sln = test_icall<Il2CppString* (*)(Obj)>("UnityEngine.Renderer::get_sortingLayerName()");
    auto r_set_sln = test_icall<void (*)(Obj, Il2CppString*)>("UnityEngine.Renderer::set_sortingLayerName(System.String)");
    auto create_sprite = test_icall<Obj (*)(Obj, const Rect*, const Vector2*, float, uint32_t, int32_t, const Vector4*, bool)>(
        "UnityEngine.Sprite::CreateSprite_Injected(UnityEngine.Texture2D,UnityEngine.Rect&,UnityEngine.Vector2&,System.Single,System.UInt32,UnityEngine.SpriteMeshType,UnityEngine.Vector4&,System.Boolean)");
    auto sr_get_fx = test_icall<bool (*)(Obj)>("UnityEngine.SpriteRenderer::get_flipX()");
    auto sr_set_fx = test_icall<void (*)(Obj, bool)>("UnityEngine.SpriteRenderer::set_flipX(System.Boolean)");
    auto sr_get_fy = test_icall<bool (*)(Obj)>("UnityEngine.SpriteRenderer::get_flipY()");
    auto sr_set_fy = test_icall<void (*)(Obj, bool)>("UnityEngine.SpriteRenderer::set_flipY(System.Boolean)");
    auto sr_get_sz = test_icall<void (*)(Obj, Vector2*)>("UnityEngine.SpriteRenderer::get_size_Injected(UnityEngine.Vector2&)");
    auto sr_set_sz = test_icall<void (*)(Obj, const Vector2*)>("UnityEngine.SpriteRenderer::set_size_Injected(UnityEngine.Vector2&)");
    auto sa_can_bind = test_icall<bool (*)(Obj, Obj)>("UnityEngine.U2D.SpriteAtlas::CanBindTo(UnityEngine.Sprite)");
    auto lod_get = test_icall<Il2CppArray* (*)(Obj)>("UnityEngine.LODGroup::GetLODs()");
    auto lod_set = test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.LODGroup::SetLODs(UnityEngine.LOD[])");
    auto lod_get_acf = test_icall<bool (*)(Obj)>("UnityEngine.LODGroup::get_animateCrossFading()");
    auto lod_set_acf = test_icall<void (*)(Obj, bool)>("UnityEngine.LODGroup::set_animateCrossFading(System.Boolean)");
    auto lod_get_fm = test_icall<int32_t (*)(Obj)>("UnityEngine.LODGroup::get_fadeMode()");
    auto lod_set_fm = test_icall<void (*)(Obj, int32_t)>("UnityEngine.LODGroup::set_fadeMode(UnityEngine.LODFadeMode)");
    auto lr_set_cnt = test_icall<void (*)(Obj, int32_t)>("UnityEngine.LineRenderer::set_positionCount(System.Int32)");
    auto lr_set_pos = test_icall<void (*)(Obj, int32_t, const Vector3*)>("UnityEngine.LineRenderer::SetPosition_Injected(System.Int32,UnityEngine.Vector3&)");
    auto lr_set_pos_arr = test_icall<void (*)(Obj, Il2CppArray*)>("UnityEngine.LineRenderer::SetPositions(UnityEngine.Vector3[])");
    auto lr_set_sw = test_icall<void (*)(Obj, float)>("UnityEngine.LineRenderer::set_startWidth(System.Single)");
    auto lr_set_ew = test_icall<void (*)(Obj, float)>("UnityEngine.LineRenderer::set_endWidth(System.Single)");
    auto tr_set_time = test_icall<void (*)(Obj, float)>("UnityEngine.TrailRenderer::set_time(System.Single)");
    auto l_get_bi = test_icall<float (*)(Obj)>("UnityEngine.Light::get_bounceIntensity()");
    auto l_get_cookie = test_icall<Obj (*)(Obj)>("UnityEngine.Light::get_cookie()");
    auto l_get_cm = test_icall<int32_t (*)(Obj)>("UnityEngine.Light::get_cullingMask()");
    auto l_set_cm = test_icall<void (*)(Obj, int32_t)>("UnityEngine.Light::set_cullingMask(System.Int32)");
    auto l_get_cs = test_icall<float (*)(Obj)>("UnityEngine.Light::get_cookieSize()");
    auto l_add_cb = test_icall<void (*)(Obj, int32_t, Obj, int32_t)>(
        "UnityEngine.Light::AddCommandBuffer(UnityEngine.Rendering.LightEvent,UnityEngine.Rendering.CommandBuffer,UnityEngine.Rendering.ShadowMapPass)");
    auto l_get_cb = test_icall<Il2CppArray* (*)(Obj, int32_t)>(
        "UnityEngine.Light::GetCommandBuffers(UnityEngine.Rendering.LightEvent)");
    auto l_rm_cb = test_icall<void (*)(Obj)>("UnityEngine.Light::RemoveAllCommandBuffers()");
    auto rs_get_sun = test_icall<Obj (*)()>("UnityEngine.RenderSettings::get_sun()");
    auto sb_get_mat = test_icall<Obj (*)(Obj)>("UnityEngine.Skybox::get_material()");
    auto sb_set_mat = test_icall<void (*)(Obj, Obj)>("UnityEngine.Skybox::set_material(UnityEngine.Material)");
    if (g_failures) return;

    MeshRenderer mr;
    intptr_t mr_ptr = 0;
    Obj mr_obj = reinterpret_cast<Obj>(&mr_ptr);
    managed::bind_wrapper(&mr, mr_obj);

    Matrix4 l2w{};
    get_l2w(mr_obj, &l2w);
    expect(l2w.m[0] == 1.0f && l2w.m[5] == 1.0f && l2w.m[10] == 1.0f && l2w.m[15] == 1.0f,
           "Renderer.get_localToWorldMatrix_Injected returns identity without transform");
    set_lp(mr_obj, 2);
    set_rp(mr_obj, 3);
    set_mv(mr_obj, 2);
    expect(get_lp(mr_obj) == 2 && get_rp(mr_obj) == 3 && get_mv(mr_obj) == 2 && !get_pa(mr_obj),
           "Renderer probe/motionVector properties round-trip");

    Transform root_tf;
    intptr_t tf_ptr = 0;
    Obj tf_obj = reinterpret_cast<Obj>(&tf_ptr);
    managed::bind_wrapper(&root_tf, tf_obj);
    expect(get_sbi(mr_obj) == 0, "unbatched renderer staticBatchIndex is 0");
    set_sb(mr_obj, 0, 2);
    set_sbr(mr_obj, tf_obj);
    expect(get_sbi(mr_obj) == 1 && mr.batch_count == 2 && mr.batch_root_id == root_tf.instance_id,
           "SetStaticBatchInfo and set_staticBatchRootTransform update MeshRenderer");

    Mesh stream_a, stream_b;
    intptr_t sa_ptr = 0, sb_ptr = 0;
    Obj sa_obj = reinterpret_cast<Obj>(&sa_ptr), sb_obj = reinterpret_cast<Obj>(&sb_ptr);
    managed::bind_wrapper(&stream_a, sa_obj);
    managed::bind_wrapper(&stream_b, sb_obj);
    set_avs(mr_obj, sa_obj);
    set_evs(mr_obj, sb_obj);
    expect(get_avs(mr_obj) == sa_obj && get_evs(mr_obj) == sb_obj, "MeshRenderer vertex stream properties round-trip");

    SkinnedMeshRenderer smr;
    intptr_t smr_ptr = 0;
    Obj smr_obj = reinterpret_cast<Obj>(&smr_ptr);
    managed::bind_wrapper(&smr, smr_obj);
    set_sq(smr_obj, 4);
    expect(smr.quality == 4, "SkinnedMeshRenderer.set_quality updates native quality");

    expect(!is_batchable(sa_obj), "StaticBatchingHelper.IsMeshBatchable returns false");
    Text combined_name{'C', 'o', 'm', 'b'};
    Obj combined_mesh = combine_v(nullptr, make_text(combined_name));
    expect(combined_mesh != nullptr, "StaticBatchingHelper.InternalCombineVertices returns a valid Mesh wrapper");

    // SortingLayer & Sprite & SpriteRenderer
    Il2CppString* def_name = sl_id_to_name(0);
    expect(managed::to_utf8(def_name) == "Default" && sl_name_to_id(def_name) == 0 &&
               managed::to_utf8(r_get_sln(mr_obj)) == "Default",
           "SortingLayer IDToName/NameToID and Renderer.sortingLayerName work for Default");
    r_set_sln(mr_obj, def_name);

    Texture2D tex;
    tex.width = 64;
    tex.height = 32;
    intptr_t tex_ptr = 0;
    Obj tex_obj = reinterpret_cast<Obj>(&tex_ptr);
    managed::bind_wrapper(&tex, tex_obj);
    Rect srect{0, 0, 64, 32};
    Vector2 spivot{0.5f, 0.5f};
    Vector4 sborder{1, 2, 3, 4};
    Obj sp_obj = create_sprite(tex_obj, &srect, &spivot, 32.0f, 0u, 0, &sborder, true);
    auto* sp = object_cast<Sprite>(managed::cached_ptr(sp_obj));
    expect(sp && sp->texture == &tex && sp->pixels_per_unit == 32.0f && sp->physics_shapes.size() == 1 &&
               !sa_can_bind(nullptr, sp_obj),
           "Unity 2020 Sprite.CreateSprite_Injected creates a valid native Sprite");

    SpriteRenderer sr;
    intptr_t sr_ptr = 0;
    Obj sr_obj = reinterpret_cast<Obj>(&sr_ptr);
    managed::bind_wrapper(&sr, sr_obj);
    sr_set_fx(sr_obj, true);
    sr_set_fy(sr_obj, true);
    Vector2 sr_in{3.5f, 4.5f}, sr_out{};
    sr_set_sz(sr_obj, &sr_in);
    sr_get_sz(sr_obj, &sr_out);
    expect(sr_get_fx(sr_obj) && sr_get_fy(sr_obj) && sr_out.x == 3.5f && sr_out.y == 4.5f,
           "SpriteRenderer flipX/flipY/size direct icalls round-trip");

    // LODGroup
    Placeholder lod_native;
    intptr_t lod_ptr = 0;
    Obj lod_obj = reinterpret_cast<Obj>(&lod_ptr);
    managed::bind_wrapper(&lod_native, lod_obj);
    lod_set_acf(lod_obj, true);
    lod_set_fm(lod_obj, 1);
    Obj r_slots[1] = {mr_obj};
    Array r_arr{r_slots, 1};
    ManagedLOD lod_in[1] = {{0.25f, 0.1f, r_arr.managed()}};
    Array lod_in_arr{lod_in, 1};
    lod_set(lod_obj, lod_in_arr.managed());
    Il2CppArray* lod_out_arr = lod_get(lod_obj);
    const auto* lod_out = lod_out_arr ? static_cast<const ManagedLOD*>(managed::array_data(lod_out_arr)) : nullptr;
    expect(lod_get_acf(lod_obj) && lod_get_fm(lod_obj) == 1 && lod_out_arr &&
               il2cpp::il2cpp_array_length(lod_out_arr) == 1 && lod_out &&
               lod_out[0].screen_relative_transition_height == 0.25f && lod_out[0].renderers &&
               il2cpp::il2cpp_array_length(lod_out[0].renderers) == 1 &&
               static_cast<Obj*>(managed::array_data(lod_out[0].renderers))[0] == mr_obj,
           "LODGroup SetLODs/GetLODs and fade properties round-trip");

    // LineRenderer & TrailRenderer direct icalls
    LineRenderer lr;
    intptr_t lr_ptr = 0;
    Obj lr_obj = reinterpret_cast<Obj>(&lr_ptr);
    managed::bind_wrapper(&lr, lr_obj);
    lr_set_cnt(lr_obj, 2);
    Vector3 lp0{1, 2, 3}, lp_arr_data[2] = {{4, 5, 6}, {7, 8, 9}};
    Array lp_arr{lp_arr_data, 2};
    lr_set_pos(lr_obj, 0, &lp0);
    expect(lr.positions.size() == 2 && lr.positions[0].x == 1 && lr.positions[0].z == 3,
           "LineRenderer direct set_positionCount and SetPosition_Injected update positions");
    lr_set_pos_arr(lr_obj, lp_arr.managed());
    lr_set_sw(lr_obj, 0.25f);
    lr_set_ew(lr_obj, 0.75f);
    expect(lr.positions[0].x == 4 && lr.positions[1].z == 9 && lr.width_at(0) == 0.25f && lr.width_at(1) == 0.75f,
           "LineRenderer direct SetPositions and start/end widths update native state");

    TrailRenderer tr;
    intptr_t tr_ptr = 0;
    Obj tr_obj = reinterpret_cast<Obj>(&tr_ptr);
    managed::bind_wrapper(&tr, tr_obj);
    tr_set_time(tr_obj, 2.5f);
    expect(tr.time == 2.5f, "TrailRenderer direct set_time updates native time");

    // Light, RenderSettings.sun, and Skybox
    Light sun;
    sun.type = Light::Directional;
    sun.intensity = 2.0f;
    sun.bounce_intensity = 1.5f;
    sun.cookie_size = 12.0f;
    sun.cookie_id = tex.instance_id;
    intptr_t sun_ptr = 0;
    Obj sun_obj = reinterpret_cast<Obj>(&sun_ptr);
    managed::bind_wrapper(&sun, sun_obj);
    l_set_cm(sun_obj, 0x0f);
    expect(l_get_bi(sun_obj) == 1.5f && l_get_cookie(sun_obj) == tex_obj && l_get_cm(sun_obj) == 0x0f &&
               l_get_cs(sun_obj) == 12.0f && rs_get_sun() == sun_obj,
           "Light direct getters/setters and RenderSettings.get_sun work");

    intptr_t fake_cb_data = 0x1234;
    Obj fake_cb = reinterpret_cast<Obj>(&fake_cb_data);
    Il2CppArray* cb_empty = l_get_cb(sun_obj, 3);
    expect(cb_empty && il2cpp::il2cpp_array_length(cb_empty) == 0, "Light.GetCommandBuffers returns empty array initially");
    l_add_cb(sun_obj, 3, fake_cb, 0);
    Il2CppArray* cb_one = l_get_cb(sun_obj, 3);
    expect(cb_one && il2cpp::il2cpp_array_length(cb_one) == 1 &&
               static_cast<Obj*>(managed::array_data(cb_one))[0] == fake_cb,
           "Light.AddCommandBuffer / GetCommandBuffers round-trip");
    l_rm_cb(sun_obj);
    Il2CppArray* cb_cleared = l_get_cb(sun_obj, 3);
    expect(cb_cleared && il2cpp::il2cpp_array_length(cb_cleared) == 0, "Light.RemoveAllCommandBuffers clears buffers");

    Placeholder skybox_native;
    Material sky_mat;
    intptr_t sky_ptr = 0, mat_ptr = 0;
    Obj sky_obj = reinterpret_cast<Obj>(&sky_ptr), mat_obj = reinterpret_cast<Obj>(&mat_ptr);
    managed::bind_wrapper(&skybox_native, sky_obj);
    managed::bind_wrapper(&sky_mat, mat_obj);
    expect(!sb_get_mat(sky_obj), "Skybox.material starts null");
    sb_set_mat(sky_obj, mat_obj);
    expect(sb_get_mat(sky_obj) == mat_obj, "Skybox.material round-trips");
    sb_set_mat(sky_obj, nullptr);
    expect(!sb_get_mat(sky_obj), "Skybox.material clears to null");
}

void test_mesh_set_indices_native_array() {
    auto set_idx_na = test_icall<void (*)(intptr_t, int32_t, int32_t, int32_t, intptr_t, int32_t, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::SetIndicesNativeArrayImpl_Injected(System.IntPtr,System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.IntPtr,System.Int32,System.Int32,System.Boolean,System.Int32)");
    auto set_idx_na_6000_3 = test_icall<void (*)(intptr_t, int32_t, int32_t, int32_t, intptr_t, int32_t, int32_t, bool, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetIndicesNativeArrayImpl_Injected(System.IntPtr,System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.IntPtr,System.Int32,System.Int32,System.Boolean,System.Int32,System.Int32)");
    auto set_idx_na_direct = test_icall<void (*)(Obj, int32_t, int32_t, int32_t, intptr_t, int32_t, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::SetIndicesNativeArrayImpl(System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.IntPtr,System.Int32,System.Int32,System.Boolean,System.Int32)");
    auto set_idx_arr = test_icall<void (*)(intptr_t, int32_t, int32_t, int32_t, Il2CppArray*, int32_t, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::SetIndicesImpl_Injected(System.IntPtr,System.Int32,UnityEngine.MeshTopology,UnityEngine.Rendering.IndexFormat,System.Array,System.Int32,System.Int32,System.Boolean,System.Int32)");
    auto get_idx_count = test_icall<uint32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetIndexCountImpl_Injected(System.IntPtr,System.Int32)");
    auto get_idx_start = test_icall<uint32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetIndexStartImpl_Injected(System.IntPtr,System.Int32)");
    auto get_base_vtx = test_icall<uint32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetBaseVertexImpl_Injected(System.IntPtr,System.Int32)");
    auto get_topo = test_icall<int32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetTopologyImpl_Injected(System.IntPtr,System.Int32)");
    if (g_failures) return;

    intptr_t ptr = 0;
    Obj self = reinterpret_cast<Obj>(&ptr);
    Mesh mesh;
    managed::bind_wrapper(&mesh, self);
    const intptr_t mp = managed::cached_ptr(self);

    const Vector3 verts[6] = {
        {0.f, 0.f, 0.f}, {2.f, 0.f, 0.f}, {0.f, 4.f, 0.f},
        {10.f, 20.f, 0.f}, {14.f, 20.f, 0.f}, {10.f, 26.f, 0.f},
    };
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 6, false);

    // 1. UInt16 indices with non-zero indicesStart and calculateBounds=false preserves custom bounds.
    mesh.center = {100.f, 200.f, 300.f};
    mesh.extents = {1.f, 2.f, 3.f};
    const uint16_t raw16[6] = {999, 888, 0, 1, 2, 777};
    set_idx_na(mp, 0, /*Triangles*/ 0, /*UInt16*/ 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);
    std::vector<uint32_t> out;
    expect(mesh.get_indices(0, false, out) && out.size() == 3 && out[0] == 0 && out[1] == 1 && out[2] == 2,
           "SetIndicesNativeArrayImpl_Injected UInt16 slice with non-zero start");
    expect(mesh.center.x == 100.f && mesh.extents.z == 3.f,
           "SetIndicesNativeArrayImpl_Injected calculateBounds=false preserves bounds");

    // 2. Multiple submeshes: submesh 1 with UInt32, non-zero start, baseVertex=3, calculateBounds=true.
    const uint32_t raw32[5] = {99999, 0, 1, 2, 88888};
    set_idx_na(mp, 1, /*Triangles*/ 0, /*UInt32*/ 1, reinterpret_cast<intptr_t>(raw32), 1, 3, true, 3);
    expect(mesh.submesh_count() == 2 && get_idx_count(mp, 1) == 3u && get_base_vtx(mp, 1) == 3u &&
               get_idx_start(mp, 1) == 3u,
           "SetIndicesNativeArrayImpl_Injected UInt32 submesh 1 updates count, baseVertex, and indexStart");
    expect(mesh.get_indices(1, false, out) && out.size() == 3 && out[0] == 0 && out[2] == 2,
           "submesh 1 raw UInt32 indices");
    expect(mesh.get_indices(1, true, out) && out.size() == 3 && out[0] == 3 && out[1] == 4 && out[2] == 5,
           "submesh 1 UInt32 indices with baseVertex applied");
    // Bounds across all 6 vertices: x in [0,14] -> center 7, ext 7; y in [0,26] -> center 13, ext 13.
    expect(mesh.center.x == 7.f && mesh.center.y == 13.f && mesh.extents.x == 7.f && mesh.extents.y == 13.f,
           "SetIndicesNativeArrayImpl_Injected calculateBounds=true recalculates mesh bounds");

    // 3. Submesh 2 via Unity 6000.3 lod overload with Lines topology, and Unity 2020 direct overload.
    const uint16_t lines16[3] = {42, 2, 5};
    set_idx_na_6000_3(mp, 2, /*Lines*/ 3, /*UInt16*/ 0, reinterpret_cast<intptr_t>(lines16), 1, 2, false, 0, 0);
    expect(mesh.submesh_count() == 3 && get_idx_count(mp, 2) == 2u && get_topo(mp, 2) == 3 &&
               mesh.get_indices(2, false, out) && out.size() == 2 && out[0] == 2 && out[1] == 5,
           "SetIndicesNativeArrayImpl_Injected 6000.3 lod overload populates line submesh");

    const uint32_t direct32[4] = {77, 5, 4, 3};
    set_idx_na_direct(self, 2, /*Triangles*/ 0, /*UInt32*/ 1, reinterpret_cast<intptr_t>(direct32), 1, 3, false, 0);
    expect(get_idx_count(mp, 2) == 3u && get_topo(mp, 2) == 0 && mesh.get_indices(2, false, out) &&
               out.size() == 3 && out[0] == 5 && out[1] == 4 && out[2] == 3,
           "Unity 2020 direct SetIndicesNativeArrayImpl updates submesh 2");

    // 4. Unaligned UInt32 buffer (stack and >256 heap path) and >256 UInt16 indices (heap path).
    {
        uint8_t unaligned[1 + 3 * sizeof(uint32_t)]{};
        const uint32_t uvals[3] = {2, 1, 0};
        std::memcpy(unaligned + 1, uvals, sizeof(uvals));
        set_idx_na(mp, 0, 0, 1, reinterpret_cast<intptr_t>(unaligned + 1), 0, 3, false, 0);
        expect(mesh.get_indices(0, false, out) && out.size() == 3 && out[0] == 2 && out[1] == 1 && out[2] == 0,
               "SetIndicesNativeArrayImpl_Injected handles unaligned UInt32 pointer safely");

        std::vector<uint8_t> unaligned_big32(1 + 300 * sizeof(uint32_t), 0);
        for (uint32_t i = 0; i < 300; ++i) {
            const uint32_t v = i % 6u;
            std::memcpy(unaligned_big32.data() + 1 + size_t(i) * sizeof(uint32_t), &v, sizeof(uint32_t));
        }
        set_idx_na(mp, 0, 0, 1, reinterpret_cast<intptr_t>(unaligned_big32.data() + 1), 0, 300, false, 0);
        expect(mesh.get_indices(0, false, out) && out.size() == 300 && out[0] == 0 && out[299] == 5,
               "SetIndicesNativeArrayImpl_Injected handles >256 unaligned UInt32 indices (heap path)");

        std::vector<uint16_t> big16(300);
        for (size_t i = 0; i < big16.size(); ++i) big16[i] = uint16_t(i % 6);
        set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(big16.data()), 0, 300, false, 0);
        expect(mesh.get_indices(0, false, out) && out.size() == 300 && out[299] == 5,
               "SetIndicesNativeArrayImpl_Injected handles >256 UInt16 indices (heap path)");
    }

    // Restore submesh 0 to a known 3-index triangle before invalid-arg tests.
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);

    // 5. Invalid arguments must be no-ops and preserve existing submesh state.
    const int prev_submeshes = mesh.submesh_count();
    set_idx_na(mp, 0, 0, 0, 0, 0, 3, false, 0);                  // null ptr + count > 0
    set_idx_na(mp, 0, 0, 1, 0, 0, 3, false, 0);                  // null ptr UInt32 + count > 0
    set_idx_na(mp, 0, 0, 0, 0, 1, 0, false, 0);                  // null ptr + non-zero start
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 0, -1, false, 0);         // negative count
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 0, INT32_MIN, false, 0);  // INT32_MIN count
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), -1, 3, false, 0);         // negative start
    set_idx_na(mp, 0, 0, 1, reinterpret_cast<intptr_t>(raw32), INT32_MAX, 1, false, 0);  // start*4 + len overflow
    set_idx_na(mp, 0, 0, 1, reinterpret_cast<intptr_t>(raw32), 0, INT32_MAX, false, 0);  // count*4 overflow
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 0, 0x40000000, false, 0); // UInt16 expanded*4 overflow
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 0, INT32_MAX, false, 0);  // UInt16 INT32_MAX overflow
    set_idx_na(mp, -2, 0, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);         // out-of-range negative submesh
    set_idx_na(mp, 65535, 0, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);      // submesh >= kMaxSubMeshes
    set_idx_na(mp, INT32_MAX, 0, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);  // INT32_MAX submesh
    set_idx_na(mp, 0, 0, 2, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);          // invalid IndexFormat
    set_idx_na(mp, 0, 0, -1, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);         // negative IndexFormat
    set_idx_na(mp, 0, 6, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);          // invalid MeshTopology
    set_idx_na(mp, 0, -1, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 0);         // negative MeshTopology
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 0, 3, false, 0);          // vertex index 999 OOB
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, 5);          // baseVertex + idx OOB
    set_idx_na(mp, 0, 0, 0, reinterpret_cast<intptr_t>(raw16), 2, 3, false, -1);         // negative baseVertex OOB
    // Managed array sibling also rejects null+count>0, negative start/count, and OOB slice.
    uint32_t small_arr_data[2] = {0, 1};
    Array small_arr{small_arr_data, 2};
    set_idx_arr(mp, 0, 0, 1, nullptr, 0, 3, false, 0);
    set_idx_arr(mp, 0, 0, 1, small_arr.managed(), 1, 2, false, 0);  // 1 + 2 > 2
    set_idx_arr(mp, 0, 0, 1, small_arr.managed(), -1, 2, false, 0);
    set_idx_arr(mp, 0, 0, 1, small_arr.managed(), 0, -1, false, 0);

    expect(mesh.submesh_count() == prev_submeshes && mesh.get_indices(0, false, out) && out.size() == 3 &&
               out[0] == 0 && out[1] == 1 && out[2] == 2,
           "invalid SetIndicesNativeArray / SetIndicesImpl arguments preserve mesh state");

    // Non-readable mesh rejects writes without allocating or reading raw_ptr.
    mesh.readable = false;
    set_idx_na(mp, 0, 0, 1, reinterpret_cast<intptr_t>(raw32), 1, 3, false, 3);
    mesh.readable = true;
    expect(mesh.get_indices(0, false, out) && out.size() == 3 && out[0] == 0 && get_base_vtx(mp, 0) == 0u,
           "non-readable mesh ignores SetIndicesNativeArrayImpl_Injected");

    // Empty count=0 clears the submesh (both non-null and null ptr with start=0).
    set_idx_na(mp, 1, 0, 0, 0, 0, 0, false, 0);
    expect(get_idx_count(mp, 1) == 0u, "SetIndicesNativeArrayImpl_Injected count=0 clears submesh");

    // submesh == -1 collapses all submeshes to a single submesh 0.
    const uint16_t all_sm[3] = {5, 4, 3};
    set_idx_na(mp, -1, 0, 0, reinterpret_cast<intptr_t>(all_sm), 0, 3, false, 0);
    expect(mesh.submesh_count() == 1 && mesh.get_indices(0, false, out) && out.size() == 3 && out[0] == 5 &&
               out[1] == 4 && out[2] == 3,
           "SetIndicesNativeArrayImpl_Injected submesh == -1 replaces all submeshes with submesh 0");
}

void test_mesh_sibling_native_array_and_nonalloc_icalls() {
    auto set_ch_na = test_icall<void (*)(intptr_t, int32_t, int32_t, int32_t, intptr_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetNativeArrayForChannelImpl_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.IntPtr,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_ch_na_direct = test_icall<void (*)(Obj, int32_t, int32_t, int32_t, intptr_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetNativeArrayForChannelImpl(UnityEngine.Rendering.VertexAttribute,UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.IntPtr,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto get_tri_cnt_u6 = test_icall<uint32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetTrianglesCountImpl_Injected(System.IntPtr,System.Int32)");
    auto get_tri_cnt_6000_3 = test_icall<uint32_t (*)(intptr_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::GetTrianglesCountImpl_Injected(System.IntPtr,System.Int32,System.Int32)");
    auto get_tri_na_u6 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool)>(
        "UnityEngine.Mesh::GetTrianglesNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean)");
    auto get_tri_na_6000_3 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::GetTrianglesNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean,System.Int32)");
    auto get_tri_na16_u6 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool)>(
        "UnityEngine.Mesh::GetTrianglesNonAllocImpl16_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean)");
    auto get_tri_na16_6000_3 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::GetTrianglesNonAllocImpl16_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean,System.Int32)");
    auto get_idx_na_u6 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool)>(
        "UnityEngine.Mesh::GetIndicesNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean)");
    auto get_idx_na_6000_3 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::GetIndicesNonAllocImpl_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean,System.Int32)");
    auto get_idx_na16_u6 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool)>(
        "UnityEngine.Mesh::GetIndicesNonAllocImpl16_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean)");
    auto get_idx_na16_6000_3 = test_icall<void (*)(intptr_t, bindings::BlittableArrayWrapper*, int32_t, bool, int32_t)>(
        "UnityEngine.Mesh::GetIndicesNonAllocImpl16_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&,System.Int32,System.Boolean,System.Int32)");
    auto get_tri_na16_dir = test_icall<void (*)(Obj, Il2CppArray*, int32_t, bool)>(
        "UnityEngine.Mesh::GetTrianglesNonAllocImpl16(System.UInt16[],System.Int32,System.Boolean)");
    auto get_idx_na_dir = test_icall<void (*)(Obj, Il2CppArray*, int32_t, bool)>(
        "UnityEngine.Mesh::GetIndicesNonAllocImpl(System.Int32[],System.Int32,System.Boolean)");
    auto get_idx_na16_dir = test_icall<void (*)(Obj, Il2CppArray*, int32_t, bool)>(
        "UnityEngine.Mesh::GetIndicesNonAllocImpl16(System.UInt16[],System.Int32,System.Boolean)");
    auto set_bp_na = test_icall<void (*)(intptr_t, intptr_t, int32_t)>(
        "UnityEngine.Mesh::SetBindposesFromScript_NativeArray_Injected(System.IntPtr,System.IntPtr,System.Int32)");
    auto set_bp_na_dir = test_icall<void (*)(Obj, intptr_t, int32_t)>(
        "UnityEngine.Mesh::SetBindposesFromScript_NativeArray(System.IntPtr,System.Int32)");
    auto set_bw1_u6 = test_icall<void (*)(intptr_t, intptr_t, int32_t, intptr_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetBoneWeights_Injected(System.IntPtr,System.IntPtr,System.Int32,System.IntPtr,System.Int32)");
    auto set_bw1_dir = test_icall<void (*)(Obj, intptr_t, int32_t, intptr_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetBoneWeights(System.IntPtr,System.Int32,System.IntPtr,System.Int32)");
    // Unity 2020 direct low-level vertex/index buffer + submesh bindings
    auto set_vb_params_dir = test_icall<void (*)(Obj, int32_t, Il2CppArray*)>(
        "UnityEngine.Mesh::SetVertexBufferParamsFromArray(System.Int32,UnityEngine.Rendering.VertexAttributeDescriptor[])");
    auto set_vb_params_ptr_dir = test_icall<void (*)(Obj, int32_t, intptr_t, int32_t)>(
        "UnityEngine.Mesh::SetVertexBufferParamsFromPtr(System.Int32,System.IntPtr,System.Int32)");
    auto set_vb_data_arr_dir = test_icall<void (*)(Obj, int32_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetVertexBufferDataFromArray(System.Int32,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_vb_data_ptr_dir = test_icall<void (*)(Obj, int32_t, intptr_t, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetVertexBufferData(System.Int32,System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_ib_params_dir = test_icall<void (*)(Obj, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetIndexBufferParams(System.Int32,UnityEngine.Rendering.IndexFormat)");
    auto set_ib_data_arr_dir = test_icall<void (*)(Obj, Il2CppArray*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetIndexBufferDataFromArray(System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_ib_data_ptr_dir = test_icall<void (*)(Obj, intptr_t, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetIndexBufferData(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_submesh_dir = test_icall<void (*)(Obj, int32_t, const SubMeshDescriptor*, int32_t)>(
        "UnityEngine.Mesh::SetSubMesh_Injected(System.Int32,UnityEngine.Rendering.SubMeshDescriptor&,UnityEngine.Rendering.MeshUpdateFlags)");
    auto get_submesh_dir = test_icall<void (*)(Obj, int32_t, SubMeshDescriptor*)>(
        "UnityEngine.Mesh::GetSubMesh_Injected(System.Int32,UnityEngine.Rendering.SubMeshDescriptor&)");
    auto set_all_sm_arr_dir = test_icall<void (*)(Obj, Il2CppArray*, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetAllSubMeshesAtOnceFromArray(UnityEngine.Rendering.SubMeshDescriptor[],System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_all_sm_na_dir = test_icall<void (*)(Obj, intptr_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetAllSubMeshesAtOnceFromNativeArray(System.IntPtr,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto get_stride_dir = test_icall<int32_t (*)(Obj, int32_t)>("UnityEngine.Mesh::GetVertexBufferStride(System.Int32)");
    auto get_off_dir = test_icall<int32_t (*)(Obj, int32_t)>(
        "UnityEngine.Mesh::GetVertexAttributeOffset(UnityEngine.Rendering.VertexAttribute)");
    auto get_stream_dir = test_icall<int32_t (*)(Obj, int32_t)>(
        "UnityEngine.Mesh::GetVertexAttributeStream(UnityEngine.Rendering.VertexAttribute)");
    auto get_attrs_arr_dir = test_icall<int32_t (*)(Obj, Il2CppArray*)>(
        "UnityEngine.Mesh::GetVertexAttributesArray(UnityEngine.Rendering.VertexAttributeDescriptor[])");
    auto get_attr_dir = test_icall<void (*)(Obj, int32_t, VertexAttributeDescriptor*)>(
        "UnityEngine.Mesh::GetVertexAttribute_Injected(System.Int32,UnityEngine.Rendering.VertexAttributeDescriptor&)");
    if (g_failures) return;

    intptr_t ptr = 0;
    Obj self = reinterpret_cast<Obj>(&ptr);
    Mesh mesh;
    managed::bind_wrapper(&mesh, self);
    const intptr_t mp = managed::cached_ptr(self);

    // 1. SetNativeArrayForChannelImpl (Unity 6 & direct Unity 2020) + null-ptr safety regression.
    const Vector3 pos[5] = {{99, 99, 99}, {0, 0, 0}, {2, 0, 0}, {2, 2, 0}, {0, 2, 0}};
    const Vector2 uv[5] = {{9, 9}, {0, 0}, {1, 0}, {1, 1}, {0, 1}};
    set_ch_na(mp, /*Position*/ 0, /*Float32*/ 0, 3, reinterpret_cast<intptr_t>(pos), 5, 1, 4, 0);
    set_ch_na_direct(self, /*TexCoord0*/ 4, /*Float32*/ 0, 2, reinterpret_cast<intptr_t>(uv), 5, 1, 4, 8);
    expect(mesh.vertex_count() == 4 && mesh.has_channel(0) && mesh.has_channel(4) && mesh.center.x == 1.f &&
               mesh.extents.y == 1.f,
           "SetNativeArrayForChannelImpl (U6 and direct) uploads position and UV0 slices");

    // Null pointer with count > 0 must NOT wipe existing position channel!
    set_ch_na(mp, 0, 0, 3, 0, 4, 0, 4, 0);
    set_ch_na(mp, 0, 0, 3, reinterpret_cast<intptr_t>(pos), -1, 0, 4, 0);
    set_ch_na(mp, 0, 99, 3, reinterpret_cast<intptr_t>(pos), 4, 0, 4, 0);
    expect(mesh.vertex_count() == 4 && mesh.has_channel(0),
           "SetNativeArrayForChannelImpl_Injected rejects null ptr + positive count and invalid args without clearing");

    // 2. GetTrianglesCountImpl_Injected + GetTrianglesNonAllocImpl* + GetIndicesNonAllocImpl* (6000.0 + 6000.3 lod).
    mesh.set_submesh_count(2);
    const uint32_t quad[4] = {0, 1, 2, 3};
    const uint32_t line[2] = {1, 3};
    mesh.set_indices(0, /*Quads*/ 2, quad, 4, false, 0);
    mesh.set_indices(1, /*Lines*/ 3, line, 2, false, 0);
    expect(get_tri_cnt_u6(mp, 0) == 2u && get_tri_cnt_6000_3(mp, 0, 0) == 2u && get_tri_cnt_u6(mp, 1) == 0u,
           "GetTrianglesCountImpl_Injected returns quad triangle count and 0 for lines");

    int32_t tri32[6]{}, tri32_lod[6]{};
    uint16_t tri16[6]{}, tri16_lod[6]{};
    bindings::BlittableArrayWrapper w_tri32{tri32, 6, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    bindings::BlittableArrayWrapper w_tri16{tri16, 6, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    bindings::BlittableArrayWrapper w_tri32_lod{tri32_lod, 6, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    bindings::BlittableArrayWrapper w_tri16_lod{tri16_lod, 6, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    get_tri_na_u6(mp, &w_tri32, 0, false);
    get_tri_na16_u6(mp, &w_tri16, 0, false);
    get_tri_na_6000_3(mp, &w_tri32_lod, 0, false, 0);
    get_tri_na16_6000_3(mp, &w_tri16_lod, 0, false, 0);
    expect(tri32[0] == 0 && tri32[1] == 1 && tri32[2] == 2 && tri32[3] == 0 && tri32[4] == 2 && tri32[5] == 3 &&
               tri16[3] == 0 && tri16[4] == 2 && tri16[5] == 3 &&
               !std::memcmp(tri32, tri32_lod, sizeof(tri32)) && !std::memcmp(tri16, tri16_lod, sizeof(tri16)) &&
               w_tri32.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded &&
               w_tri16.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded &&
               w_tri32_lod.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded &&
               w_tri16_lod.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded,
           "GetTrianglesNonAllocImpl(_Injected/16, 6000.0 & 6000.3) triangulates quad in place");

    int32_t idx32[4]{}, idx32_lod[4]{};
    uint16_t idx16[4]{}, idx16_lod[4]{};
    bindings::BlittableArrayWrapper w_idx32{idx32, 4, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    bindings::BlittableArrayWrapper w_idx16{idx16, 4, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    bindings::BlittableArrayWrapper w_idx32_lod{idx32_lod, 4, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    bindings::BlittableArrayWrapper w_idx16_lod{idx16_lod, 4, bindings::BlittableUpdateFlags::kNoUpdateNeeded};
    get_idx_na_u6(mp, &w_idx32, 0, false);
    get_idx_na16_u6(mp, &w_idx16, 1, false);
    get_idx_na_6000_3(mp, &w_idx32_lod, 0, false, 0);
    get_idx_na16_6000_3(mp, &w_idx16_lod, 1, false, 0);
    expect(idx32[0] == 0 && idx32[1] == 1 && idx32[2] == 2 && idx32[3] == 3 && idx16[0] == 1 && idx16[1] == 3 &&
               !std::memcmp(idx32, idx32_lod, sizeof(idx32)) && !std::memcmp(idx16, idx16_lod, sizeof(idx16)) &&
               w_idx32.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded &&
               w_idx16.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded &&
               w_idx32_lod.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded &&
               w_idx16_lod.update_flags == bindings::BlittableUpdateFlags::kNoUpdateNeeded,
           "GetIndicesNonAllocImpl(_Injected/16, 6000.0 & 6000.3) preserves quad and line indices in place");

    uint16_t dir_tri16[6]{}, dir_idx16[2]{};
    int32_t dir_idx32[2]{};
    Array a_dt16{dir_tri16, 6}, a_di16{dir_idx16, 2}, a_di32{dir_idx32, 2};
    get_tri_na16_dir(self, a_dt16.managed(), 0, false);
    get_idx_na_dir(self, a_di32.managed(), 1, false);
    get_idx_na16_dir(self, a_di16.managed(), 1, false);
    expect(dir_tri16[5] == 3 && dir_idx32[0] == 1 && dir_idx32[1] == 3 && dir_idx16[0] == 1 && dir_idx16[1] == 3,
           "Unity 2020 direct GetTrianglesNonAllocImpl16 and GetIndicesNonAllocImpl(16) match");

    // 3. SetBindposesFromScript_NativeArray (U6 & direct) + InternalSetBoneWeights (BoneWeight1 NativeArray).
    Matrix4 bp[2] = {Matrix4::identity(), Matrix4::identity()};
    bp[0].m[12] = 3.25f;
    bp[1].m[14] = -7.5f;
    set_bp_na(mp, reinterpret_cast<intptr_t>(bp), 2);
    expect(mesh.bind_poses().size() == 2 && mesh.bind_poses()[0].m[12] == 3.25f && mesh.bind_poses()[1].m[14] == -7.5f,
           "SetBindposesFromScript_NativeArray_Injected writes bind poses");
    set_bp_na(mp, 0, 2);  // invalid null + count > 0 must not clear
    set_bp_na(mp, reinterpret_cast<intptr_t>(bp), INT32_MAX);  // overflow guard must not crash or overwrite
    expect(mesh.bind_poses().size() == 2 && mesh.bind_poses()[0].m[12] == 3.25f,
           "SetBindposesFromScript_NativeArray rejects null ptr and INT32_MAX overflow");
    mesh.readable = false;
    bp[0].m[12] = 99.0f;
    set_bp_na(mp, reinterpret_cast<intptr_t>(bp), 1);
    mesh.readable = true;
    expect(mesh.bind_poses().size() == 2 && mesh.bind_poses()[0].m[12] == 3.25f,
           "SetBindposesFromScript_NativeArray ignores non-readable mesh");
    uint8_t unaligned_bp[1 + 2 * sizeof(Matrix4)]{};
    bp[0].m[12] = 4.5f;
    bp[1].m[14] = -1.25f;
    std::memcpy(unaligned_bp + 1, bp, sizeof(bp));
    set_bp_na(mp, reinterpret_cast<intptr_t>(unaligned_bp + 1), 2);
    expect(mesh.bind_poses().size() == 2 && mesh.bind_poses()[0].m[12] == 4.5f && mesh.bind_poses()[1].m[14] == -1.25f,
           "SetBindposesFromScript_NativeArray handles unaligned Matrix4 pointer safely");
    bp[0].m[12] = 9.0f;
    set_bp_na_dir(self, reinterpret_cast<intptr_t>(bp), 1);
    expect(mesh.bind_poses().size() == 1 && mesh.bind_poses()[0].m[12] == 9.0f,
           "Unity 2020 direct SetBindposesFromScript_NativeArray updates bind poses");

    // InternalSetBoneWeights: unsorted >4 top-4 selection (with tie order preservation), zero-sum >4,
    // non-finite/negative weights, unaligned BoneWeight1*, weights_len mismatch, and non-readable guard.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const uint8_t bpv[4] = {2, 5, 5, 6};
    const BoneWeight1 bw1[18] = {
        {0.7f, 1}, {0.3f, 2},                                           // v0: 2 bones
        {0.1f, 2}, {0.2f, 1}, {0.4f, 0}, {0.1f, 3}, {0.2f, 4},          // v1: unsorted 5 -> top 4 (0.4@0, 0.2@1, 0.2@4, 0.1@2), sum 0.9
        {0.0f, 0}, {0.0f, 1}, {0.0f, 2}, {0.0f, 3}, {0.0f, 4},          // v2: zero-sum n > 4 -> all 0 (no NaN)
        {qnan, 0}, {pinf, 1}, {-0.5f, 2}, {0.2f, 5}, {0.6f, 6}, {0.0f, 7},  // v3: non-finite/negative ignored -> (0.75@6, 0.25@5)
    };
    uint8_t unaligned_bw1[1 + sizeof(bw1)]{};
    std::memcpy(unaligned_bw1 + 1, bw1, sizeof(bw1));
    set_bw1_u6(mp, reinterpret_cast<intptr_t>(bpv), 4, reinterpret_cast<intptr_t>(unaligned_bw1 + 1), 18);
    std::vector<uint8_t> wbuf, ibuf;
    expect(mesh.get_channel(12, gfx::AttribFormat::Float32, 4, wbuf) &&
               mesh.get_channel(13, gfx::AttribFormat::UInt32, 4, ibuf),
           "InternalSetBoneWeights_Injected populates channels 12 and 13 from unaligned BoneWeight1*");
    float v1w[4]{}, v2w[4]{}, v3w[4]{};
    uint32_t v0i[4]{}, v1i[4]{}, v3i[4]{};
    std::memcpy(v1w, wbuf.data() + 1 * 16, 16);
    std::memcpy(v2w, wbuf.data() + 2 * 16, 16);
    std::memcpy(v3w, wbuf.data() + 3 * 16, 16);
    std::memcpy(v0i, ibuf.data() + 0 * 16, 16);
    std::memcpy(v1i, ibuf.data() + 1 * 16, 16);
    std::memcpy(v3i, ibuf.data() + 3 * 16, 16);
    expect(v0i[0] == 1u && v0i[1] == 2u &&
               v1i[0] == 0u && v1i[1] == 1u && v1i[2] == 4u && v1i[3] == 2u &&
               std::abs(v1w[0] - (0.4f / 0.9f)) < 1e-5f && std::abs(v1w[1] - (0.2f / 0.9f)) < 1e-5f &&
               std::abs(v1w[2] - (0.2f / 0.9f)) < 1e-5f && std::abs(v1w[3] - (0.1f / 0.9f)) < 1e-5f,
           "InternalSetBoneWeights_Injected selects top-4 from unsorted >4 influences preserving tie order");
    expect(v2w[0] == 0.0f && v2w[1] == 0.0f && v2w[2] == 0.0f && v2w[3] == 0.0f,
           "InternalSetBoneWeights_Injected handles zero-sum n > 4 without NaN");
    expect(v3i[0] == 6u && v3i[1] == 5u && std::abs(v3w[0] - 0.75f) < 1e-5f && std::abs(v3w[1] - 0.25f) < 1e-5f &&
               v3w[2] == 0.0f && v3w[3] == 0.0f,
           "InternalSetBoneWeights_Injected ignores non-finite and negative weights before renormalizing");

    // Invalid mismatches (weights_len < sum(bpv), weights_len > sum(bpv)) and non-readable mesh must be ignored.
    set_bw1_dir(self, reinterpret_cast<intptr_t>(bpv), 4, reinterpret_cast<intptr_t>(bw1), 3);   // truncated
    set_bw1_dir(self, reinterpret_cast<intptr_t>(bpv), 4, reinterpret_cast<intptr_t>(bw1), 19);  // oversized
    mesh.readable = false;
    set_bw1_dir(self, 0, 0, 0, 0);  // non-readable must not clear
    mesh.readable = true;
    expect(mesh.has_channel(12) && mesh.has_channel(13),
           "InternalSetBoneWeights rejects truncated/oversized weights and non-readable mesh");
    set_bw1_dir(self, 0, 0, 0, 0);
    expect(!mesh.has_channel(12) && !mesh.has_channel(13), "InternalSetBoneWeights empty clears bone weights");

    // 4. Unity 2020 direct low-level buffer + submesh API round-trip (including stream 1 descriptor).
    {
        Mesh m2;
        intptr_t p2 = 0;
        Obj s2 = reinterpret_cast<Obj>(&p2);
        managed::bind_wrapper(&m2, s2);

        VertexAttributeDescriptor layout[2] = {
            {0, int32_t(gfx::AttribFormat::Float32), 3, 0},
            {4, int32_t(gfx::AttribFormat::Float32), 2, 1},
        };
        Array layout_arr{layout, 2};
        set_vb_params_dir(s2, 3, layout_arr.managed());
        expect(m2.vertex_count() == 3 && get_stride_dir(s2, 0) == 12 && get_stride_dir(s2, 1) == 8 &&
                   get_off_dir(s2, 4) == 0 && get_stream_dir(s2, 4) == 1,
               "Unity 2020 direct SetVertexBufferParamsFromArray + stride/offset/stream");

        VertexAttributeDescriptor queried[2]{};
        Array q_arr{queried, 2};
        expect(get_attrs_arr_dir(s2, q_arr.managed()) == 2 && queried[1].attribute == 4 && queried[1].stream == 1,
               "Unity 2020 direct GetVertexAttributesArray returns stream 1");
        VertexAttributeDescriptor q1{};
        get_attr_dir(s2, 1, &q1);
        expect(q1.attribute == 4 && q1.stream == 1,
               "Unity 2020 direct GetVertexAttribute_Injected reports true stream index");

        set_vb_params_ptr_dir(s2, 3, reinterpret_cast<intptr_t>(layout), 2);
        const Vector3 tri_p[3] = {{0, 0, 0}, {3, 0, 0}, {0, 3, 0}};
        const Vector2 tri_uv[3] = {{0, 0}, {1, 0}, {0, 1}};
        set_vb_data_ptr_dir(s2, 0, reinterpret_cast<intptr_t>(tri_p), 0, 0, 3, sizeof(Vector3), 0);
        set_vb_data_ptr_dir(s2, 1, reinterpret_cast<intptr_t>(tri_uv), 0, 0, 3, sizeof(Vector2), 8);
        set_ib_params_dir(s2, 3, 0);
        const uint16_t tri_i[3] = {0, 1, 2};
        set_ib_data_ptr_dir(s2, reinterpret_cast<intptr_t>(tri_i), 0, 0, 3, sizeof(uint16_t), 0);
        SubMeshDescriptor sm{};
        sm.topology = 0;
        sm.index_start = 0;
        sm.index_count = 3;
        set_submesh_dir(s2, 0, &sm, 0);
        SubMeshDescriptor got{};
        get_submesh_dir(s2, 0, &got);
        expect(got.index_count == 3 && got.vertex_count == 3 && m2.center.x == 1.5f,
               "Unity 2020 direct SetVertexBufferParamsFromPtr/SetIndexBufferData/SetSubMesh round-trip");

        // Unaligned SubMeshDescriptor* via SetAllSubMeshesAtOnceFromNativeArray.
        uint8_t unaligned_sm[1 + sizeof(SubMeshDescriptor)]{};
        std::memcpy(unaligned_sm + 1, &sm, sizeof(SubMeshDescriptor));
        set_all_sm_na_dir(s2, reinterpret_cast<intptr_t>(unaligned_sm + 1), 0, 1, 0);
        std::vector<uint32_t> iout;
        expect(m2.submesh_count() == 1 && m2.get_indices(0, false, iout) && iout.size() == 3 && iout[2] == 2,
               "Unity 2020 direct SetAllSubMeshesAtOnceFromNativeArray populates submesh from unaligned ptr");

        // Unity 2020 direct FromArray siblings: InternalSetVertexBufferDataFromArray,
        // InternalSetIndexBufferDataFromArray, and SetAllSubMeshesAtOnceFromArray.
        Vector3 arr_p[3] = {{0, 0, 0}, {6, 0, 0}, {0, 6, 0}};
        uint16_t arr_i[3] = {2, 1, 0};
        Array a_p{arr_p, 3}, a_i{arr_i, 3};
        set_vb_data_arr_dir(s2, 0, a_p.managed(), 0, 0, 3, sizeof(Vector3), 0);
        set_ib_data_arr_dir(s2, a_i.managed(), 0, 0, 3, sizeof(uint16_t), 0);
        SubMeshDescriptor sm_arr_data[2] = {SubMeshDescriptor{}, sm};
        Array sm_arr{sm_arr_data, 2};
        set_all_sm_arr_dir(s2, sm_arr.managed(), 1, 1, 0);
        expect(m2.submesh_count() == 1 && m2.center.x == 3.0f && m2.get_indices(0, false, iout) &&
                   iout.size() == 3 && iout[0] == 2 && iout[2] == 0,
               "Unity 2020 direct InternalSetVertexBufferDataFromArray/IndexBufferDataFromArray/SetAllSubMeshesAtOnceFromArray");
    }
}
}  // namespace

RADICAL_TEST_MAIN() {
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
    test_mesh_triangles_and_vertex_attributes();
    test_renderer_sprite_lod_line_light_u2020();
    test_mesh_set_indices_native_array();
    test_mesh_sibling_native_array_and_nonalloc_icalls();
    return summary("mesh_bindings");
}
