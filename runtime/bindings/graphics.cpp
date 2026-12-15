// Icalls of Graphics (DrawMesh, DrawMeshNow, Blit) and the built-in pipeline's settings.
#include "core/log.h"
#include "render/camera.h"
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

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMesh_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&,System.IntPtr,System.Int32,System.IntPtr,System.IntPtr,UnityEngine.Rendering.ShadowCastingMode,System.Boolean,System.IntPtr,UnityEngine.Rendering.LightProbeUsage,System.IntPtr)",
              void, graphics_draw_mesh,
              (intptr_t mesh, int32_t submesh, const Matrix4* matrix, intptr_t material, int32_t layer, intptr_t camera,
               intptr_t props, int32_t cast_shadows, bool receive_shadows, intptr_t probe_anchor, int32_t light_probe_usage,
               intptr_t lppv)) {
    queue_mesh(object_cast<Mesh>(mesh), submesh, *matrix, object_cast<Material>(material), layer, object_cast<Camera>(camera),
               property_block(props));
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMeshNow1_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, graphics_draw_mesh_now1, (intptr_t mesh, int32_t submesh, const Vector3* pos, const Quaternion* rot)) {
    draw_mesh_now(object_cast<Mesh>(mesh), submesh, Matrix4::trs(*pos, *rot, Vector3{1, 1, 1}));
}

RADICAL_ICALL("UnityEngine.Graphics::Internal_DrawMeshNow2_Injected(System.IntPtr,System.Int32,UnityEngine.Matrix4x4&)", void,
              graphics_draw_mesh_now2, (intptr_t mesh, int32_t submesh, const Matrix4* matrix)) {
    draw_mesh_now(object_cast<Mesh>(mesh), submesh, *matrix);
}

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

RADICAL_ICALL("UnityEngine.Graphics::Blit2(UnityEngine.Texture,UnityEngine.RenderTexture)", void, graphics_blit2_direct,
              (Il2CppObject* source, Il2CppObject* dest)) {
    graphics_blit2(managed::cached_ptr(source), managed::cached_ptr(dest));
}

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
