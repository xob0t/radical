// Camera lens icalls (bindings/camera.cpp), which Cinemachine sets every frame: the clip planes, physical properties
// and lens shift, by their icalls; and what they do to the projection (render::camera_projection). Headless.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/object.h"
#include "gfx/winding.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/camera_blits.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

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

RADICAL_TEST_MAIN() {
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

        // A command buffer releases its pool checkouts independently of the shader globals.
        // Exercise the real recording icalls, including a non-default filter.
        {
            struct Target {
                int32_t type, name, instance;
                intptr_t buffer;
                int32_t mip, face, slice;
            };
            auto get_rt = icall<void (*)(Il2CppObject*, int, int, int, int, int, int, int, bool, int, bool)>(
                "UnityEngine.Rendering.CommandBuffer::GetTemporaryRT(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.FilterMode,UnityEngine.Experimental.Rendering.GraphicsFormat,System.Int32,System.Boolean,UnityEngine.RenderTextureMemoryless,System.Boolean)");
            auto publish = icall<void (*)(Il2CppObject*, int, const Target*, int)>(
                "UnityEngine.Rendering.CommandBuffer::SetGlobalTexture_Impl(System.Int32,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTextureSubElement)");
            auto clear = icall<void (*)(Il2CppObject*)>("UnityEngine.Rendering.CommandBuffer::Clear()");
            SyntheticManagedPtr raw{nullptr, cb_init()};
            auto* cb = reinterpret_cast<Il2CppObject*>(&raw);
            render::RenderTexture source;
            source.width = 64;
            source.height = 32;
            auto& globals = render::global_properties();
            const int id = render::property_id("_TestBlurOutput");
            const Target tmp{-4, render::property_id("_TestBlurTemporary"), 0, 0, 0, -1, 0};
            auto bound = [&](int name) -> render::Texture* {
                const auto* value = globals.find(name);
                return value ? value->texture() : nullptr;
            };
            globals.set_texture(id, &source);
            get_rt(cb, tmp.name, -1, 16, 0, 0, 8, 1, false, 0, false);
            publish(cb, id, &tmp, 3);
            add_cb(c20_obj, 21, cb);
            {
                render::CameraBlits pass;
                pass.execute(c20, &source);
                expect(globals.find(id)->texture() == &source, "other camera events leave global textures unchanged");
            }
            rem_cb(c20_obj, 21, cb);
            add_cb(c20_obj, 16, cb);
            render::RenderTexture* temporary = nullptr;
            {
                render::CameraBlits pass;
                pass.execute(c20, &source);
                temporary = fast_object_cast<render::RenderTexture>(globals.find(id)->texture());
                expect(temporary && temporary != &source && temporary->temporary_in_use &&
                           temporary->width == 64 && temporary->height == 16 && temporary->filter == 0,
                       "camera blur binds a live temporary at requested dimensions and filter");
            }
            expect(temporary && !temporary->temporary_in_use && bound(id) == temporary && bound(tmp.name) == temporary,
                   "implicit release keeps the temporary name and its global alias");
            auto* reused = render::get_temporary(64, 16, 8, 0, 1, 1, 0, 2, 1);
            expect(reused == temporary && bound(id) == reused && bound(tmp.name) == reused,
                   "an old shader binding follows reuse of the same pooled object");
            render::release_temporary(reused);
            globals.set_texture(id, &source);
            clear(cb);
            get_rt(cb, tmp.name, 16, 16, 0, 1, 8, 1, false, 0, false);
            publish(cb, id, &tmp, 3);
            cb_fence(cb, 0, 1);
            {
                render::CameraBlits pass;
                pass.execute(c20, &source);
                expect(bound(id) == &source && bound(tmp.name) == temporary,
                       "unsupported buffer never publishes partial output");
            }
            auto release_rt = icall<void (*)(Il2CppObject*, int)>(
                "UnityEngine.Rendering.CommandBuffer::ReleaseTemporaryRT(System.Int32)");
            clear(cb);
            get_rt(cb, tmp.name, 16, 16, 0, 1, 8, 1, false, 0, false);
            publish(cb, id, &tmp, 3);
            release_rt(cb, tmp.name);
            render::RenderTexture* released = nullptr;
            {
                render::CameraBlits pass;
                pass.execute(c20, &source);
                released = fast_object_cast<render::RenderTexture>(bound(id));
                expect(released && released != &source && !released->temporary_in_use && bound(tmp.name) == released,
                       "explicit release returns the temporary to the pool immediately");
            }
            expect(released && bound(id) == released && bound(tmp.name) == released,
                   "explicit release leaves both globals bound after the camera pass");
            if (released && released != &source) retire_object(released);
            expect(!bound(id) && !bound(tmp.name), "retiring a pooled texture clears all its global bindings");
            globals.set_texture(id, &source);
            publish(cb, id, &tmp, 3);
            {
                render::CameraBlits pass;
                pass.execute(c20, &source);
                expect(globals.find(id)->texture() == &source, "reading a released name skips the whole buffer");
            }
            // BuiltinRenderTextureType.CurrentActive (1) follows Blit destinations across
            // chained commands, while CameraTarget (2) stays pinned to the camera target.
            auto blit_id = icall<void (*)(Il2CppObject*, const Target*, const Target*, Il2CppObject*, int,
                                          const Vector2*, const Vector2*, int, int)>(
                "UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected(UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Rendering.RenderTargetIdentifier&,UnityEngine.Material,System.Int32,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Int32,System.Int32)");
            const Target cur_active{1, 0, 0, 0, 0, -1, 0};
            const Target cam_target{2, 0, 0, 0, 0, -1, 0};
            const Target tmp2{-4, render::property_id("_TestBlurTemporary2"), 0, 0, 0, -1, 0};
            const int id_before = render::property_id("_TestCurBefore");
            const int id_after1 = render::property_id("_TestCurAfter1");
            const int id_after2 = render::property_id("_TestCurAfter2");
            const int id_cam = render::property_id("_TestCamTarget");
            // Pass a shader-less Material so blit() returns before touching the GPU device (headless).
            auto* dummy_mat = new render::Material();
            intptr_t mat_ptr = reinterpret_cast<intptr_t>(dummy_mat);
            auto* mat_managed = reinterpret_cast<Il2CppObject*>(&mat_ptr);
            clear(cb);
            get_rt(cb, tmp.name, 32, 16, 0, 1, 8, 1, false, 0, false);
            get_rt(cb, tmp2.name, 16, 8, 0, 1, 8, 1, false, 0, false);
            publish(cb, id_before, &cur_active, 3);
            blit_id(cb, &cur_active, &tmp, mat_managed, -1, nullptr, nullptr, 0, 0);
            publish(cb, id_after1, &cur_active, 3);
            publish(cb, id_cam, &cam_target, 3);
            blit_id(cb, &cur_active, &tmp2, mat_managed, -1, nullptr, nullptr, 0, 0);
            publish(cb, id_after2, &cur_active, 3);
            {
                render::CameraBlits pass;
                pass.execute(c20, &source);
                auto* t1 = fast_object_cast<render::RenderTexture>(bound(tmp.name));
                auto* t2 = fast_object_cast<render::RenderTexture>(bound(tmp2.name));
                expect(bound(id_before) == &source, "CurrentActive starts at the camera target");
                expect(t1 && bound(id_after1) == t1, "CurrentActive tracks the destination of CommandBuffer.Blit");
                expect(bound(id_cam) == &source, "CameraTarget remains pinned to the camera target after Blit");
                expect(t2 && t2 != t1 && bound(id_after2) == t2,
                       "CurrentActive chains across subsequent Blit destinations");
            }
            if (auto* t1 = fast_object_cast<render::RenderTexture>(bound(tmp.name))) retire_object(t1);
            if (auto* t2 = fast_object_cast<render::RenderTexture>(bound(tmp2.name))) retire_object(t2);

            // BeforeForwardAlpha command buffers must also execute during render_camera_scene() on
            // cameras with an empty visible list or only opaque draws (no transparent items).
            {
                struct StubDevice final : gfx::Device {
                    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*,
                                                                 size_t) override {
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
                    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
                    void target_size(int& w, int& h) const override { w = 64; h = 32; }
                    void set_viewport(const gfx::Viewport&) override {}
                    void set_scissor(const gfx::Viewport&) override {}
                    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
                    void set_constants(gfx::Stage, int, const void*, size_t) override {}
                    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
                    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
                    void draw(const gfx::DrawCall&) override {}
                    void backbuffer_size(int& w, int& h) const override { w = 64; h = 32; }
                    void resize(int, int) override {}
                    void present(int) override {}
                    bool pump_events() override { return true; }
                    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override {
                        return false;
                    }
                    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
                } stub_dev;
                render::set_device_for_test(&stub_dev);
                clear(cb);
                get_rt(cb, tmp.name, 32, 16, 0, 1, 8, 1, false, 0, false);
                blit_id(cb, &cam_target, &tmp, mat_managed, -1, nullptr, nullptr, 0, 0);
                publish(cb, id, &tmp, 3);
                c20->target_texture = &source;
                c20->orthographic = true;
                c20->orthographic_size = 5.0f;
                c20->near_clip = 0.1f;
                c20->far_clip = 50.0f;
                c20->culling_mask = 1u << 17;  // isolated layer with no other objects
                // Case 1: Empty visible list.
                globals.set_texture(id, &source);
                render::render_camera_scene(c20);
                auto* empty_tmp = fast_object_cast<render::RenderTexture>(bound(id));
                expect(empty_tmp && empty_tmp != &source,
                       "BeforeForwardAlpha executes on camera with empty visible list");
                // Case 2: Opaque-only visible list (no transparent drawables).
                auto* opq_go = new GameObject();
                opq_go->layer = 17;
                auto* opq_tr = new Transform();
                opq_tr->local_position = {0, 0, 5.0f};
                opq_go->add_component(opq_tr);
                auto* opq_mesh = new render::Mesh();
                const Vector3 opq_pos[3] = {{-1, -1, 0}, {1, -1, 0}, {0, 1, 0}};
                const uint32_t opq_idx[3] = {0, 1, 2};
                opq_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(opq_pos), 3);
                opq_mesh->set_indices(-1, 0, opq_idx, 3, true, 0);
                opq_mesh->center = {0, 0, 0};
                opq_mesh->extents = {1, 1, 0.1f};
                auto* opq_mf = new render::MeshFilter();
                opq_mf->shared_mesh = opq_mesh;
                opq_go->add_component(opq_mf);
                auto* opq_mr = new render::MeshRenderer();
                dummy_mat->render_queue = 2000;
                opq_mr->set_shared_material(0, dummy_mat);
                opq_go->add_component(opq_mr);
                globals.set_texture(id, &source);
                render::render_camera_scene(c20);
                auto* opq_tmp = fast_object_cast<render::RenderTexture>(bound(id));
                expect(opq_tmp && opq_tmp != &source,
                       "BeforeForwardAlpha executes on camera with opaque-only visible list");
                retire_object(opq_mr);
                retire_object(opq_mf);
                retire_object(opq_tr);
                retire_object(opq_go);
                retire_object(opq_mesh);
                if (empty_tmp) retire_object(empty_tmp);
                if (opq_tmp && opq_tmp != empty_tmp) retire_object(opq_tmp);
                c20->target_texture = nullptr;
                c20->culling_mask = ~0u;
                render::set_device_for_test(nullptr);
            }

            retire_object(dummy_mat);
            globals.erase(id_before);
            globals.erase(id_after1);
            globals.erase(id_after2);
            globals.erase(id_cam);
            globals.erase(tmp2.name);
            rem_cb(c20_obj, 16, cb);
            cb_release(cb);
            globals.erase(id);
            globals.erase(tmp.name);
        }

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
        expect(gfx::effective_front_ccw(false) && !gfx::effective_front_ccw(true),
               "GL.invertCulling reverses both render target windings");
        gl_set_inv(false);
        expect(!gl_get_inv(), "GL.invertCulling resets false");
        expect(!gfx::effective_front_ccw(false) && gfx::effective_front_ccw(true),
               "resetting GL.invertCulling preserves the original winding");
        gl_load_proj(&base_proj);
        render::Matrix4 v{}, p{}, w{};
        render::get_render_matrices(v, p, w);
        expect(p.bit_equals(base_proj), "GL.LoadProjectionMatrix updates renderer projection matrix");
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
