// SystemInfo's graphics capabilities: the backend's own (gfx/caps.h). Games and Standard Assets' image effects read
// them in their support checks (PostEffectsBase.CheckSupport: SupportsRenderTextureFormat(Depth), graphicsShaderLevel,
// supportsComputeShaders), and turn effects off on what is missing. Format questions (IsFormatSupported,
// SupportsTextureFormat, GetGraphicsFormat) are in texture.cpp; the device and OS ones in application.cpp.
#include "gfx/caps.h"
#include "gfx/device.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsDeviceName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              system_info_get_gpu_name, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, gfx::caps().device_name);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsDeviceName()", Il2CppString*, system_info_get_gpu_name_direct, ()) {
    return il2cpp::il2cpp_string_new(gfx::caps().device_name);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsDeviceVendor_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              system_info_get_gpu_vendor, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, "Radical");
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsDeviceVersion_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              system_info_get_gpu_version, (ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, gfx::caps().device_version);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsDeviceVersion()", Il2CppString*, system_info_get_gpu_version_direct, ()) {
    return il2cpp::il2cpp_string_new(gfx::caps().device_version);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsDeviceType()", int32_t, system_info_device_type, ()) {
    return gfx::caps().device_type;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsShaderLevel()", int32_t, system_info_shader_level, ()) {
    return gfx::caps().shader_level;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsUVStartsAtTop()", bool, system_info_get_graphics_uv_starts_at_top, ()) {
    return gfx::kUVStartsAtTop;
}

RADICAL_ICALL("UnityEngine.SystemInfo::UsesReversedZBuffer()", bool, system_info_reversed_z, ()) {
    return gfx::caps().reversed_z;
}

RADICAL_ICALL("UnityEngine.SystemInfo::SupportsRendering()", bool, system_info_supports_rendering, ()) { return true; }

RADICAL_ICALL("UnityEngine.SystemInfo::GetNPOTSupport()", int32_t, system_info_npot, ()) { return gfx::caps().npot; }

RADICAL_ICALL("UnityEngine.SystemInfo::GetMaxTextureSize()", int32_t, system_info_max_texture_size, ()) {
    return gfx::caps().max_texture_size;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetMaxCubemapSize()", int32_t, system_info_max_cubemap_size, ()) {
    return gfx::caps().max_cubemap_size;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetMaxRenderTextureSize()", int32_t, system_info_max_rt_size, ()) {
    return gfx::caps().max_render_texture_size;
}

RADICAL_ICALL("UnityEngine.SystemInfo::SupportsTextureWrapMirrorOnce()", int32_t, system_info_mirror_once, ()) {
    return gfx::caps().mirror_once ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.SystemInfo::HasHiddenSurfaceRemovalOnGPU()", bool, system_info_hsr, ()) {
    return gfx::caps().hidden_surface_removal;
}

RADICAL_ICALL("UnityEngine.SystemInfo::HasTiledGPU()", bool, system_info_tiled_gpu, ()) { return gfx::caps().tiled_gpu; }

RADICAL_ICALL("UnityEngine.SystemInfo::Supports32bitsIndexBuffer()", bool, system_info_index32, ()) {
    return gfx::caps().index32;
}

// Radical doesn't expose explicit RenderPass LoadStoreActions (and D3D11 reports false).
RADICAL_ICALL("UnityEngine.SystemInfo::UsesLoadStoreActions()", bool, system_info_load_store_actions, ()) {
    return false;
}

RADICAL_ICALL("UnityEngine.SystemInfo::HasRenderTextureNative(UnityEngine.RenderTextureFormat)", bool,
              system_info_has_render_texture, (int32_t rtf)) {
    return gfx::supports_render_texture_format(rtf);
}

RADICAL_ICALL("UnityEngine.SystemInfo::SupportsBlendingOnRenderTextureFormatNative(UnityEngine.RenderTextureFormat)",
              bool, system_info_blend_render_texture, (int32_t rtf)) {
    return gfx::supports_blending_on_render_texture_format(rtf);
}

// One colour target per draw on every backend (Device::set_render_target).
RADICAL_ICALL("UnityEngine.SystemInfo::SupportedRenderTargetCount()", int32_t, system_info_render_target_count, ()) {
    return 1;
}

// What no backend does yet: reported missing, so games keep to the paths that draw. (D3D11 has all of these; the
// conformance probe system-info, case `missing`, records Unity's answers.)
#define RADICAL_SYSTEM_INFO_NONE(name, ret, fn) \
    RADICAL_ICALL("UnityEngine.SystemInfo::" name "()", ret, fn, ()) { return 0; }

RADICAL_SYSTEM_INFO_NONE("SupportsComputeShaders", bool, system_info_compute)
RADICAL_SYSTEM_INFO_NONE("SupportsGeometryShaders", bool, system_info_geometry)
RADICAL_SYSTEM_INFO_NONE("SupportsTessellationShaders", bool, system_info_tessellation)
RADICAL_SYSTEM_INFO_NONE("Supports3DTextures", bool, system_info_3d_textures)
RADICAL_SYSTEM_INFO_NONE("Supports3DRenderTextures", bool, system_info_3d_render_textures)
RADICAL_SYSTEM_INFO_NONE("Supports2DArrayTextures", bool, system_info_array_textures)
RADICAL_SYSTEM_INFO_NONE("SupportsCubemapArrayTextures", bool, system_info_cubemap_arrays)
RADICAL_SYSTEM_INFO_NONE("GetMaxTexture3DSize", int32_t, system_info_max_3d_size)
RADICAL_SYSTEM_INFO_NONE("GetMaxTextureArraySlices", int32_t, system_info_max_array_slices)
RADICAL_SYSTEM_INFO_NONE("SupportsInstancing", bool, system_info_instancing)
RADICAL_SYSTEM_INFO_NONE("SupportsShadows", bool, system_info_shadows)
RADICAL_SYSTEM_INFO_NONE("SupportsRawShadowDepthSampling", bool, system_info_raw_shadow_depth)
RADICAL_SYSTEM_INFO_NONE("SupportsMotionVectors", bool, system_info_motion_vectors)
RADICAL_SYSTEM_INFO_NONE("SupportsSeparatedRenderTargetsBlend", bool, system_info_separated_blend)
RADICAL_SYSTEM_INFO_NONE("SupportedRandomWriteTargetCount", int32_t, system_info_random_write_targets)
RADICAL_SYSTEM_INFO_NONE("GetCopyTextureSupport", int32_t, system_info_copy_texture)  // CopyTextureSupport.None
RADICAL_SYSTEM_INFO_NONE("SupportsMultisampledTextures", int32_t, system_info_msaa_textures)
RADICAL_SYSTEM_INFO_NONE("SupportsMultisampleAutoResolve", bool, system_info_msaa_resolve)
RADICAL_SYSTEM_INFO_NONE("SupportsMultisampledBackBuffer", bool, system_info_msaa_backbuffer)
RADICAL_SYSTEM_INFO_NONE("SupportsAsyncGPUReadback", bool, system_info_async_readback)
RADICAL_SYSTEM_INFO_NONE("SupportsGPUFence", bool, system_info_gpu_fence)
RADICAL_SYSTEM_INFO_NONE("SupportsAsyncCompute", bool, system_info_async_compute)

#undef RADICAL_SYSTEM_INFO_NONE
