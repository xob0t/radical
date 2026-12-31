// Headless unit tests for Unity 6000.0 Class 2 parity wrappers and P1 2D/TK2D/Audio/TextMesh/SortingGroup icalls:
// - Mesh low-level vertex/index buffer API (SetVertexBufferParamsFromArray, InternalSetVertexBufferDataFromArray,
//   InternalSetVertexBufferData, SetIndexBufferParams, InternalSetIndexBufferDataFromArray, SetSubMesh, GetSubMesh)
// - Bounds.ClosestPoint_Injected, Hash128.Parse_Injected & Hash128ToStringImpl_Injected
// - ColorUtility.DoTryParseHtmlColor_Injected, GeometryUtility.{Internal_ExtractPlanes,TestPlanesAABB}_Injected
// - Camera.{ResetProjectionMatrix,set_projectionMatrix,CopyFrom,set_worldToCameraMatrix,get/set_transparencySortMode}_Injected
// - Transform.RotateAroundInternal_Injected, SceneUtility.GetScenePathByBuildIndex_Injected, Input.get_inputString_Injected
// - Texture2D.Internal_CreateEmptyImpl, RenderTexture.DiscardContents_Injected, GL.ClearWithSkybox_Injected,
//   Skybox.{get,set}_material_Injected, SpriteAtlas.CanBindTo_Injected, SpriteAtlasManager.Register_Injected
// - ParticleSystem/CollisionModule.set_enabled, ParticleSystemExtensionsImpl.GetCollisionEvents_Injected
// - CommandBuffer Unity 6 _Injected wrappers, Graphics.ExecuteCommandBuffer_Injected, Shader.set_globalMaximumLOD
// - AudioSource.{get_resource,GetCustomCurveHelper}_Injected
// - TextMesh.{get/set_text,get/set_color,get/set_characterSize,set_fontSize}_Injected
// - SortingGroup & Renderer.get_sortingGroup{ID,Order}_Injected
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "bindings/marshal.h"
#include "core/animation_curve.h"
#include "core/math.h"
#include "core/object.h"
#include "core/unity_math.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

namespace radical::bindings {
void set_build_scenes_for_test(const std::vector<std::string>* scenes);
}
namespace radical::text {
size_t text_mesh_live_count_for_test();
}

namespace {

using namespace radical;
using namespace radical::render;
using bindings::BlittableArrayWrapper;
using bindings::BlittableListWrapper;
using bindings::Bounds;
using bindings::ManagedSpanWrapper;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;
using radical::test::test_icall;

struct Color32 {
    uint8_t r, g, b, a;
};
struct Hash128 {
    uint64_t u64_0, u64_1;
};
struct Plane {
    Vector3 normal;
    float distance;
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
struct RenderTargetIdentifier {
    int32_t type;
    int32_t name_id;
    int32_t instance_id;
    intptr_t buffer_pointer;
    int32_t mip_level;
    int32_t cube_face;
    int32_t depth_slice;
};

struct FakeArray {
    void* data = nullptr;
    uint32_t length = 0;
    Il2CppArray* managed() { return reinterpret_cast<Il2CppArray*>(this); }
};

struct FakeWrapper {
    intptr_t cached_ptr = 0;
};

std::vector<std::unique_ptr<FakeWrapper>> g_wrappers;
std::vector<Il2CppObject*> g_handles;

Il2CppObject* make_wrapper(Object* native) {
    auto w = std::make_unique<FakeWrapper>();
    Il2CppObject* obj = reinterpret_cast<Il2CppObject*>(w.get());
    if (native) managed::bind_wrapper(native, obj);
    g_wrappers.push_back(std::move(w));
    return obj;
}

Il2CppObject* resolve_handle(intptr_t handle) {
    const uintptr_t idx = uintptr_t(handle);
    if (idx == 0 || idx > g_handles.size()) return nullptr;
    return g_handles[idx - 1];
}

std::string consume_out_span(ManagedSpanWrapper& s) {
    std::string out = managed::to_utf8(&s);
    if (s.begin) managed::bindings_free(s.begin);
    s = {nullptr, 0};
    return out;
}

void setup_fake_il2cpp() {
    il2cpp::il2cpp_object_get_class = [](Il2CppObject*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
        return a ? reinterpret_cast<FakeArray*>(a)->data : nullptr;
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t {
        return a ? reinterpret_cast<FakeArray*>(a)->length : 0u;
    };
    il2cpp::il2cpp_object_new = [](const Il2CppClass*) -> Il2CppObject* {
        return make_wrapper(nullptr);
    };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle {
        g_handles.push_back(obj);
        return reinterpret_cast<Il2CppGCHandle>(uintptr_t(g_handles.size()));
    };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        return resolve_handle(reinterpret_cast<intptr_t>(h));
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
}

// --- Mesh Unity 6 Vertex/Index Buffer + SubMeshDescriptor tests ---------------------------------

void test_mesh_vertex_index_buffers_and_submeshes() {
    auto set_vb_params = test_icall<void (*)(intptr_t, int32_t, const ManagedSpanWrapper*)>(
        "UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto set_vb_data_arr = test_icall<void (*)(intptr_t, int32_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetVertexBufferDataFromArray_Injected(System.IntPtr,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_vb_data_ptr = test_icall<void (*)(intptr_t, int32_t, intptr_t, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetVertexBufferData_Injected(System.IntPtr,System.Int32,System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_ib_params = test_icall<void (*)(intptr_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetIndexBufferParams_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.IndexFormat)");
    auto set_ib_data_arr = test_icall<void (*)(intptr_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetIndexBufferDataFromArray_Injected(System.IntPtr,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_submesh = test_icall<void (*)(intptr_t, int32_t, const SubMeshDescriptor*, int32_t)>(
        "UnityEngine.Mesh::SetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&,UnityEngine.Rendering.MeshUpdateFlags)");
    auto get_submesh = test_icall<void (*)(intptr_t, int32_t, SubMeshDescriptor*)>(
        "UnityEngine.Mesh::GetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&)");
    auto get_stride = test_icall<int32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetVertexBufferStride_Injected(System.IntPtr,System.Int32)");
    auto get_attr_offset = test_icall<int32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetVertexAttributeOffset_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)");
    auto get_attr_stream = test_icall<int32_t (*)(intptr_t, int32_t)>(
        "UnityEngine.Mesh::GetVertexAttributeStream_Injected(System.IntPtr,UnityEngine.Rendering.VertexAttribute)");
    if (radical::test::g_failures) return;

    Mesh mesh;
    const intptr_t mptr = reinterpret_cast<intptr_t>(&mesh);

    // Interleaved TK2D-style stream 0: Position(Float32x3, 12B) + Normal(SNorm8x4, 4B) + Color(UNorm8x4, 4B) +
    // TexCoord0(Float16x2, 4B) + TexCoord1(Float32x2, 8B) = 32 bytes/vertex.
    // Stream 1: Tangent(Float32x4, 16B).
    struct Stream0Vertex {
        float px, py, pz;
        int8_t nx, ny, nz, nw;
        uint8_t r, g, b, a;
        uint16_t u0, v0;
        float u1, v1;
    };
    static_assert(sizeof(Stream0Vertex) == 32, "Stream0Vertex packed size");

    VertexAttributeDescriptor layout[] = {
        {0, int32_t(gfx::AttribFormat::Float32), 3, 0},  // Position
        {1, int32_t(gfx::AttribFormat::SNorm8), 4, 0},   // Normal
        {3, int32_t(gfx::AttribFormat::UNorm8), 4, 0},   // Color
        {4, int32_t(gfx::AttribFormat::Float16), 2, 0},  // TexCoord0
        {5, int32_t(gfx::AttribFormat::Float32), 2, 0},  // TexCoord1
        {2, int32_t(gfx::AttribFormat::Float32), 4, 1},  // Tangent on stream 1
    };
    ManagedSpanWrapper layout_span{layout, 6};
    set_vb_params(mptr, 4, &layout_span);

    expect_eq(mesh.vertex_count(), 4, "SetVertexBufferParams sets vertex count");
    expect_eq(get_stride(mptr, 0), 32, "stream 0 stride is 32 bytes");
    expect_eq(get_stride(mptr, 1), 16, "stream 1 stride is 16 bytes");
    expect_eq(get_attr_offset(mptr, 0), 0, "Position offset 0");
    expect_eq(get_attr_offset(mptr, 1), 12, "Normal offset 12");
    expect_eq(get_attr_offset(mptr, 3), 16, "Color offset 16");
    expect_eq(get_attr_offset(mptr, 4), 20, "TexCoord0 offset 20");
    expect_eq(get_attr_offset(mptr, 5), 24, "TexCoord1 offset 24");
    expect_eq(get_attr_stream(mptr, 2), 1, "Tangent is on stream 1");
    expect(mesh.has_channel(0) && mesh.has_channel(1) && mesh.has_channel(2) && mesh.has_channel(3) &&
               mesh.has_channel(4) && mesh.has_channel(5),
           "all declared attributes are present");

    const uint16_t h0 = unity_math::float_to_half(0.0f);
    const uint16_t h1 = unity_math::float_to_half(1.0f);
    const uint16_t h_half = unity_math::float_to_half(0.5f);

    Stream0Vertex verts[5] = {
        {99.f, 99.f, 99.f, 0, 0, 0, 0, 0, 0, 0, 0, h0, h0, 0.f, 0.f},  // skipped via dataStart=1
        {0.f, 0.f, 0.f, 0, 0, 127, 0, 255, 0, 0, 255, h0, h0, 0.25f, 0.75f},
        {2.f, 0.f, 0.f, 0, 127, 0, 0, 0, 255, 0, 128, h1, h0, 1.0f, 0.5f},
        {2.f, 4.f, 0.f, 127, 0, 0, 0, 0, 0, 255, 255, h1, h1, 0.5f, 0.25f},
        {0.f, 4.f, 0.f, 0, 0, -127, 0, 255, 255, 255, 255, h_half, h1, 0.0f, 1.0f},
    };
    FakeArray vb0_arr{verts, 5};
    // Copy first 2 vertices from index 1 -> mesh offset 0, then remaining 2 from index 3 -> mesh offset 2.
    set_vb_data_arr(mptr, 0, vb0_arr.managed(), 1, 0, 2, sizeof(Stream0Vertex), 8);  // DontRecalculateBounds
    set_vb_data_arr(mptr, 0, vb0_arr.managed(), 3, 2, 2, sizeof(Stream0Vertex), 0);  // recalc bounds

    Vector4 tangents[4] = {
        {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, -1}, {-1, 0, 0, 1},
    };
    set_vb_data_ptr(mptr, 1, reinterpret_cast<intptr_t>(tangents), 0, 0, 4, sizeof(Vector4), 8);

    // Check unpacked channels
    std::vector<uint8_t> pos_buf, norm_buf, col_buf, uv0_buf, uv1_buf, tan_buf;
    expect(mesh.get_channel(0, gfx::AttribFormat::Float32, 3, pos_buf) && pos_buf.size() == 4 * 12, "positions unpacked");
    Vector3 p2{};
    std::memcpy(&p2, pos_buf.data() + 2 * 12, 12);
    expect_near(p2.x, 2.0f, 1e-5f, "v2.x");
    expect_near(p2.y, 4.0f, 1e-5f, "v2.y");
    expect_near(mesh.center.x, 1.0f, 1e-5f, "bounds center.x updated");
    expect_near(mesh.center.y, 2.0f, 1e-5f, "bounds center.y updated");
    expect_near(mesh.extents.x, 1.0f, 1e-5f, "bounds extents.x updated");
    expect_near(mesh.extents.y, 2.0f, 1e-5f, "bounds extents.y updated");

    expect(mesh.get_channel(1, gfx::AttribFormat::Float32, 3, norm_buf) && norm_buf.size() == 4 * 12, "SNorm8 normals decoded");
    Vector3 n0{}, n3{};
    std::memcpy(&n0, norm_buf.data() + 0 * 12, 12);
    std::memcpy(&n3, norm_buf.data() + 3 * 12, 12);
    expect_near(n0.z, 1.0f, 1e-3f, "v0 normal +z");
    expect_near(n3.z, -1.0f, 1e-3f, "v3 normal -z");

    expect(mesh.get_channel(3, gfx::AttribFormat::UNorm8, 4, col_buf) && col_buf.size() == 4 * 4, "UNorm8 colors unpacked");
    Color32 c1{};
    std::memcpy(&c1, col_buf.data() + 1 * 4, 4);
    expect(c1.r == 0 && c1.g == 255 && c1.b == 0 && c1.a == 128, "v1 Color32 matches");

    expect(mesh.get_channel(4, gfx::AttribFormat::Float32, 2, uv0_buf) && uv0_buf.size() == 4 * 8, "Float16 UV0 decoded");
    Vector2 uv0_3{};
    std::memcpy(&uv0_3, uv0_buf.data() + 3 * 8, 8);
    expect_near(uv0_3.x, 0.5f, 1e-3f, "v3 Float16 UV0.x");
    expect_near(uv0_3.y, 1.0f, 1e-3f, "v3 Float16 UV0.y");

    expect(mesh.get_channel(5, gfx::AttribFormat::Float32, 2, uv1_buf) && uv1_buf.size() == 4 * 8, "Float32 UV1 unpacked");
    Vector2 uv1_0{};
    std::memcpy(&uv1_0, uv1_buf.data(), 8);
    expect_near(uv1_0.x, 0.25f, 1e-5f, "v0 UV1.x");
    expect_near(uv1_0.y, 0.75f, 1e-5f, "v0 UV1.y");

    expect(mesh.get_channel(2, gfx::AttribFormat::Float32, 4, tan_buf) && tan_buf.size() == 4 * 16, "Stream 1 Tangents unpacked");
    Vector4 t2{};
    std::memcpy(&t2, tan_buf.data() + 2 * 16, 16);
    expect_near(t2.z, 1.0f, 1e-5f, "v2 tangent.z");
    expect_near(t2.w, -1.0f, 1e-5f, "v2 tangent.w");

    // UInt16 IndexBuffer + 2 SubMeshes
    set_ib_params(mptr, 6, 0);  // IndexFormat.UInt16
    uint16_t idx16[6] = {0, 1, 2, 0, 2, 3};
    FakeArray ib16_arr{idx16, 6};
    set_ib_data_arr(mptr, ib16_arr.managed(), 0, 0, 6, sizeof(uint16_t), 0);

    SubMeshDescriptor sm0{};
    sm0.topology = 0;  // Triangles
    sm0.index_start = 0;
    sm0.index_count = 3;
    sm0.base_vertex = 0;
    sm0.first_vertex = 0;
    sm0.vertex_count = 3;

    SubMeshDescriptor sm1{};
    sm1.bounds = {{10.f, 20.f, 30.f}, {1.f, 2.f, 3.f}};
    sm1.topology = 0;
    sm1.index_start = 3;
    sm1.index_count = 3;
    sm1.base_vertex = 0;
    sm1.first_vertex = 0;
    sm1.vertex_count = 4;

    set_submesh(mptr, 0, &sm0, 0);
    set_submesh(mptr, 1, &sm1, 8);  // DontRecalculateBounds -> keeps custom submesh bounds

    expect_eq(mesh.submesh_count(), 2, "SetSubMesh grows subMeshCount to 2");
    std::vector<uint32_t> i0, i1;
    expect(mesh.get_indices(0, false, i0) && i0.size() == 3 && i0[0] == 0 && i0[1] == 1 && i0[2] == 2,
           "submesh 0 UInt16 indices match");
    expect(mesh.get_indices(1, false, i1) && i1.size() == 3 && i1[0] == 0 && i1[1] == 2 && i1[2] == 3,
           "submesh 1 UInt16 indices match");

    SubMeshDescriptor got1{};
    get_submesh(mptr, 1, &got1);
    expect_eq(got1.index_start, 3, "GetSubMesh index_start");
    expect_eq(got1.index_count, 3, "GetSubMesh index_count");
    expect_near(got1.bounds.center.x, 10.0f, 1e-5f, "GetSubMesh custom bounds preserved with DontRecalculateBounds");

    // UInt32 IndexBuffer + SetSubMesh BEFORE SetIndexBufferData ordering
    Mesh mesh32;
    const intptr_t m32 = reinterpret_cast<intptr_t>(&mesh32);
    VertexAttributeDescriptor pos_only[] = {{0, int32_t(gfx::AttribFormat::Float32), 3, 0}};
    ManagedSpanWrapper pos_span{pos_only, 1};
    set_vb_params(m32, 3, &pos_span);
    Vector3 tri_pos[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    FakeArray tri_arr{tri_pos, 3};
    set_vb_data_arr(m32, 0, tri_arr.managed(), 0, 0, 3, sizeof(Vector3), 0);

    set_ib_params(m32, 3, 1);  // IndexFormat.UInt32
    SubMeshDescriptor sm32{};
    sm32.topology = 0;
    sm32.index_start = 0;
    sm32.index_count = 3;
    set_submesh(m32, 0, &sm32, 0);

    uint32_t idx32[3] = {2, 1, 0};
    FakeArray ib32_arr{idx32, 3};
    set_ib_data_arr(m32, ib32_arr.managed(), 0, 0, 3, sizeof(uint32_t), 0);
    std::vector<uint32_t> out32;
    expect(mesh32.get_indices(0, false, out32) && out32.size() == 3 && out32[0] == 2 && out32[1] == 1 && out32[2] == 0,
           "UInt32 indices materialized when SetIndexBufferData runs after SetSubMesh");
}

void test_mesh_lowlevel_edge_cases_and_safety() {
    auto set_vb_params = test_icall<void (*)(intptr_t, int32_t, const ManagedSpanWrapper*)>(
        "UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto set_vb_data_arr = test_icall<void (*)(intptr_t, int32_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetVertexBufferDataFromArray_Injected(System.IntPtr,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_ib_params = test_icall<void (*)(intptr_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetIndexBufferParams_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.IndexFormat)");
    auto set_ib_data_arr = test_icall<void (*)(intptr_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::InternalSetIndexBufferDataFromArray_Injected(System.IntPtr,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    auto set_submesh = test_icall<void (*)(intptr_t, int32_t, const SubMeshDescriptor*, int32_t)>(
        "UnityEngine.Mesh::SetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&,UnityEngine.Rendering.MeshUpdateFlags)");
    auto get_submesh = test_icall<void (*)(intptr_t, int32_t, SubMeshDescriptor*)>(
        "UnityEngine.Mesh::GetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&)");
    auto set_all_submeshes = test_icall<void (*)(intptr_t, const ManagedSpanWrapper*, int32_t, int32_t, int32_t)>(
        "UnityEngine.Mesh::SetAllSubMeshesAtOnceFromArray_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    if (radical::test::g_failures) return;

    // 1. SNorm16 & UNorm16 vertex attribute decoding + nonzero baseVertex + firstVertex/vertexCount + bounds
    {
        struct Packed16Vertex {
            float px, py, pz;
            int16_t nx, ny, nz, nw;
            uint16_t u, v;
        };
        static_assert(sizeof(Packed16Vertex) == 24, "Packed16Vertex size");

        Mesh m;
        const intptr_t mp = reinterpret_cast<intptr_t>(&m);
        VertexAttributeDescriptor layout[] = {
            {0, int32_t(gfx::AttribFormat::Float32), 3, 0},
            {1, int32_t(gfx::AttribFormat::SNorm16), 4, 0},
            {4, int32_t(gfx::AttribFormat::UNorm16), 2, 0},
        };
        ManagedSpanWrapper lspan{layout, 3};
        set_vb_params(mp, 6, &lspan);

        Packed16Vertex verts[6] = {
            {0.f, 0.f, 0.f, 0, 0, 32767, 0, 0, 65535},
            {1.f, 0.f, 0.f, 0, 32767, 0, 0, 32768, 0},
            {0.f, 1.f, 0.f, -32768, 0, 0, 0, 65535, 32768},
            // Vertices 3..5 used via baseVertex = 3
            {10.f, 20.f, 0.f, 0, 0, -32767, 0, 16384, 49151},
            {14.f, 20.f, 0.f, 32767, 0, 0, 0, 65535, 65535},
            {10.f, 26.f, 0.f, 0, -32767, 0, 0, 0, 0},
        };
        FakeArray varr{verts, 6};
        set_vb_data_arr(mp, 0, varr.managed(), 0, 0, 6, sizeof(Packed16Vertex), 0);

        std::vector<uint8_t> nbuf, uvbuf;
        expect(m.get_channel(1, gfx::AttribFormat::Float32, 3, nbuf) && nbuf.size() == 6 * 12, "SNorm16 normal decode");
        Vector3 n0{}, n2{}, n3{};
        std::memcpy(&n0, nbuf.data() + 0 * 12, 12);
        std::memcpy(&n2, nbuf.data() + 2 * 12, 12);
        std::memcpy(&n3, nbuf.data() + 3 * 12, 12);
        expect_near(n0.z, 1.0f, 1e-4f, "SNorm16 +32767 -> +1.0");
        expect_near(n2.x, -1.0f, 1e-4f, "SNorm16 -32768 clamped -> -1.0");
        expect_near(n3.z, -1.0f, 1e-4f, "SNorm16 -32767 -> -1.0");

        expect(m.get_channel(4, gfx::AttribFormat::Float32, 2, uvbuf) && uvbuf.size() == 6 * 8, "UNorm16 UV decode");
        Vector2 uv0{}, uv3{};
        std::memcpy(&uv0, uvbuf.data() + 0 * 8, 8);
        std::memcpy(&uv3, uvbuf.data() + 3 * 8, 8);
        expect_near(uv0.x, 0.0f, 1e-4f, "UNorm16 0 -> 0.0");
        expect_near(uv0.y, 1.0f, 1e-4f, "UNorm16 65535 -> 1.0");
        expect_near(uv3.x, 16384.0f / 65535.0f, 1e-4f, "UNorm16 quarter");
        expect_near(uv3.y, 49151.0f / 65535.0f, 1e-4f, "UNorm16 three-quarters");

        // Submesh 0: baseVertex = 0, indices {0, 1, 2}. Submesh 1: baseVertex = 3, indices {0, 1, 2}.
        set_ib_params(mp, 6, 0);
        uint16_t idx[6] = {0, 1, 2, 0, 1, 2};
        FakeArray iarr{idx, 6};
        set_ib_data_arr(mp, iarr.managed(), 0, 0, 6, sizeof(uint16_t), 0);

        SubMeshDescriptor sm0{};
        sm0.topology = 0;
        sm0.index_start = 0;
        sm0.index_count = 3;
        sm0.base_vertex = 0;
        set_submesh(mp, 0, &sm0, 0);

        SubMeshDescriptor sm1{};
        sm1.topology = 0;
        sm1.index_start = 3;
        sm1.index_count = 3;
        sm1.base_vertex = 3;
        set_submesh(mp, 1, &sm1, 0);  // recalc bounds -> bounds of vertices 3..5

        SubMeshDescriptor got0{}, got1{};
        get_submesh(mp, 0, &got0);
        get_submesh(mp, 1, &got1);
        expect_eq(got0.first_vertex, 0, "submesh 0 firstVertex");
        expect_eq(got0.vertex_count, 3, "submesh 0 vertexCount");
        expect_eq(got1.base_vertex, 3, "submesh 1 baseVertex");
        expect_eq(got1.first_vertex, 3, "submesh 1 firstVertex includes baseVertex");
        expect_eq(got1.vertex_count, 3, "submesh 1 vertexCount");
        expect_near(got1.bounds.center.x, 12.0f, 1e-5f, "submesh 1 bounds center.x with baseVertex");
        expect_near(got1.bounds.center.y, 23.0f, 1e-5f, "submesh 1 bounds center.y with baseVertex");
        expect_near(got1.bounds.extents.x, 2.0f, 1e-5f, "submesh 1 bounds extents.x with baseVertex");
        expect_near(got1.bounds.extents.y, 3.0f, 1e-5f, "submesh 1 bounds extents.y with baseVertex");

        std::vector<uint32_t> i1_raw, i1_applied;
        expect(m.get_indices(1, false, i1_raw) && i1_raw.size() == 3 && i1_raw[0] == 0 && i1_raw[2] == 2,
               "baseVertex submesh raw indices");
        expect(m.get_indices(1, true, i1_applied) && i1_applied.size() == 3 && i1_applied[0] == 3 && i1_applied[2] == 5,
               "baseVertex submesh applied indices");
    }

    // 2. Invalid ranges & overflow rejection (index >= 65535, signed start+count overflow, out-of-range SetSubMesh)
    {
        Mesh m;
        const intptr_t mp = reinterpret_cast<intptr_t>(&m);
        VertexAttributeDescriptor pos_only[] = {{0, int32_t(gfx::AttribFormat::Float32), 3, 0}};
        ManagedSpanWrapper pspan{pos_only, 1};
        // Huge vertex count causing uint32_t byte-size overflow must be rejected without mutating mesh
        set_vb_params(mp, 0x20000000, &pspan);
        expect_eq(m.vertex_count(), 0, "SetVertexBufferParams rejects byte-size overflow");

        set_vb_params(mp, 3, &pspan);
        Vector3 pos[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        FakeArray parr{pos, 3};
        set_vb_data_arr(mp, 0, parr.managed(), 0, 0, 3, sizeof(Vector3), 0);

        set_ib_params(mp, 0x70000000, 1);  // 4 * 0x70000000 overflows uint32_t
        set_ib_params(mp, 3, 0);
        uint16_t idx[3] = {0, 1, 2};
        FakeArray iarr{idx, 3};
        set_ib_data_arr(mp, iarr.managed(), 0, 0, 3, sizeof(uint16_t), 0);

        SubMeshDescriptor valid_sm{};
        valid_sm.topology = 0;
        valid_sm.index_start = 0;
        valid_sm.index_count = 3;
        set_submesh(mp, 0, &valid_sm, 0);
        expect_eq(m.submesh_count(), 1, "valid submesh 0 accepted");

        // Submesh index >= 65535 and INT32_MAX must not crash or grow submesh_count
        set_submesh(mp, 65535, &valid_sm, 0);
        set_submesh(mp, INT32_MAX, &valid_sm, 0);
        set_submesh(mp, -1, &valid_sm, 0);
        expect_eq(m.submesh_count(), 1, "SetSubMesh rejects index >= 65535 / INT32_MAX / negative");

        // Out-of-range indexStart + indexCount must be rejected cleanly without clobbering GetSubMesh(0)
        SubMeshDescriptor oob_sm{};
        oob_sm.topology = 0;
        oob_sm.index_start = 2;
        oob_sm.index_count = 4;  // 2 + 4 > 3
        set_submesh(mp, 0, &oob_sm, 0);
        SubMeshDescriptor got0{};
        get_submesh(mp, 0, &got0);
        expect_eq(got0.index_start, 0, "OOB SetSubMesh does not overwrite valid descriptor index_start");
        expect_eq(got0.index_count, 3, "OOB SetSubMesh does not overwrite valid descriptor index_count");

        // Out-of-range vertex via baseVertex must be rejected cleanly
        SubMeshDescriptor bad_base = valid_sm;
        bad_base.base_vertex = 10;
        set_submesh(mp, 0, &bad_base, 0);
        get_submesh(mp, 0, &got0);
        expect_eq(got0.base_vertex, 0, "invalid baseVertex SetSubMesh rejected without mutating descriptor");

        // Signed start + count overflow in SetAllSubMeshesAtOnceFromArray must be rejected cleanly
        SubMeshDescriptor sm_arr[1] = {valid_sm};
        ManagedSpanWrapper sm_span{sm_arr, 1};
        set_all_submeshes(mp, &sm_span, INT32_MAX, 1, 0);
        expect_eq(m.submesh_count(), 1, "SetAllSubMeshes rejects signed start+count overflow");

        // Legacy set_indices with submesh >= 65535 must not null-deref
        uint32_t tri[3] = {0, 1, 2};
        m.set_indices(65535, 0, tri, 3, false, 0);
        m.set_indices(INT32_MAX, 0, tri, 3, false, 0);
        expect_eq(m.submesh_count(), 1, "legacy set_indices rejects submesh >= 65535");
    }

    // 3. Mixed legacy SetVertices / SetIndices + raw buffer mutations (no OOB, no stale submesh resurrection)
    {
        Mesh m;
        const intptr_t mp = reinterpret_cast<intptr_t>(&m);
        VertexAttributeDescriptor layout[] = {
            {0, int32_t(gfx::AttribFormat::Float32), 3, 0},
            {3, int32_t(gfx::AttribFormat::UNorm8), 4, 0},
        };
        ManagedSpanWrapper lspan{layout, 2};
        set_vb_params(mp, 3, &lspan);

        struct Vtx {
            float x, y, z;
            uint8_t r, g, b, a;
        };
        Vtx v3[3] = {{0, 0, 0, 255, 0, 0, 255}, {1, 0, 0, 0, 255, 0, 255}, {0, 1, 0, 0, 0, 255, 255}};
        FakeArray v3_arr{v3, 3};
        set_vb_data_arr(mp, 0, v3_arr.managed(), 0, 0, 3, sizeof(Vtx), 0);

        // Grow vertex_count_ via legacy set_channel(0, ...) from 3 -> 64; subsequent SetVertexBufferData must NOT OOB
        std::vector<Vector3> legacy_pos(64, Vector3{5.f, 6.f, 7.f});
        m.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(legacy_pos.data()), 64, true);
        expect_eq(m.vertex_count(), 64, "legacy set_channel grows vertex_count_ to 64");
        // Previously this would read 64 * 16 bytes from a 3 * 16 byte raw stream buffer!
        set_vb_data_arr(mp, 0, v3_arr.managed(), 0, 0, 3, sizeof(Vtx), 0);
        std::vector<uint8_t> pos_out;
        expect(m.get_channel(0, gfx::AttribFormat::Float32, 3, pos_out) && pos_out.size() == 64 * 12,
               "post-legacy SetVertexBufferData does not corrupt or OOB-read vertices");
        Vector3 p63{};
        std::memcpy(&p63, pos_out.data() + 63 * 12, 12);
        expect_near(p63.x, 5.0f, 1e-5f, "legacy vertex 63 untouched after invalidated raw VB write");

        // Submesh shrinkage must truncate descriptors so removed submesh cannot be resurrected by SetIndexBufferData
        set_ib_params(mp, 6, 0);
        uint16_t idx6[6] = {0, 1, 2, 3, 4, 5};
        FakeArray i6_arr{idx6, 6};
        set_ib_data_arr(mp, i6_arr.managed(), 0, 0, 6, sizeof(uint16_t), 0);
        SubMeshDescriptor s0{};
        s0.index_start = 0;
        s0.index_count = 3;
        SubMeshDescriptor s1{};
        s1.index_start = 3;
        s1.index_count = 3;
        set_submesh(mp, 0, &s0, 0);
        set_submesh(mp, 1, &s1, 0);
        expect_eq(m.submesh_count(), 2, "two submeshes set");

        m.set_submesh_count(1);
        expect_eq(m.submesh_count(), 1, "shrunk to 1 submesh");
        // Rewriting raw index buffer must NOT resurrect submesh 1!
        set_ib_data_arr(mp, i6_arr.managed(), 0, 0, 6, sizeof(uint16_t), 0);
        expect_eq(m.submesh_count(), 1, "SetIndexBufferData does not resurrect truncated submesh");
        // Growing back to 2 must leave submesh 1 empty (not stale descriptor from before shrinkage)
        m.set_submesh_count(2);
        SubMeshDescriptor got_new_s1{};
        get_submesh(mp, 1, &got_new_s1);
        expect_eq(got_new_s1.index_count, 0, "regrown submesh 1 has empty descriptor, not resurrected stale data");

        // Legacy set_indices must invalidate raw submesh descriptors
        uint32_t leg_idx[3] = {10, 11, 12};
        m.set_indices(0, 0, leg_idx, 3, true, 0);
        SubMeshDescriptor got_leg0{};
        get_submesh(mp, 0, &got_leg0);
        expect_eq(got_leg0.first_vertex, 10, "GetSubMesh reflects legacy set_indices firstVertex");
        expect_eq(got_leg0.vertex_count, 3, "GetSubMesh reflects legacy set_indices vertexCount");
        // Subsequent SetIndexBufferData after legacy set_indices must not resurrect old raw indices
        set_ib_data_arr(mp, i6_arr.managed(), 0, 0, 6, sizeof(uint16_t), 0);
        std::vector<uint32_t> check_leg;
        expect(m.get_indices(0, false, check_leg) && check_leg.size() == 3 && check_leg[0] == 10,
               "SetIndexBufferData does not clobber legacy set_indices after invalidation");

        // Regression: GetIndexStart must agree with noncontiguous explicit submesh descriptors (indexStart > 0 on submesh 0)
        auto get_index_start = test_icall<uint32_t (*)(intptr_t, int32_t)>(
            "UnityEngine.Mesh::GetIndexStartImpl_Injected(System.IntPtr,System.Int32)");
        if (get_index_start) {
            set_ib_params(mp, 6, 0);
            set_ib_data_arr(mp, i6_arr.managed(), 0, 0, 6, sizeof(uint16_t), 0);
            SubMeshDescriptor noncontig{};
            noncontig.index_start = 3;
            noncontig.index_count = 3;
            set_submesh(mp, 0, &noncontig, 0);
            expect_eq(get_index_start(mp, 0), uint32_t(3),
                      "GetIndexStartImpl agrees with noncontiguous SubMeshDescriptor indexStart=3 on submesh 0");
            SubMeshDescriptor got_nc{};
            get_submesh(mp, 0, &got_nc);
            expect_eq(got_nc.index_start, 3, "GetSubMesh agrees with GetIndexStartImpl indexStart=3");
        }

        // Regression: malformed SetVertexBufferParams (all-invalid or partially-invalid descriptors)
        // must be rejected BEFORE mutating existing vertex channels or vertex_count_.
        const int32_t prev_vc = m.vertex_count();
        expect_eq(prev_vc, 64, "pre-condition: mesh still has 64 vertices before invalid SetVertexBufferParams");
        VertexAttributeDescriptor all_bad[1] = {{99, 0, 3, 0}};
        ManagedSpanWrapper all_bad_span{all_bad, 1};
        set_vb_params(mp, 4, &all_bad_span);
        expect_eq(m.vertex_count(), 64, "all-invalid VertexAttributeDescriptor rejected without resetting vertex_count_");
        std::vector<uint8_t> still_pos;
        expect(m.get_channel(0, gfx::AttribFormat::Float32, 3, still_pos) && still_pos.size() == 64 * 12,
               "all-invalid VertexAttributeDescriptor preserves existing Position channel");

        VertexAttributeDescriptor partial_bad[2] = {{0, 0, 3, 0}, {1, 99, 3, 0}};
        ManagedSpanWrapper partial_bad_span{partial_bad, 2};
        set_vb_params(mp, 4, &partial_bad_span);
        expect_eq(m.vertex_count(), 64, "partially-invalid VertexAttributeDescriptor rejected without mutating mesh");

        ManagedSpanWrapper empty_span{nullptr, 0};
        set_vb_params(mp, 4, &empty_span);
        expect_eq(m.vertex_count(), 64, "empty VertexAttributeDesc with vertex_count>0 rejected without mutating mesh");

        // Regression 1: custom submesh bounds (DontRecalculateBounds) preserved when updating a sibling submesh
        // Regression 2: DontRecalculateBounds (flag 8) preserves caller-supplied firstVertex/vertexCount
        // Regression 3: SetIndexBufferParams resets subMeshCount to 1
        {
            Mesh bm;
            const intptr_t bmp = reinterpret_cast<intptr_t>(&bm);
            Vector3 pts[4] = {{0, 0, 0}, {2, 0, 0}, {0, 2, 0}, {4, 4, 0}};
            bm.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pts), 4, true);
            set_ib_params(bmp, 6, 0);
            uint16_t bidx[6] = {0, 1, 2, 1, 2, 3};
            FakeArray bidx_arr{bidx, 6};
            set_ib_data_arr(bmp, bidx_arr.managed(), 0, 0, 6, sizeof(uint16_t), 0);

            SubMeshDescriptor sm1{};
            sm1.bounds.center = {10.0f, 20.0f, 30.0f};
            sm1.bounds.extents = {5.0f, 6.0f, 7.0f};
            sm1.index_start = 3;
            sm1.index_count = 3;
            sm1.first_vertex = 0;
            sm1.vertex_count = 4;  // explicitly supplied with DontRecalculateBounds (8)
            set_submesh(bmp, 1, &sm1, 8);

            SubMeshDescriptor got_sm1{};
            get_submesh(bmp, 1, &got_sm1);
            expect_eq(got_sm1.first_vertex, 0, "DontRecalculateBounds preserves supplied firstVertex");
            expect_eq(got_sm1.vertex_count, 4, "DontRecalculateBounds preserves supplied vertexCount (not overwritten to 3)");
            expect_near(got_sm1.bounds.center.x, 10.0f, 1e-5f, "DontRecalculateBounds stores custom bounds center.x");

            // Now update sibling submesh 0 WITH default bounds recalculation (flags=0).
            // Submesh 1's custom bounds must remain untouched!
            SubMeshDescriptor sm0{};
            sm0.index_start = 0;
            sm0.index_count = 3;
            set_submesh(bmp, 0, &sm0, 0);

            SubMeshDescriptor got_sm0{};
            get_submesh(bmp, 0, &got_sm0);
            get_submesh(bmp, 1, &got_sm1);
            expect_near(got_sm0.bounds.center.x, 1.0f, 1e-5f, "sibling submesh 0 recalculated its own bounds");
            expect_near(got_sm1.bounds.center.x, 10.0f, 1e-5f,
                        "updating sibling submesh 0 preserves submesh 1 custom bounds center.x");
            expect_near(got_sm1.bounds.extents.z, 7.0f, 1e-5f,
                        "updating sibling submesh 0 preserves submesh 1 custom bounds extents.z");
            expect_eq(bm.submesh_count(), 2, "two-submesh mesh before SetIndexBufferParams reset");

            // Regression 4: partial SetIndexBufferData upload overlapping ONLY submesh 0 must NOT
            // reapply or overwrite untouched submesh 1's custom bounds or vertex range.
            uint16_t partial_idx[3] = {0, 2, 1};
            FakeArray partial_arr{partial_idx, 3};
            set_ib_data_arr(bmp, partial_arr.managed(), 0, 0, 3, sizeof(uint16_t), 0);
            get_submesh(bmp, 1, &got_sm1);
            expect_near(got_sm1.bounds.center.x, 10.0f, 1e-5f,
                        "partial SetIndexBufferData on submesh 0 preserves untouched submesh 1 bounds.center.x");
            expect_eq(got_sm1.first_vertex, 0,
                      "partial SetIndexBufferData on submesh 0 preserves untouched submesh 1 firstVertex");
            expect_eq(got_sm1.vertex_count, 4,
                      "partial SetIndexBufferData on submesh 0 preserves untouched submesh 1 vertexCount");

            // Reinitializing the index buffer with SetIndexBufferParams must reset subMeshCount to 1.
            set_ib_params(bmp, 3, 0);
            expect_eq(bm.submesh_count(), 1, "SetIndexBufferParams resets subMeshCount to 1");
        }
    }
}

// --- Bounds.ClosestPoint, Hash128, ColorUtility, GeometryUtility --------------------------------

void test_math_u6_icalls() {
    auto closest = test_icall<void (*)(const Bounds*, const Vector3*, Vector3*)>(
        "UnityEngine.Bounds::ClosestPoint_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&,UnityEngine.Vector3&)");
    auto hash_to_str = test_icall<void (*)(const Hash128*, ManagedSpanWrapper*)>(
        "UnityEngine.Hash128::Hash128ToStringImpl_Injected(UnityEngine.Hash128&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto hash_parse = test_icall<void (*)(const ManagedSpanWrapper*, Hash128*)>(
        "UnityEngine.Hash128::Parse_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)");
    auto parse_html = test_icall<bool (*)(const ManagedSpanWrapper*, Color32*)>(
        "UnityEngine.ColorUtility::DoTryParseHtmlColor_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Color32&)");
    auto extract_planes = test_icall<void (*)(BlittableArrayWrapper*, const Matrix4*)>(
        "UnityEngine.GeometryUtility::Internal_ExtractPlanes_Injected(UnityEngine.Bindings.BlittableArrayWrapper&,UnityEngine.Matrix4x4&)");
    auto test_planes = test_icall<bool (*)(const ManagedSpanWrapper*, const Bounds*)>(
        "UnityEngine.GeometryUtility::TestPlanesAABB_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bounds&)");
    if (radical::test::g_failures) return;

    // Bounds.ClosestPoint
    const Bounds b{{1.0f, 2.0f, 3.0f}, {2.0f, 3.0f, 4.0f}};  // min (-1,-1,-1), max (3,5,7)
    Vector3 inside{0.5f, 2.5f, 0.0f}, outside{-10.0f, 20.0f, 3.0f}, ret{};
    closest(&b, &inside, &ret);
    expect_near(ret.x, 0.5f, 1e-6f, "ClosestPoint inside x");
    expect_near(ret.y, 2.5f, 1e-6f, "ClosestPoint inside y");
    expect_near(ret.z, 0.0f, 1e-6f, "ClosestPoint inside z");
    closest(&b, &outside, &ret);
    expect_near(ret.x, -1.0f, 1e-6f, "ClosestPoint clamps low x");
    expect_near(ret.y, 5.0f, 1e-6f, "ClosestPoint clamps high y");
    expect_near(ret.z, 3.0f, 1e-6f, "ClosestPoint keeps in-range z");

    // Hash128 Parse & ToString round-trip
    std::u16string hex_in = u"0123456789ABCDEFfedcba9876543210";
    ManagedSpanWrapper hex_span{hex_in.data(), int32_t(hex_in.size())};
    Hash128 h{};
    hash_parse(&hex_span, &h);
    ManagedSpanWrapper out_span{};
    hash_to_str(&h, &out_span);
    expect_eq(consume_out_span(out_span), std::string("0123456789abcdeffedcba9876543210"),
              "Hash128 Parse + ToString round-trip");

    std::u16string short_hex = u"ab1";
    ManagedSpanWrapper short_span{short_hex.data(), int32_t(short_hex.size())};
    Hash128 hs{};
    hash_parse(&short_span, &hs);
    hash_to_str(&hs, &out_span);
    expect_eq(consume_out_span(out_span), std::string("ab100000000000000000000000000000"),
              "Hash128 Parse pads trailing nibbles with zero");

    // ColorUtility
    std::u16string col_str = u"#12345678";
    ManagedSpanWrapper col_span{col_str.data(), int32_t(col_str.size())};
    Color32 c{};
    expect(parse_html(&col_span, &c) && c.r == 0x12 && c.g == 0x34 && c.b == 0x56 && c.a == 0x78,
           "ColorUtility parses #RRGGBBAA via ManagedSpanWrapper");
    std::u16string bad_col = u"notacolor";
    ManagedSpanWrapper bad_span{bad_col.data(), int32_t(bad_col.size())};
    expect(!parse_html(&bad_span, &c), "ColorUtility rejects invalid color string");

    // GeometryUtility
    const Matrix4 proj = Matrix4::ortho(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
    Plane planes[6]{};
    BlittableArrayWrapper plane_wrap{planes, 6, 0};
    extract_planes(&plane_wrap, &proj);
    ManagedSpanWrapper planes_span{planes, 6};
    Bounds box_in{{0.0f, 0.0f, -5.0f}, {1.0f, 1.0f, 1.0f}};
    Bounds box_out{{50.0f, 0.0f, -5.0f}, {1.0f, 1.0f, 1.0f}};
    expect(test_planes(&planes_span, &box_in), "TestPlanesAABB accepts box inside ortho frustum");
    expect(!test_planes(&planes_span, &box_out), "TestPlanesAABB rejects box outside ortho frustum");
}

// --- Camera, Transform, SceneUtility, Shader, CommandBuffer, CollisionModule --------------------

void test_class2_wrappers() {
    auto cam_set_proj = test_icall<void (*)(intptr_t, const Matrix4*)>(
        "UnityEngine.Camera::set_projectionMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)");
    auto cam_reset_proj = test_icall<void (*)(intptr_t)>("UnityEngine.Camera::ResetProjectionMatrix_Injected(System.IntPtr)");
    auto cam_set_w2c = test_icall<void (*)(intptr_t, const Matrix4*)>(
        "UnityEngine.Camera::set_worldToCameraMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)");
    auto cam_copy = test_icall<void (*)(intptr_t, intptr_t)>("UnityEngine.Camera::CopyFrom_Injected(System.IntPtr,System.IntPtr)");
    auto cam_get_tsm = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Camera::get_transparencySortMode_Injected(System.IntPtr)");
    auto cam_set_tsm = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Camera::set_transparencySortMode_Injected(System.IntPtr,UnityEngine.TransparencySortMode)");
    auto rot_around = test_icall<void (*)(intptr_t, const Vector3*, float)>(
        "UnityEngine.Transform::RotateAroundInternal_Injected(System.IntPtr,UnityEngine.Vector3&,System.Single)");
    auto scene_path = test_icall<void (*)(int32_t, ManagedSpanWrapper*)>(
        "UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto set_global_lod = test_icall<void (*)(int32_t)>("UnityEngine.Shader::set_globalMaximumLOD(System.Int32)");
    auto get_global_lod = test_icall<int32_t (*)()>("UnityEngine.Shader::get_globalMaximumLOD()");
    auto cb_init = test_icall<intptr_t (*)()>("UnityEngine.Rendering.CommandBuffer::InitBuffer()");
    auto cb_set_float = test_icall<void (*)(intptr_t, int32_t, float)>(
        "UnityEngine.Rendering.CommandBuffer::SetGlobalFloat_Injected(System.IntPtr,System.Int32,System.Single)");
    auto cb_validate = test_icall<bool (*)(intptr_t, int32_t, int32_t)>(
        "UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags_Injected(System.IntPtr,UnityEngine.Rendering.CommandBufferExecutionFlags,UnityEngine.Rendering.CommandBufferExecutionFlags)");
    auto cb_clear = test_icall<void (*)(intptr_t)>("UnityEngine.Rendering.CommandBuffer::Clear_Injected(System.IntPtr)");
    auto cb_release = test_icall<void (*)(intptr_t)>("UnityEngine.Rendering.CommandBuffer::ReleaseBuffer_Injected(System.IntPtr)");
    auto gfx_exec_cb = test_icall<void (*)(intptr_t)>("UnityEngine.Graphics::ExecuteCommandBuffer_Injected(System.IntPtr)");
    auto col_set_enabled = test_icall<void (*)(Il2CppObject**, bool)>(
        "UnityEngine.ParticleSystem/CollisionModule::set_enabled(System.Boolean)");
    auto col_get_enabled = test_icall<bool (*)(Il2CppObject**)>(
        "UnityEngine.ParticleSystem/CollisionModule::get_enabled_Injected(UnityEngine.ParticleSystem/CollisionModule&)");
    auto get_col_events = test_icall<int32_t (*)(intptr_t, intptr_t, BlittableListWrapper*)>(
        "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEvents_Injected(System.IntPtr,System.IntPtr,UnityEngine.Bindings.BlittableListWrapper&)");
    if (radical::test::g_failures) return;

    // Camera
    Camera c1, c2;
    const Matrix4 custom = Matrix4::ortho(-2.f, 2.f, -2.f, 2.f, 0.5f, 50.f);
    cam_set_proj(reinterpret_cast<intptr_t>(&c1), &custom);
    cam_set_w2c(reinterpret_cast<intptr_t>(&c1), &custom);
    cam_set_tsm(reinterpret_cast<intptr_t>(&c1), 2);  // TransparencySortMode.Orthographic
    expect(c1.has_custom_projection && c1.has_custom_world_to_camera, "Camera custom matrices set");
    expect_eq(cam_get_tsm(reinterpret_cast<intptr_t>(&c1)), 2, "Camera transparencySortMode round-trip");
    cam_copy(reinterpret_cast<intptr_t>(&c2), reinterpret_cast<intptr_t>(&c1));
    expect(c2.has_custom_projection && c2.transparency_sort_mode == 2, "Camera CopyFrom copies custom proj & sort mode");
    cam_reset_proj(reinterpret_cast<intptr_t>(&c1));
    expect(!c1.has_custom_projection, "Camera ResetProjectionMatrix clears custom projection");

    // Transform.RotateAroundInternal_Injected
    Transform tr;
    const Vector3 axis{0.0f, 0.0f, 1.0f};
    rot_around(reinterpret_cast<intptr_t>(&tr), &axis, unity_math::kPi * 0.5f);
    expect_near(tr.rotation().z, std::sin(unity_math::kPi * 0.25f), 1e-5f, "RotateAroundInternal rotates transform");

    // SceneUtility
    const std::vector<std::string> scenes = {"Assets/Scenes/Menu.unity", "Assets/Scenes/Level1.unity"};
    bindings::set_build_scenes_for_test(&scenes);
    ManagedSpanWrapper sp{};
    scene_path(1, &sp);
    expect_eq(consume_out_span(sp), std::string("Assets/Scenes/Level1.unity"), "GetScenePathByBuildIndex_Injected");
    bindings::set_build_scenes_for_test(nullptr);

    // Shader globalMaximumLOD
    set_global_lod(300);
    expect_eq(get_global_lod(), 300, "Shader globalMaximumLOD round-trip");

    // CommandBuffer + Graphics.ExecuteCommandBuffer
    const intptr_t cb = cb_init();
    expect(cb != 0, "CommandBuffer InitBuffer succeeds");
    expect(cb_validate(cb, 0, 1), "CommandBuffer ValidateAgainstExecutionFlags");
    const int32_t pid = property_id("_TestCmdBufFloat");
    cb_set_float(cb, pid, 42.5f);
    gfx_exec_cb(cb);
    const PropValue* pv = global_properties().find(pid);
    expect(pv != nullptr && std::fabs(pv->as_float() - 42.5f) < 1e-5f,
           "Graphics.ExecuteCommandBuffer_Injected executes recorded SetGlobalFloat");
    cb_clear(cb);
    cb_release(cb);

    // CollisionModule & GetCollisionEvents_Injected
    particles::ParticleSystem ps;
    Il2CppObject* ps_wrap = make_wrapper(&ps);
    col_set_enabled(&ps_wrap, true);
    expect(col_get_enabled(&ps_wrap), "CollisionModule.set_enabled(true) updates config");
    col_set_enabled(&ps_wrap, false);
    expect(!col_get_enabled(&ps_wrap), "CollisionModule.set_enabled(false) updates config");

    uint8_t dummy_buf[40 * 4]{};
    BlittableListWrapper list_w{{dummy_buf, 4, 0}, 3};
    expect_eq(get_col_events(reinterpret_cast<intptr_t>(&ps), 0, &list_w), 0, "GetCollisionEvents_Injected returns 0");
    expect_eq(list_w.list_size, 0, "GetCollisionEvents_Injected clears list_size");
}

// --- AudioSource, TextMesh, SortingGroup + Renderer ---------------------------------------------

void test_audio_textmesh_sorting_group() {
    auto get_res = test_icall<intptr_t (*)(intptr_t)>("UnityEngine.AudioSource::get_resource_Injected(System.IntPtr)");
    auto get_curve = test_icall<intptr_t (*)(intptr_t, int32_t)>(
        "UnityEngine.AudioSource::GetCustomCurveHelper_Injected(System.IntPtr,UnityEngine.AudioSourceCurveType)");
    auto tm_get_text = test_icall<void (*)(intptr_t, ManagedSpanWrapper*)>(
        "UnityEngine.TextMesh::get_text_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto tm_set_text = test_icall<void (*)(intptr_t, ManagedSpanWrapper*)>(
        "UnityEngine.TextMesh::set_text_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto tm_get_color = test_icall<void (*)(intptr_t, Color*)>(
        "UnityEngine.TextMesh::get_color_Injected(System.IntPtr,UnityEngine.Color&)");
    auto tm_set_color = test_icall<void (*)(intptr_t, const Color*)>(
        "UnityEngine.TextMesh::set_color_Injected(System.IntPtr,UnityEngine.Color&)");
    auto tm_get_cs = test_icall<float (*)(intptr_t)>("UnityEngine.TextMesh::get_characterSize_Injected(System.IntPtr)");
    auto tm_set_cs = test_icall<void (*)(intptr_t, float)>(
        "UnityEngine.TextMesh::set_characterSize_Injected(System.IntPtr,System.Single)");
    auto tm_set_fs = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.TextMesh::set_fontSize_Injected(System.IntPtr,System.Int32)");
    auto tm_get_fs = test_icall<int32_t (*)(intptr_t)>("UnityEngine.TextMesh::get_fontSize_Injected(System.IntPtr)");
    auto sg_invalid = test_icall<int32_t (*)()>("UnityEngine.Rendering.SortingGroup::get_invalidSortingGroupID()");
    auto sg_get_order = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortingOrder_Injected(System.IntPtr)");
    auto sg_set_order = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Rendering.SortingGroup::set_sortingOrder_Injected(System.IntPtr,System.Int32)");
    auto sg_get_layer = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Rendering.SortingGroup::get_sortingLayerID_Injected(System.IntPtr)");
    auto sg_set_layer = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Rendering.SortingGroup::set_sortingLayerID_Injected(System.IntPtr,System.Int32)");
    auto sg_get_idx = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Rendering.SortingGroup::get_index_Injected(System.IntPtr)");
    auto sg_by_idx = test_icall<intptr_t (*)(int32_t)>(
        "UnityEngine.Rendering.SortingGroup::GetSortingGroupByIndex_Injected(System.Int32)");
    auto rend_sg_id = test_icall<int32_t (*)(intptr_t)>("UnityEngine.Renderer::get_sortingGroupID_Injected(System.IntPtr)");
    auto rend_sg_order = test_icall<int32_t (*)(intptr_t)>(
        "UnityEngine.Renderer::get_sortingGroupOrder_Injected(System.IntPtr)");
    if (radical::test::g_failures) return;

    // AudioSource.resource & GetCustomCurveHelper
    audio::AudioSourceComponent src;
    AudioClip clip;
    Il2CppObject* clip_wrap = make_wrapper(&clip);
    src.clip = &clip;
    src.spatial.blend = 0.75f;
    src.spatial.spread = 90.0f;
    src.spatial.zone_mix = 0.5f;

    const intptr_t res_h = get_res(reinterpret_cast<intptr_t>(&src));
    expect(resolve_handle(res_h) == clip_wrap, "AudioSource.get_resource_Injected returns clip wrapper");

    const intptr_t c_rolloff = get_curve(reinterpret_cast<intptr_t>(&src), 0);
    const intptr_t c_blend = get_curve(reinterpret_cast<intptr_t>(&src), 1);
    const intptr_t c_zone = get_curve(reinterpret_cast<intptr_t>(&src), 2);
    const intptr_t c_spread = get_curve(reinterpret_cast<intptr_t>(&src), 3);
    expect(c_rolloff != 0 && c_blend != 0 && c_zone != 0 && c_spread != 0, "GetCustomCurveHelper returns valid handles");
    expect_near(evaluate_animation_curve(c_blend, 0.5f), 0.75f, 1e-5f, "SpatialBlend scalar fallback curve");
    expect_near(evaluate_animation_curve(c_zone, 0.5f), 0.5f, 1e-5f, "ReverbZoneMix scalar fallback curve");
    expect_near(evaluate_animation_curve(c_spread, 0.5f), 0.25f, 1e-5f, "Spread scalar fallback curve in turns");
    destroy_animation_curve(c_rolloff);
    destroy_animation_curve(c_blend);
    destroy_animation_curve(c_zone);
    destroy_animation_curve(c_spread);

    // TextMesh + immediate teardown on retire / destruction
    {
        const size_t base_tm_count = text::text_mesh_live_count_for_test();
        auto* tm = new Placeholder();
        tm->serialized_class_id = 102;
        const intptr_t tm_ptr = reinterpret_cast<intptr_t>(tm);
        std::u16string hello = u"Hello 2D";
        ManagedSpanWrapper hello_span{hello.data(), int32_t(hello.size())};
        tm_set_text(tm_ptr, &hello_span);
        ManagedSpanWrapper got_text{};
        tm_get_text(tm_ptr, &got_text);
        expect_eq(consume_out_span(got_text), std::string("Hello 2D"), "TextMesh text round-trip");

        const Color want_col{0.2f, 0.4f, 0.6f, 0.8f};
        tm_set_color(tm_ptr, &want_col);
        Color got_col{};
        tm_get_color(tm_ptr, &got_col);
        expect_near(got_col.r, 0.2f, 1e-5f, "TextMesh color.r");
        expect_near(got_col.a, 0.8f, 1e-5f, "TextMesh color.a");

        tm_set_cs(tm_ptr, 0.25f);
        expect_near(tm_get_cs(tm_ptr), 0.25f, 1e-5f, "TextMesh characterSize round-trip");
        tm_set_fs(tm_ptr, 24);
        expect_eq(tm_get_fs(tm_ptr), 24, "TextMesh fontSize round-trip");
        expect_eq(text::text_mesh_live_count_for_test(), base_tm_count + 1, "TextMesh entry live before retire");

        retire_object(tm);
        expect_eq(text::text_mesh_live_count_for_test(), base_tm_count,
                  "TextMesh entry immediately removed on retire_object without subsequent edits");
        flush_graveyard();
    }

    // SortingGroup + Renderer hierarchy lookup
    expect_eq(sg_invalid(), 0, "SortingGroup.invalidSortingGroupID is 0");
    GameObject parent_go, child_go;
    Transform parent_tr, child_tr;
    parent_go.add_component(&parent_tr);
    child_go.add_component(&child_tr);
    child_tr.set_parent(&parent_tr, false);

    SortingGroup sg;
    parent_go.add_component(&sg);
    Il2CppObject* sg_wrap = make_wrapper(&sg);

    SpriteRenderer sr;
    sr.sorting_order = 17;
    child_go.add_component(&sr);

    const intptr_t sg_ptr = reinterpret_cast<intptr_t>(&sg);
    sg_set_order(sg_ptr, 5);
    sg_set_layer(sg_ptr, 12345);
    expect_eq(sg_get_order(sg_ptr), 5, "SortingGroup sortingOrder round-trip");
    expect_eq(sg_get_layer(sg_ptr), 12345, "SortingGroup sortingLayerID round-trip");

    const int32_t idx = sg_get_idx(sg_ptr);
    expect(idx >= 0, "SortingGroup gets valid non-negative index");
    expect(resolve_handle(sg_by_idx(idx)) == sg_wrap, "GetSortingGroupByIndex returns SortingGroup wrapper");

    const int32_t sr_sg_id = rend_sg_id(reinterpret_cast<intptr_t>(&sr));
    expect(sr_sg_id != sg_invalid() && sr_sg_id == idx + 1, "Renderer inherits enclosing SortingGroup ID");
    expect_eq(rend_sg_order(reinterpret_cast<intptr_t>(&sr)), 17, "Renderer sortingGroupOrder returns sorting_order");

    sg.enabled = false;
    expect_eq(rend_sg_id(reinterpret_cast<intptr_t>(&sr)), sg_invalid(),
              "Disabled SortingGroup returns invalidSortingGroupID for child Renderer");
    sg.enabled = true;
    expect_eq(rend_sg_id(reinterpret_cast<intptr_t>(&sr)), idx + 1,
              "Re-enabled SortingGroup restores child Renderer sortingGroupID");
}

void test_command_buffer_state_and_rt_resolution() {
    auto cb_init = test_icall<intptr_t (*)()>("UnityEngine.Rendering.CommandBuffer::InitBuffer()");
    auto cb_release = test_icall<void (*)(intptr_t)>("UnityEngine.Rendering.CommandBuffer::ReleaseBuffer_Injected(System.IntPtr)");
    auto cb_clear = test_icall<void (*)(intptr_t)>("UnityEngine.Rendering.CommandBuffer::Clear_Injected(System.IntPtr)");
    auto cb_set_float = test_icall<void (*)(intptr_t, int32_t, float)>(
        "UnityEngine.Rendering.CommandBuffer::SetGlobalFloat_Injected(System.IntPtr,System.Int32,System.Single)");
    auto cb_set_tex = test_icall<void (*)(intptr_t, int32_t, const RenderTargetIdentifier*, int32_t)>(
        "UnityEngine.Rendering.CommandBuffer::SetGlobalTexture_Impl_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTextureSubElement)");
    auto cb_set_rt = test_icall<void (*)(intptr_t, const RenderTargetIdentifier*, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal_Injected(System.IntPtr,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction)");
    auto cb_set_vp = test_icall<void (*)(intptr_t, const Rect*)>(
        "UnityEngine.Rendering.CommandBuffer::SetViewport_Injected(System.IntPtr,UnityEngine.Rect&)");
    auto cb_set_vp_mat = test_icall<void (*)(intptr_t, const Matrix4*, const Matrix4*)>(
        "UnityEngine.Rendering.CommandBuffer::SetViewProjectionMatrices_Injected(System.IntPtr,UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)");
    auto cb_get_temp = test_icall<void (*)(intptr_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
                                           bool, int32_t, bool, int32_t)>(
        "UnityEngine.Rendering.CommandBuffer::GetTemporaryRT_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,UnityEngine.FilterMode,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.GraphicsFormat,System.Int32,System.Boolean,UnityEngine.RenderTextureMemoryless,System.Boolean,UnityEngine.Rendering.ShadowSamplingMode)");
    auto cb_rel_temp = test_icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Rendering.CommandBuffer::ReleaseTemporaryRT_Injected(System.IntPtr,System.Int32)");
    auto gfx_exec_cb = test_icall<void (*)(intptr_t)>("UnityEngine.Graphics::ExecuteCommandBuffer_Injected(System.IntPtr)");
    auto cam_add_cb = test_icall<void (*)(intptr_t, int32_t, intptr_t)>(
        "UnityEngine.Camera::AddCommandBufferImpl_Injected(System.IntPtr,UnityEngine.Rendering.CameraEvent,System.IntPtr)");
    auto cam_rem_cb = test_icall<void (*)(intptr_t, int32_t, intptr_t)>(
        "UnityEngine.Camera::RemoveCommandBufferImpl_Injected(System.IntPtr,UnityEngine.Rendering.CameraEvent,System.IntPtr)");
    if (radical::test::g_failures) return;

    struct StubDevice final : gfx::Device {
        int cur_w = 320, cur_h = 180;
        std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
            auto t = std::make_unique<gfx::Texture>();
            t->desc = d;
            return t;
        }
        void update_texture(gfx::Texture*, int, const void*, size_t) override {}
        void generate_mips(gfx::Texture*) override {}
        std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void*,
                                                   gfx::BufferUsage u) override {
            auto b = std::make_unique<gfx::Buffer>();
            b->kind = k;
            b->usage = u;
            b->size = sz;
            return b;
        }
        bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
        bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
        uint64_t insert_fence() override { return 1; }
        bool fence_done(uint64_t) override { return true; }
        std::unique_ptr<gfx::Program> create_program(gfx::Stage st, const void*, size_t,
                                                     const gfx::ProgramLayout*) override {
            auto p = std::make_unique<gfx::Program>();
            p->stage = st;
            return p;
        }
        void set_render_target(gfx::Texture* color, gfx::Texture*) override {
            cur_w = color ? color->desc.width : 320;
            cur_h = color ? color->desc.height : 180;
        }
        void target_size(int& w, int& h) const override { w = cur_w; h = cur_h; }
        void set_viewport(const gfx::Viewport&) override {}
        void set_scissor(const gfx::Viewport&) override {}
        void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
        void set_constants(gfx::Stage, int, const void*, size_t) override {}
        void set_texture(gfx::Stage, int, gfx::Texture*) override {}
        void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
        void draw(const gfx::DrawCall&) override {}
        void backbuffer_size(int& w, int& h) const override { w = 320; h = 180; }
        void resize(int, int) override {}
        void present(int) override {}
        bool pump_events() override { return true; }
        bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
        void copy_texture(gfx::Texture*, gfx::Texture*) override {}
    } dev;

    set_device_for_test(&dev);

    RenderTexture orig_rt, explicit_rt;
    orig_rt.width = 400;
    orig_rt.height = 240;
    explicit_rt.width = 128;
    explicit_rt.height = 64;
    Texture2D tex2d;
    tex2d.width = 32;
    tex2d.height = 32;

    set_active_target(&orig_rt);
    const Rect orig_vp{10.f, 20.f, 200.f, 100.f};
    gl_viewport(orig_vp);
    const Matrix4 orig_view = Matrix4::trs({1.f, 2.f, 3.f}, {0.f, 0.f, 0.f, 1.f}, {1.f, 1.f, 1.f});
    const Matrix4 orig_proj = Matrix4::ortho(-5.f, 5.f, -5.f, 5.f, 0.1f, 50.f);
    const Matrix4 orig_world = Matrix4::identity();
    set_render_matrices(orig_view, orig_proj, orig_world);

    const intptr_t cb = cb_init();
    const int32_t pid_bindable = property_id("_TestBindableTex");
    const int32_t pid_rt_explicit = property_id("_TestExplicitRT");
    const int32_t pid_after_none = property_id("_TestAfterNone");
    const int32_t pid_active_after_rt = property_id("_TestActiveAfterRT");
    const int32_t pid_tmp = property_id("_TestTempRTProp");
    const int32_t pid_tmp_cam = property_id("_TestTempRTCamRel");
    const int32_t pid_active_after_rel = property_id("_TestActiveAfterRel");

    // 1. BuiltinRenderTextureType enum values: BindableTexture (-1), RenderTexture (-2), None (0), CurrentActive (1)
    const RenderTargetIdentifier rti_bindable{-1, 0, tex2d.instance_id, 0, 0, -1, 0};
    const RenderTargetIdentifier rti_explicit_rt{-2, 0, explicit_rt.instance_id, 0, 0, -1, 0};
    const RenderTargetIdentifier rti_none_with_id{0, 0, explicit_rt.instance_id, 0, 0, -1, 0};
    const RenderTargetIdentifier rti_current{1, 0, 0, 0, 0, -1, 0};
    const RenderTargetIdentifier rti_tmp{-4, pid_tmp, 0, 0, 0, -1, 0};

    // SetGlobalTexture with BindableTexture (-1) and RenderTexture (-2)
    cb_set_tex(cb, pid_bindable, &rti_bindable, 3);
    cb_set_tex(cb, pid_rt_explicit, &rti_explicit_rt, 3);
    // SetRenderTarget with RenderTexture (-2), capture CurrentActive, then SetRenderTarget with None (0) -> backbuffer
    cb_set_rt(cb, &rti_explicit_rt, 0, 0, 0, 0);
    cb_set_tex(cb, pid_active_after_rt, &rti_current, 3);
    cb_set_rt(cb, &rti_none_with_id, 0, 0, 0, 0);
    // BuiltinRenderTextureType.None (0) must NOT resolve instance_id; active_target is now nullptr (backbuffer)
    global_properties().set_texture(pid_after_none, &tex2d);
    cb_set_tex(cb, pid_after_none, &rti_none_with_id, 3);  // resolve_tex returns nullptr -> does not resolve explicit_rt

    // Mutate viewport and view/proj matrices inside CommandBuffer
    const Rect inner_vp{0.f, 0.f, 64.f, 64.f};
    cb_set_vp(cb, &inner_vp);
    const Matrix4 inner_view = Matrix4::trs({9.f, 8.f, 7.f}, {0.f, 0.f, 0.f, 1.f}, {1.f, 1.f, 1.f});
    const Matrix4 inner_proj = Matrix4::ortho(-1.f, 1.f, -1.f, 1.f, 1.f, 10.f);
    cb_set_vp_mat(cb, &inner_view, &inner_proj);

    // 2. Camera-relative (-1, -1) temp RT uses active RT / screen dimensions (NOT hardcoded 256x256)
    //    and forwards requested depthStencilFormat & MSAA sample count!
    cb_set_rt(cb, &rti_explicit_rt, 0, 0, 0, 0);  // 128x64 active
    cb_get_temp(cb, pid_tmp_cam, -1, -1, 1, 8, 93, 4, false, 0, false, 2);  // D24_UNorm_S8_UInt (93), 4x MSAA

    // 3. Duplicate GetTemporaryRT under same property ID releases previous temp RT without leaking,
    //    and ReleaseTemporaryRT while active unbinds cleanly before releasing!
    cb_get_temp(cb, pid_tmp, 48, 32, 1, 8, 0, 1, false, 0, false, 2);
    cb_set_rt(cb, &rti_tmp, 0, 0, 0, 0);
    cb_get_temp(cb, pid_tmp, 48, 32, 1, 8, 0, 1, false, 0, false, 2);  // should release & reuse the first 48x32 RT!
    cb_set_rt(cb, &rti_tmp, 0, 0, 0, 0);
    cb_rel_temp(cb, pid_tmp);  // active_target was tmp -> must unbind to orig_rt before releasing!
    cb_set_tex(cb, pid_active_after_rel, &rti_current, 3);

    gfx_exec_cb(cb);

    auto bound_tex = [](int32_t id) -> Texture* {
        const PropValue* pv = global_properties().find(id);
        return pv ? pv->texture() : nullptr;
    };

    expect(bound_tex(pid_bindable) == &tex2d, "BuiltinRenderTextureType.BindableTexture (-1) resolves Texture2D");
    expect(bound_tex(pid_rt_explicit) == &explicit_rt,
           "BuiltinRenderTextureType.RenderTexture (-2) resolves RenderTexture");
    expect(bound_tex(pid_active_after_rt) == &explicit_rt,
           "SetRenderTarget with RenderTexture (-2) binds explicit RenderTexture (not backbuffer)");
    expect(bound_tex(pid_after_none) == &tex2d,
           "BuiltinRenderTextureType.None (0) does not mistakenly resolve instance_id");

    auto* cam_rel_rt = fast_object_cast<RenderTexture>(bound_tex(pid_tmp_cam));
    expect(cam_rel_rt != nullptr && cam_rel_rt->width == 128 && cam_rel_rt->height == 64,
           "GetTemporaryRT(-1, -1) uses active render target size (128x64), not hardcoded 256x256");
    expect(cam_rel_rt != nullptr && cam_rel_rt->depth_format == 93 && cam_rel_rt->msaa == 4,
           "GetTemporaryRT preserves requested depthStencilFormat (93) and MSAA (4)");
    expect(cam_rel_rt != nullptr && !cam_rel_rt->temporary_in_use,
           "CommandBuffer releases unreleased temporary RTs on exit");

    auto* dup_tmp_rt = fast_object_cast<RenderTexture>(bound_tex(pid_tmp));
    expect(dup_tmp_rt != nullptr && !dup_tmp_rt->temporary_in_use,
           "duplicate GetTemporaryRT + ReleaseTemporaryRT returns temporary RT to pool");
    expect(bound_tex(pid_active_after_rel) == &orig_rt,
           "ReleaseTemporaryRT unbinds currently active temporary RT cleanly");

    // Verify RAII restoration of active target, viewport, and matrices!
    expect(active_target() == &orig_rt, "ExecuteCommandBuffer restores active render target");
    const Rect restored_vp = pixel_viewport();
    expect_near(restored_vp.x, orig_vp.x, 1e-4f, "ExecuteCommandBuffer restores viewport x");
    expect_near(restored_vp.y, orig_vp.y, 1e-4f, "ExecuteCommandBuffer restores viewport y");
    expect_near(restored_vp.width, orig_vp.width, 1e-4f, "ExecuteCommandBuffer restores viewport width");
    expect_near(restored_vp.height, orig_vp.height, 1e-4f, "ExecuteCommandBuffer restores viewport height");
    Matrix4 rv, rp, rw;
    get_render_matrices(rv, rp, rw);
    expect(std::memcmp(&rv, &orig_view, sizeof(Matrix4)) == 0, "ExecuteCommandBuffer restores view matrix");
    expect(std::memcmp(&rp, &orig_proj, sizeof(Matrix4)) == 0, "ExecuteCommandBuffer restores projection matrix");

    if (cam_rel_rt) retire_object(cam_rel_rt);
    if (dup_tmp_rt && dup_tmp_rt != cam_rel_rt) retire_object(dup_tmp_rt);
    cb_clear(cb);

    // 4. Camera AddCommandBufferImpl_Injected keeps native CommandBuffer alive across ReleaseBuffer_Injected
    {
        auto* cam = new Camera();
        const int32_t pid_life = property_id("_TestCamCBLife");
        cb_set_float(cb, pid_life, 77.25f);
        cam_add_cb(reinterpret_cast<intptr_t>(cam), 16, cb);
        // Simulate GC finalizer releasing the managed CommandBuffer while camera still holds it.
        cb_release(cb);
        // Native CommandBuffer must still be alive and executable while camera holds a ref!
        global_properties().set_float(pid_life, 0.0f);
        gfx_exec_cb(cb);
        const PropValue* pv = global_properties().find(pid_life);
        expect(pv != nullptr && std::fabs(pv->as_float() - 77.25f) < 1e-5f,
               "AddCommandBufferImpl_Injected keeps native CommandBuffer alive across ReleaseBuffer_Injected");

        // Removing from camera releases the final ref and destroys the native buffer.
        cam_rem_cb(reinterpret_cast<intptr_t>(cam), 16, cb);
        global_properties().set_float(pid_life, 0.0f);
        gfx_exec_cb(cb);
        pv = global_properties().find(pid_life);
        expect(pv != nullptr && std::fabs(pv->as_float() - 0.0f) < 1e-5f,
               "RemoveCommandBufferImpl_Injected releases final ref and destroys native CommandBuffer");
        retire_object(cam);
    }

    // Also test camera retirement releasing the CommandBuffer ref
    {
        const intptr_t cb2 = cb_init();
        auto* cam2 = new Camera();
        const int32_t pid_life2 = property_id("_TestCamCBLife2");
        cb_set_float(cb2, pid_life2, 88.5f);
        cam_add_cb(reinterpret_cast<intptr_t>(cam2), 16, cb2);
        cb_release(cb2);
        retire_object(cam2);
        global_properties().set_float(pid_life2, 0.0f);
        gfx_exec_cb(cb2);
        const PropValue* pv = global_properties().find(pid_life2);
        expect(pv != nullptr && std::fabs(pv->as_float() - 0.0f) < 1e-5f,
               "Camera retire releases attached CommandBuffer ref and destroys native buffer");
    }

    set_active_target(nullptr);
    set_device_for_test(nullptr);
    flush_graveyard();
}

void test_all_target_icalls_registered() {
    static const char* const kRequired[] = {
        "UnityEngine.Camera::ResetProjectionMatrix_Injected(System.IntPtr)",
        "UnityEngine.Camera::set_projectionMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)",
        "UnityEngine.Camera::CopyFrom_Injected(System.IntPtr,System.IntPtr)",
        "UnityEngine.Camera::set_worldToCameraMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)",
        "UnityEngine.Camera::get_transparencySortMode_Injected(System.IntPtr)",
        "UnityEngine.Camera::set_transparencySortMode_Injected(System.IntPtr,UnityEngine.TransparencySortMode)",
        "UnityEngine.Resources::GetBuiltinResource_Injected(System.Type,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.Input::get_inputString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.Transform::RotateAroundInternal_Injected(System.IntPtr,UnityEngine.Vector3&,System.Single)",
        "UnityEngine.GeometryUtility::Internal_ExtractPlanes_Injected(UnityEngine.Bindings.BlittableArrayWrapper&,UnityEngine.Matrix4x4&)",
        "UnityEngine.GeometryUtility::TestPlanesAABB_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bounds&)",
        "UnityEngine.Hash128::Hash128ToStringImpl_Injected(UnityEngine.Hash128&,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.Hash128::Parse_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
        "UnityEngine.Bounds::ClosestPoint_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&,UnityEngine.Vector3&)",
        "UnityEngine.ColorUtility::DoTryParseHtmlColor_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Color32&)",
        "UnityEngine.RenderTexture::DiscardContents_Injected(System.IntPtr,System.Boolean,System.Boolean)",
        "UnityEngine.Texture2D::Internal_CreateEmptyImpl(UnityEngine.Texture2D)",
        "UnityEngine.GL::ClearWithSkybox_Injected(System.Boolean,System.IntPtr)",
        "UnityEngine.Skybox::get_material_Injected(System.IntPtr)",
        "UnityEngine.Skybox::set_material_Injected(System.IntPtr,System.IntPtr)",
        "UnityEngine.U2D.SpriteAtlas::CanBindTo_Injected(System.IntPtr,System.IntPtr)",
        "UnityEngine.U2D.SpriteAtlasManager::Register_Injected(System.IntPtr)",
        "UnityEngine.ParticleSystem/CollisionModule::set_enabled(System.Boolean)",
        "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEvents_Injected(System.IntPtr,System.IntPtr,UnityEngine.Bindings.BlittableListWrapper&)",
        "UnityEngine.Rendering.CommandBuffer::Clear_Injected(System.IntPtr)",
        "UnityEngine.Rendering.CommandBuffer::ReleaseBuffer_Injected(System.IntPtr)",
        "UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags_Injected(System.IntPtr,UnityEngine.Rendering.CommandBufferExecutionFlags,UnityEngine.Rendering.CommandBufferExecutionFlags)",
        "UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal_Injected(System.IntPtr,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction,UnityEngine.Rendering.RenderBufferLoadAction,UnityEngine.Rendering.RenderBufferStoreAction)",
        "UnityEngine.Rendering.CommandBuffer::Internal_DrawMesh_Injected(System.IntPtr,System.IntPtr,UnityEngine.Matrix4x4&,System.IntPtr,System.Int32,System.Int32,System.IntPtr)",
        "UnityEngine.Rendering.CommandBuffer::ClearRenderTargetSingle_Internal_Injected(System.IntPtr,UnityEngine.Rendering.RTClearFlags,UnityEngine.Color&,System.Single,System.UInt32)",
        "UnityEngine.Rendering.CommandBuffer::SetViewProjectionMatrices_Injected(System.IntPtr,UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)",
        "UnityEngine.Graphics::ExecuteCommandBuffer_Injected(System.IntPtr)",
        "UnityEngine.Shader::set_globalMaximumLOD(System.Int32)",
        "UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.Mesh::InternalSetVertexBufferDataFromArray_Injected(System.IntPtr,System.Int32,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
        "UnityEngine.Mesh::SetIndexBufferParams_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.IndexFormat)",
        "UnityEngine.Mesh::InternalSetIndexBufferDataFromArray_Injected(System.IntPtr,System.Array,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Rendering.MeshUpdateFlags)",
        "UnityEngine.Mesh::SetSubMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Rendering.SubMeshDescriptor&,UnityEngine.Rendering.MeshUpdateFlags)",
        "UnityEngine.AudioSource::get_resource_Injected(System.IntPtr)",
        "UnityEngine.AudioSource::GetCustomCurveHelper_Injected(System.IntPtr,UnityEngine.AudioSourceCurveType)",
        "UnityEngine.TextMesh::get_text_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.TextMesh::set_text_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
        "UnityEngine.TextMesh::get_color_Injected(System.IntPtr,UnityEngine.Color&)",
        "UnityEngine.TextMesh::set_color_Injected(System.IntPtr,UnityEngine.Color&)",
        "UnityEngine.TextMesh::get_characterSize_Injected(System.IntPtr)",
        "UnityEngine.TextMesh::set_characterSize_Injected(System.IntPtr,System.Single)",
        "UnityEngine.TextMesh::set_fontSize_Injected(System.IntPtr,System.Int32)",
        "UnityEngine.Rendering.SortingGroup::get_sortingOrder_Injected(System.IntPtr)",
        "UnityEngine.Rendering.SortingGroup::set_sortingOrder_Injected(System.IntPtr,System.Int32)",
        "UnityEngine.Rendering.SortingGroup::get_sortingLayerID_Injected(System.IntPtr)",
        "UnityEngine.Rendering.SortingGroup::GetSortingGroupByIndex_Injected(System.Int32)",
        "UnityEngine.Rendering.SortingGroup::get_invalidSortingGroupID()",
        "UnityEngine.Renderer::get_sortingGroupID_Injected(System.IntPtr)",
        "UnityEngine.Renderer::get_sortingGroupOrder_Injected(System.IntPtr)",
    };
    for (const char* sig : kRequired) {
        expect(icalls::registered_for_test(sig) != nullptr, sig);
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    setup_fake_il2cpp();
    test_all_target_icalls_registered();
    test_mesh_vertex_index_buffers_and_submeshes();
    test_mesh_lowlevel_edge_cases_and_safety();
    test_math_u6_icalls();
    test_class2_wrappers();
    test_audio_textmesh_sorting_group();
    test_command_buffer_state_and_rt_resolution();
    return radical::test::summary("u6_2d_tk2d_audio_bindings");
}
