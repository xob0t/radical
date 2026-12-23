// Icalls of Graphics (DrawMesh, DrawMeshNow, Blit) and the built-in pipeline's settings.
#include "bindings/direct.h"
#include "core/log.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

namespace radical::render {
MaterialPropertyBlock* property_block(intptr_t p);  // bindings/material.cpp
}

// Matrix4x4.TRS: native in Unity 6. Here because every sprite T2D draws is placed with it.
RADICAL_ICALL("UnityEngine.Matrix4x4::TRS_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&,UnityEngine.Vector3&,UnityEngine.Matrix4x4&)",
              void, matrix4x4_trs, (const Vector3* pos, const Quaternion* q, const Vector3* s, Matrix4* ret)) {
    *ret = Matrix4::trs(*pos, *q, *s);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_GetMaxDrawMeshInstanceCount()", int32_t, graphics_max_instance_count, ()) {
    return 1023;
}

namespace {
// Unity 2020 and Unity 6 both lay out RenderBuffer as an instance ID followed by an IntPtr.
// Managed code can keep copies across Release, destruction and pool reuse. Put an opaque
// generation in m_BufferPtr with the low bit identifying the attachment.
struct RenderBuffer {
    int32_t instance_id;
    uintptr_t token;
};
static_assert(offsetof(RenderBuffer, token) == sizeof(uintptr_t));
static_assert(sizeof(RenderBuffer) == 2 * sizeof(uintptr_t));

bool simple_target(const RenderTexture* rt) {
    return rt && rt->dimension == 2 && rt->volume_depth == 1 && rt->msaa == 1 && rt->color_format != fmt::None &&
           (!rt->temporary || rt->temporary_in_use);
}

RenderBuffer render_buffer(intptr_t self, bool depth) {
    auto* rt = object_cast<RenderTexture>(self);
    if (!simple_target(rt)) return {};
    flush_deferred_blit_for(rt);
    if ((rt->released || !rt->attachments_ready()) && !rt->create()) return {};
    if (!rt->buffer_token) {
        static uintptr_t next = 0;
        next += 2;
        if (!next) next = 2;
        rt->buffer_token = next;
    }
    // Even a target without a depth attachment passes its own depthBuffer to SetRenderTarget.
    return {rt->instance_id, rt->buffer_token | uintptr_t(depth)};
}
}  // namespace

RADICAL_ICALL("UnityEngine.RenderTexture::GetColorBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)", void,
              render_texture_color_buffer, (intptr_t self, RenderBuffer* out)) {
    *out = render_buffer(self, false);
}

RADICAL_ICALL("UnityEngine.RenderTexture::GetDepthBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)", void,
              render_texture_depth_buffer, (intptr_t self, RenderBuffer* out)) {
    *out = render_buffer(self, true);
}

RADICAL_DIRECT_VOID1("UnityEngine.RenderTexture::GetColorBuffer_Injected(UnityEngine.RenderBuffer&)",
                     render_texture_color_buffer_direct, render_texture_color_buffer, RenderBuffer*)
RADICAL_DIRECT_VOID1("UnityEngine.RenderTexture::GetDepthBuffer_Injected(UnityEngine.RenderBuffer&)",
                     render_texture_depth_buffer_direct, render_texture_depth_buffer, RenderBuffer*)

RADICAL_ICALL("UnityEngine.Graphics::Internal_SetRTSimple_Injected(UnityEngine.RenderBuffer&,UnityEngine.RenderBuffer&,System.Int32,UnityEngine.CubemapFace,System.Int32)",
              void, graphics_set_rt_simple,
              (const RenderBuffer* color, const RenderBuffer* depth, int32_t mip, int32_t face, int32_t slice)) {
    // The device binds one whole 2D target. Never turn a default, stale or mixed pair into a screen bind.
    if (!color || !depth || color->instance_id != depth->instance_id || mip != 0 || face != -1 || slice != 0) return;
    auto* rt = fast_object_cast<RenderTexture>(find_object(color->instance_id));
    if (!simple_target(rt) || !rt->buffer_token || color->token != rt->buffer_token ||
        depth->token != (rt->buffer_token | 1)) return;
    if (!rt->color || (rt->depth_format != fmt::None && !rt->depth)) return;
    set_active_target(rt);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_SetNullRT()", void, graphics_set_null_rt, ()) {
    set_active_target(nullptr);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&,System.IntPtr,System.Int32,System.IntPtr,System.IntPtr,UnityEngine.Rendering.ShadowCastingMode,System.Boolean,System.IntPtr,UnityEngine.Rendering.LightProbeUsage,System.IntPtr)",
              void, graphics_draw_mesh,
              (intptr_t mesh, int32_t submesh, const Matrix4* matrix, intptr_t material, int32_t layer, intptr_t camera,
               intptr_t props, int32_t cast_shadows, bool receive_shadows, intptr_t probe_anchor, int32_t light_probe_usage,
               intptr_t lppv)) {
    queue_mesh(object_cast<Mesh>(mesh), submesh, *matrix, object_cast<Material>(material), layer, object_cast<Camera>(camera),
               property_block(props), cast_shadows, receive_shadows);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMeshNow1_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, graphics_draw_mesh_now1, (intptr_t mesh, int32_t submesh, const Vector3* pos, const Quaternion* rot)) {
    draw_mesh_now(object_cast<Mesh>(mesh), submesh, Matrix4::trs(*pos, *rot, Vector3{1, 1, 1}));
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMeshNow2_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)", void,
              graphics_draw_mesh_now2, (intptr_t mesh, int32_t submesh, const Matrix4* matrix)) {
    draw_mesh_now(object_cast<Mesh>(mesh), submesh, *matrix);
}

RADICAL_DIRECT_VOID3(
    "UnityEngine.Graphics::Internal_DrawMeshNow1_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
    graphics_draw_mesh_now1_direct, graphics_draw_mesh_now1, int32_t, const Vector3*, const Quaternion*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Graphics::Internal_DrawMeshNow2_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Matrix4x4&)",
    graphics_draw_mesh_now2_direct, graphics_draw_mesh_now2, int32_t, const Matrix4*)

RADICAL_ICALL("UnityEngine.Graphics::Blit2_Injected(System.IntPtr,System.IntPtr)", void, graphics_blit2,
              (intptr_t source, intptr_t dest)) {
    blit(object_cast<Texture>(source), object_cast<RenderTexture>(dest), nullptr, -1);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMaterial5_Injected(System.IntPtr,System.IntPtr,System.IntPtr,System.Int32,System.Boolean)",
              void, graphics_blit_material5, (intptr_t source, intptr_t dest, intptr_t mat, int32_t pass, bool set_rt)) {
    RenderTexture* saved = active_target();
    blit(object_cast<Texture>(source), object_cast<RenderTexture>(dest), object_cast<Material>(mat), pass);
    if (!set_rt) set_active_target(saved);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Graphics::Blit2(UnityEngine.Texture,UnityEngine.RenderTexture)",
                       graphics_blit2_direct, graphics_blit2)

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMaterial5(UnityEngine.Texture,UnityEngine.RenderTexture,UnityEngine.Material,System.Int32,System.Boolean)",
              void, graphics_blit_material5_direct,
              (Il2CppObject* source, Il2CppObject* dest, Il2CppObject* mat, int32_t pass, bool set_rt)) {
    graphics_blit_material5(managed::cached_ptr(source), managed::cached_ptr(dest), managed::cached_ptr(mat), pass, set_rt);
}

// Graphics.BlitMultiTap (its managed side throws on an empty offsets list). The destination's depth slice of the
// 5-argument form is ignored, as Radical's other blits do.
RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMultiTap4_Injected(System.IntPtr,System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, graphics_blit_multi_tap4, (intptr_t source, intptr_t dest, intptr_t mat, ManagedSpanWrapper* offsets)) {
    blit_multi_tap(object_cast<Texture>(source), object_cast<RenderTexture>(dest), object_cast<Material>(mat),
                   offsets ? static_cast<const Vector2*>(offsets->begin) : nullptr, offsets ? offsets->length : 0);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMultiTap4(UnityEngine.Texture,UnityEngine.RenderTexture,UnityEngine.Material,UnityEngine.Vector2[])",
              void, graphics_blit_multi_tap4_direct,
              (Il2CppObject* source, Il2CppObject* dest, Il2CppObject* mat, Il2CppArray* offsets)) {
    ManagedSpanWrapper span =
        offsets ? ManagedSpanWrapper{managed::array_data(offsets), int32_t(il2cpp::il2cpp_array_length(offsets))}
                : ManagedSpanWrapper{nullptr, 0};
    graphics_blit_multi_tap4(managed::cached_ptr(source), managed::cached_ptr(dest), managed::cached_ptr(mat), &span);
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_BlitMultiTap5_Injected(System.IntPtr,System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, graphics_blit_multi_tap5,
              (intptr_t source, intptr_t dest, intptr_t mat, ManagedSpanWrapper* offsets, int32_t dest_depth_slice)) {
    (void)dest_depth_slice;
    blit_multi_tap(object_cast<Texture>(source), object_cast<RenderTexture>(dest), object_cast<Material>(mat),
                   offsets ? static_cast<const Vector2*>(offsets->begin) : nullptr, offsets ? offsets->length : 0);
}

// --- the built-in render pipeline: no scriptable pipeline asset, no reflection system work ---

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_currentRenderPipeline_Injected()", intptr_t,
              graphics_settings_current_pipeline, ()) {
    return 0;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::Internal_GetSettingsForRenderPipeline_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, graphics_settings_for_pipeline, (ManagedSpanWrapper* name)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.Rendering.GraphicsSettings::get_lightsUseLinearIntensity()", bool, graphics_settings_linear_lights, ()) {
    return false;
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.BuiltinRuntimeReflectionSystem::BuiltinUpdate()", bool,
              reflection_builtin_update, ()) {
    return false;
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.ScriptableRuntimeReflectionSystemSettings::ScriptingDirtyReflectionSystemInstance()",
              void, reflection_dirty_instance, ()) {}
