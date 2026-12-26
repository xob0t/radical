// Camera lens icalls (bindings/camera.cpp), which Cinemachine sets every frame: the clip planes, physical properties
// and lens shift, by their icalls; and what they do to the projection (render::camera_projection). Headless.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    return reinterpret_cast<F>(icalls::registered_for_test(name));
}

bool near_eq(float a, float b) { return std::fabs(a - b) < 1e-4f; }

}  // namespace

int main() {
    using SetF = void (*)(intptr_t, float);
    using GetF = float (*)(intptr_t);
    using SetB = void (*)(intptr_t, bool);
    using GetB = bool (*)(intptr_t);
    using SetV = void (*)(intptr_t, const Vector2*);
    using GetV = void (*)(intptr_t, Vector2*);
    auto set_near = icall<SetF>("UnityEngine.Camera::set_nearClipPlane_Injected(System.IntPtr,System.Single)");
    auto get_near = icall<GetF>("UnityEngine.Camera::get_nearClipPlane_Injected(System.IntPtr)");
    auto set_far = icall<SetF>("UnityEngine.Camera::set_farClipPlane_Injected(System.IntPtr,System.Single)");
    auto get_far = icall<GetF>("UnityEngine.Camera::get_farClipPlane_Injected(System.IntPtr)");
    auto set_phys = icall<SetB>("UnityEngine.Camera::set_usePhysicalProperties_Injected(System.IntPtr,System.Boolean)");
    auto get_phys = icall<GetB>("UnityEngine.Camera::get_usePhysicalProperties_Injected(System.IntPtr)");
    auto set_shift = icall<SetV>("UnityEngine.Camera::set_lensShift_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto get_shift = icall<GetV>("UnityEngine.Camera::get_lensShift_Injected(System.IntPtr,UnityEngine.Vector2&)");
    if (!set_near || !get_near || !set_far || !get_far || !set_phys || !get_phys || !set_shift || !get_shift) {
        expect(false, "the lens icalls are registered");
        return 1;
    }
    auto* cam = new Camera();
    const auto self = reinterpret_cast<intptr_t>(cam);
    expect(!cam->orthographic, "a new camera defaults to perspective, as Unity's does");

    set_near(self, 0.1f);
    set_far(self, 5000.0f);
    expect(near_eq(get_near(self), 0.1f) && near_eq(get_far(self), 5000.0f), "near and far clip planes: set and read back");
    // A perspective projection's depth row: z' = -(far + near) / (far - near) z - 2 * far * near / (far - near).
    render::Matrix4 pp = render::camera_projection(cam);
    expect(near_eq(pp.at(2, 2), -5000.1f / 4999.9f) && near_eq(pp.at(2, 3), -2.0f * 5000.0f * 0.1f / 4999.9f),
           "the perspective projection uses the new clip planes");
    // An orthographic projection's depth row: z' = -2 / (far - near) z - (far + near) / (far - near).
    cam->orthographic = true;
    render::Matrix4 p = render::camera_projection(cam);
    expect(near_eq(p.at(2, 2), -2.0f / 4999.9f) && near_eq(p.at(2, 3), -5000.1f / 4999.9f),
           "the orthographic projection uses the new clip planes");

    const Vector2 shift{0.25f, -0.5f};
    set_shift(self, &shift);
    Vector2 got{0, 0};
    get_shift(self, &got);
    expect(near_eq(got.x, 0.25f) && near_eq(got.y, -0.5f) && !get_phys(self), "lens shift: kept; physical off by default");
    cam->orthographic = false;
    render::Matrix4 plain = render::camera_projection(cam);
    expect(near_eq(plain.at(0, 2), 0.0f) && near_eq(plain.at(1, 2), 0.0f),
           "a perspective camera without physical properties: no shift");
    set_phys(self, true);
    render::Matrix4 shifted = render::camera_projection(cam);
    expect(get_phys(self) && near_eq(shifted.at(0, 2), 0.5f) && near_eq(shifted.at(1, 2), -1.0f) &&
               near_eq(shifted.at(0, 0), plain.at(0, 0)),
           "a physical perspective camera: the view moves by twice the lens shift in clip space");
    cam->orthographic = true;
    render::Matrix4 ortho = render::camera_projection(cam);
    expect(near_eq(ortho.at(0, 2), 0.0f) && near_eq(ortho.at(1, 2), 0.0f), "an orthographic camera ignores the lens shift");

    // --- Unity 2020 Camera matrices, oblique clip plane, frustum corners, CopyFrom, stereo, CommandBuffer, ComputeBuffer, GL ---
    {
        using namespace il2cpp;
        struct SyntheticArray {
            uint32_t length = 0;
            void* data = nullptr;
        };
        struct SyntheticManagedPtr {
            void* header = nullptr;
            intptr_t m_ptr = 0;
        };
        static SyntheticArray g_arr_storage{};
        static std::vector<void*> g_ref_backing;
        static int g_dummy_cls = 0;
        static size_t g_mptr_off = offsetof(SyntheticManagedPtr, m_ptr);
        managed::classes.object = reinterpret_cast<Il2CppClass*>(&g_dummy_cls);
        il2cpp_object_get_class = [](Il2CppObject*) { return managed::classes.object; };
        il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** field, void* value) { *field = value; };
        il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<SyntheticArray*>(a)->length; };
        il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<SyntheticArray*>(a)->data; };
        il2cpp_array_new = [](Il2CppClass*, uintptr_t n) -> Il2CppArray* {
            g_ref_backing.assign(size_t(n), nullptr);
            g_arr_storage.length = uint32_t(n);
            g_arr_storage.data = g_ref_backing.data();
            return reinterpret_cast<Il2CppArray*>(&g_arr_storage);
        };
        il2cpp_class_get_field_from_name = [](Il2CppClass*, const char* field) -> FieldInfo* {
            if (std::strcmp(field, "m_Ptr") == 0) return reinterpret_cast<FieldInfo*>(&g_mptr_off);
            return nullptr;
        };
        il2cpp_field_get_offset = [](FieldInfo* f) { return *reinterpret_cast<size_t*>(f); };
        il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo* f, void* out) {
            std::memcpy(out, reinterpret_cast<const char*>(obj) + *reinterpret_cast<size_t*>(f), sizeof(intptr_t));
        };
        il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
        il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) {
            static const Il2CppAssembly* a = nullptr;
            *n = 1;
            return &a;
        };
        il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
        il2cpp_image_get_name = [](const Il2CppImage*) { return "Test"; };
        il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char*) { return managed::classes.object; };

        player::state.screen_width = 1600;
        player::state.screen_height = 800;  // aspect = 2.0

        auto* go = new GameObject();
        auto* tr = new Transform();
        tr->local_position = {1.0f, 2.0f, -5.0f};
        go->add_component(tr, false);
        auto* c20 = new Camera();
        c20->orthographic = false;
        c20->field_of_view = 60.0f;
        c20->near_clip = 1.0f;
        c20->far_clip = 100.0f;
        go->add_component(c20, false);
        intptr_t c20_ptr = reinterpret_cast<intptr_t>(c20);
        auto* c20_obj = reinterpret_cast<Il2CppObject*>(&c20_ptr);

        // CalculateObliqueMatrix: standard near plane C = (0, 0, -1, -near) recovers exact projection.
        auto calc_oblique = icall<void (*)(Il2CppObject*, const Vector4*, render::Matrix4*)>(
            "UnityEngine.Camera::CalculateObliqueMatrix_Injected(UnityEngine.Vector4&,UnityEngine.Matrix4x4&)");
        auto get_proj_direct = icall<void (*)(Il2CppObject*, render::Matrix4*)>(
            "UnityEngine.Camera::get_projectionMatrix_Injected(UnityEngine.Matrix4x4&)");
        auto set_proj_direct = icall<void (*)(Il2CppObject*, const render::Matrix4*)>(
            "UnityEngine.Camera::set_projectionMatrix_Injected(UnityEngine.Matrix4x4&)");
        auto reset_proj = icall<void (*)(Il2CppObject*)>("UnityEngine.Camera::ResetProjectionMatrix()");
        expect(calc_oblique && get_proj_direct && set_proj_direct && reset_proj, "oblique & proj icalls registered");

        render::Matrix4 base_proj{};
        get_proj_direct(c20_obj, &base_proj);
        const Vector4 std_near{0.0f, 0.0f, -1.0f, -1.0f};
        render::Matrix4 ob_near{};
        calc_oblique(c20_obj, &std_near, &ob_near);
        bool same_proj = true;
        for (int i = 0; i < 16; ++i)
            if (std::fabs(ob_near.m[i] - base_proj.m[i]) > 1e-4f) same_proj = false;
        expect(same_proj, "CalculateObliqueMatrix with standard near plane matches original projection");

        // Oblique clip plane maps a point on C*P=0 to z_ndc == -1.
        const Vector4 tilt{0.2f, 0.3f, -0.9f, -2.0f};
        render::Matrix4 ob_tilt{};
        calc_oblique(c20_obj, &tilt, &ob_tilt);
        // Point on plane: x=1, y=0 -> 0.2*1 + (-0.9)*z - 2.0 = 0 => z = -1.8 / 0.9 = -2.0.
        const Vector3 on_plane{1.0f, 0.0f, -2.0f};
        const float zc = ob_tilt.at(2, 0) * on_plane.x + ob_tilt.at(2, 1) * on_plane.y +
                         ob_tilt.at(2, 2) * on_plane.z + ob_tilt.at(2, 3);
        const float wc = ob_tilt.at(3, 0) * on_plane.x + ob_tilt.at(3, 1) * on_plane.y +
                         ob_tilt.at(3, 2) * on_plane.z + ob_tilt.at(3, 3);
        expect(near_eq(zc / wc, -1.0f), "CalculateObliqueMatrix maps clip-plane point to z_ndc == -1");

        // set_projectionMatrix / ResetProjectionMatrix
        set_proj_direct(c20_obj, &ob_tilt);
        render::Matrix4 got_proj{};
        get_proj_direct(c20_obj, &got_proj);
        expect(got_proj.bit_equals(ob_tilt), "set_projectionMatrix overrides get_projectionMatrix");
        reset_proj(c20_obj);
        get_proj_direct(c20_obj, &got_proj);
        expect(got_proj.bit_equals(base_proj), "ResetProjectionMatrix restores computed projection");

        // set_worldToCameraMatrix / ResetWorldToCameraMatrix / get_cameraToWorldMatrix (direct)
        auto get_w2c_d = icall<void (*)(Il2CppObject*, render::Matrix4*)>(
            "UnityEngine.Camera::get_worldToCameraMatrix_Injected(UnityEngine.Matrix4x4&)");
        auto set_w2c_d = icall<void (*)(Il2CppObject*, const render::Matrix4*)>(
            "UnityEngine.Camera::set_worldToCameraMatrix_Injected(UnityEngine.Matrix4x4&)");
        auto reset_w2c = icall<void (*)(Il2CppObject*)>("UnityEngine.Camera::ResetWorldToCameraMatrix()");
        auto get_c2w_d = icall<void (*)(Il2CppObject*, render::Matrix4*)>(
            "UnityEngine.Camera::get_cameraToWorldMatrix_Injected(UnityEngine.Matrix4x4&)");
        render::Matrix4 custom_w2c = render::Matrix4::trs({3.0f, -4.0f, 5.0f}, {0, 0, 0, 1}, {1, 1, 1});
        set_w2c_d(c20_obj, &custom_w2c);
        render::Matrix4 got_w2c{}, got_c2w{};
        get_w2c_d(c20_obj, &got_w2c);
        get_c2w_d(c20_obj, &got_c2w);
        render::Matrix4 prod = got_c2w * got_w2c;
        expect(got_w2c.bit_equals(custom_w2c) && near_eq(prod.at(0, 0), 1.0f) && near_eq(prod.at(0, 3), 0.0f) &&
                   near_eq(prod.at(1, 3), 0.0f) && near_eq(prod.at(2, 3), 0.0f),
               "set_worldToCameraMatrix and get_cameraToWorldMatrix are exact inverses");
        reset_w2c(c20_obj);
        get_w2c_d(c20_obj, &got_w2c);
        expect(!got_w2c.bit_equals(custom_w2c), "ResetWorldToCameraMatrix restores transform view");

        // CalculateFrustumCornersInternal_Injected: perspective + orthographic
        auto calc_corners = icall<void (*)(Il2CppObject*, const Rect*, float, int32_t, Il2CppArray*)>(
            "UnityEngine.Camera::CalculateFrustumCornersInternal_Injected(UnityEngine.Rect&,System.Single,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3[])");
        Vector3 corners[4]{};
        SyntheticArray corner_arr{4, corners};
        const Rect full{0.0f, 0.0f, 1.0f, 1.0f};
        calc_corners(c20_obj, &full, 10.0f, 2, reinterpret_cast<Il2CppArray*>(&corner_arr));
        const float half_h = 10.0f * std::tan(30.0f * 3.14159265358979f / 180.0f);
        const float half_w = half_h * 2.0f;
        expect(near_eq(corners[0].x, -half_w) && near_eq(corners[0].y, -half_h) && near_eq(corners[0].z, 10.0f) &&
                   near_eq(corners[1].x, -half_w) && near_eq(corners[1].y, half_h) && near_eq(corners[1].z, 10.0f) &&
                   near_eq(corners[2].x, half_w) && near_eq(corners[2].y, half_h) && near_eq(corners[2].z, 10.0f) &&
                   near_eq(corners[3].x, half_w) && near_eq(corners[3].y, -half_h) && near_eq(corners[3].z, 10.0f),
               "CalculateFrustumCorners perspective [BL, TL, TR, BR] matches exact trigonometry");

        c20->orthographic = true;
        c20->orthographic_size = 5.0f;
        const Rect right_half{0.5f, 0.0f, 0.5f, 1.0f};
        calc_corners(c20_obj, &right_half, 7.0f, 2, reinterpret_cast<Il2CppArray*>(&corner_arr));
        expect(near_eq(corners[0].x, 0.0f) && near_eq(corners[0].y, -5.0f) && near_eq(corners[0].z, 7.0f) &&
                   near_eq(corners[1].x, 0.0f) && near_eq(corners[1].y, 5.0f) &&
                   near_eq(corners[2].x, 10.0f) && near_eq(corners[2].y, 5.0f) &&
                   near_eq(corners[3].x, 10.0f) && near_eq(corners[3].y, -5.0f),
               "CalculateFrustumCorners ortho sub-viewport matches exact bounds");

        // CopyFrom, actualRenderingPath, cameraType, stereo
        auto copy_from = icall<void (*)(Il2CppObject*, Il2CppObject*)>("UnityEngine.Camera::CopyFrom(UnityEngine.Camera)");
        auto actual_rp = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_actualRenderingPath()");
        auto cam_type = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_cameraType()");
        auto stereo_en = icall<bool (*)(Il2CppObject*)>("UnityEngine.Camera::get_stereoEnabled()");
        auto stereo_eye = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_stereoActiveEye()");
        c20->depth = 42.0f;
        c20->rendering_path = 3;  // DeferredShading -> falls back to Forward (1)
        expect(actual_rp(c20_obj) == 1 && cam_type(c20_obj) == 1 && !stereo_en(c20_obj) && stereo_eye(c20_obj) == 2,
               "actualRenderingPath, cameraType, stereoEnabled, stereoActiveEye");
        c20->rendering_path = 2;  // DeferredLighting
        expect(actual_rp(c20_obj) == 2, "actualRenderingPath preserves DeferredLighting");
        auto* dst_go = new GameObject();
        dst_go->add_component(new Transform(), false);
        auto* dst_cam = new Camera();
        dst_go->add_component(dst_cam, false);
        intptr_t dst_ptr = reinterpret_cast<intptr_t>(dst_cam);
        copy_from(reinterpret_cast<Il2CppObject*>(&dst_ptr), c20_obj);
        expect(near_eq(dst_cam->depth, 42.0f) && dst_cam->orthographic && near_eq(dst_cam->orthographic_size, 5.0f) &&
                   near_eq(dst_go->transform()->position().x, 1.0f),
               "CopyFrom copies camera properties and transform pose");

        // CommandBuffer + Camera Add/Get/RemoveCommandBuffer + GraphicsFence
        auto cb_init = icall<intptr_t (*)()>("UnityEngine.Rendering.CommandBuffer::InitBuffer()");
        auto cb_release = icall<void (*)(Il2CppObject*)>("UnityEngine.Rendering.CommandBuffer::ReleaseBuffer()");
        auto cb_set_flags = icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.Rendering.CommandBuffer::SetExecutionFlags(UnityEngine.Rendering.CommandBufferExecutionFlags)");
        auto cb_val_flags = icall<bool (*)(Il2CppObject*, int32_t, int32_t)>(
            "UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags(UnityEngine.Rendering.CommandBufferExecutionFlags,UnityEngine.Rendering.CommandBufferExecutionFlags)");
        auto cb_fence = icall<intptr_t (*)(Il2CppObject*, int32_t, int32_t)>(
            "UnityEngine.Rendering.CommandBuffer::CreateGPUFence_Internal(UnityEngine.Rendering.GraphicsFenceType,UnityEngine.Rendering.SynchronisationStageFlags)");
        auto fence_ver = icall<int32_t (*)(intptr_t)>("UnityEngine.Rendering.GraphicsFence::GetVersionNumber(System.IntPtr)");
        auto add_cb = icall<void (*)(Il2CppObject*, int32_t, Il2CppObject*)>(
            "UnityEngine.Camera::AddCommandBufferImpl(UnityEngine.Rendering.CameraEvent,UnityEngine.Rendering.CommandBuffer)");
        auto get_cbs = icall<Il2CppArray* (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.Camera::GetCommandBuffers(UnityEngine.Rendering.CameraEvent)");
        auto rem_cb = icall<void (*)(Il2CppObject*, int32_t, Il2CppObject*)>(
            "UnityEngine.Camera::RemoveCommandBufferImpl(UnityEngine.Rendering.CameraEvent,UnityEngine.Rendering.CommandBuffer)");

        SyntheticManagedPtr cb_obj{};
        cb_obj.m_ptr = cb_init();
        expect(cb_obj.m_ptr != 0, "CommandBuffer::InitBuffer returns non-zero handle");
        cb_set_flags(reinterpret_cast<Il2CppObject*>(&cb_obj), 2);
        expect(cb_val_flags(reinterpret_cast<Il2CppObject*>(&cb_obj), 2, 1) &&
                   !cb_val_flags(reinterpret_cast<Il2CppObject*>(&cb_obj), 2, 2),
               "CommandBuffer::ValidateAgainstExecutionFlags checks required and invalid bits");
        const intptr_t fence = cb_fence(reinterpret_cast<Il2CppObject*>(&cb_obj), 0, 1);
        expect(fence == 0 && fence_ver(fence) == 0 && fence_ver(0) == 0,
               "GraphicsFence unsupported returns 0 so GraphicsFence.passed is immediately true");

        add_cb(c20_obj, 11, reinterpret_cast<Il2CppObject*>(&cb_obj));
        auto* got_arr = reinterpret_cast<SyntheticArray*>(get_cbs(c20_obj, 11));
        expect(got_arr && got_arr->length == 1 &&
                   reinterpret_cast<Il2CppObject**>(got_arr->data)[0] == reinterpret_cast<Il2CppObject*>(&cb_obj),
               "Camera::AddCommandBufferImpl / GetCommandBuffers returns attached buffer");
        auto* empty_arr = reinterpret_cast<SyntheticArray*>(get_cbs(c20_obj, 12));
        expect(empty_arr && empty_arr->length == 0, "Camera::GetCommandBuffers returns empty array for other events");
        rem_cb(c20_obj, 11, reinterpret_cast<Il2CppObject*>(&cb_obj));
        got_arr = reinterpret_cast<SyntheticArray*>(get_cbs(c20_obj, 11));
        expect(got_arr && got_arr->length == 0, "Camera::RemoveCommandBufferImpl removes matching buffer");
        cb_release(reinterpret_cast<Il2CppObject*>(&cb_obj));

        // ComputeBuffer CPU-backed round-trip
        auto cbuf_init = icall<intptr_t (*)(int32_t, int32_t, int32_t, int32_t)>(
            "UnityEngine.ComputeBuffer::InitBuffer(System.Int32,System.Int32,UnityEngine.ComputeBufferType,UnityEngine.ComputeBufferMode)");
        auto cbuf_count = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.ComputeBuffer::get_count()");
        auto cbuf_stride = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.ComputeBuffer::get_stride()");
        auto cbuf_set = icall<void (*)(Il2CppObject*, Il2CppArray*, int32_t, int32_t, int32_t, int32_t)>(
            "UnityEngine.ComputeBuffer::InternalSetData(System.Array,System.Int32,System.Int32,System.Int32,System.Int32)");
        auto cbuf_get = icall<void (*)(Il2CppObject*, Il2CppArray*, int32_t, int32_t, int32_t, int32_t)>(
            "UnityEngine.ComputeBuffer::InternalGetData(System.Array,System.Int32,System.Int32,System.Int32,System.Int32)");
        auto cbuf_destroy = icall<void (*)(Il2CppObject*)>(
            "UnityEngine.ComputeBuffer::DestroyBuffer(UnityEngine.ComputeBuffer)");
        SyntheticManagedPtr cbuf_obj{};
        cbuf_obj.m_ptr = cbuf_init(4, 4, 0, 0);
        auto* cbuf_o = reinterpret_cast<Il2CppObject*>(&cbuf_obj);
        float in_vals[4] = {1.5f, -2.5f, 3.25f, 4.75f};
        float out_vals[4] = {};
        SyntheticArray in_arr{4, in_vals};
        SyntheticArray out_arr{4, out_vals};
        cbuf_set(cbuf_o, reinterpret_cast<Il2CppArray*>(&in_arr), 0, 0, 4, 4);
        cbuf_get(cbuf_o, reinterpret_cast<Il2CppArray*>(&out_arr), 0, 0, 4, 4);
        expect(cbuf_count(cbuf_o) == 4 && cbuf_stride(cbuf_o) == 4 &&
                   std::memcmp(in_vals, out_vals, sizeof(in_vals)) == 0,
               "ComputeBuffer stores and reads back CPU data");
        cbuf_destroy(cbuf_o);

        // GL.invertCulling & GL.LoadProjectionMatrix
        auto gl_get_inv = icall<bool (*)()>("UnityEngine.GL::get_invertCulling()");
        auto gl_set_inv = icall<void (*)(bool)>("UnityEngine.GL::set_invertCulling(System.Boolean)");
        auto gl_load_proj = icall<void (*)(const render::Matrix4*)>(
            "UnityEngine.GL::LoadProjectionMatrix_Injected(UnityEngine.Matrix4x4&)");
        gl_set_inv(true);
        expect(gl_get_inv(), "GL.invertCulling sets true");
        gl_set_inv(false);
        expect(!gl_get_inv(), "GL.invertCulling resets false");
        gl_load_proj(&base_proj);
        render::Matrix4 v{}, p{}, w{};
        render::get_render_matrices(v, p, w);
        expect(p.bit_equals(base_proj), "GL.LoadProjectionMatrix updates renderer projection matrix");
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
