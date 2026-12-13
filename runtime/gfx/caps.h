// What the graphics backend built in can do, as SystemInfo reports it (bindings/system_info.cpp). Known without
// creating the device, so a query never opens the window.
//
// Each value is what Unity's player reports for that graphics API where Radical's backend does the same, and what
// Radical's backend does where it does less: a capability Radical can't deliver is reported missing, so a game takes
// the path that works (Standard Assets' image effects turn themselves off on a missing one; compute paths stay off).
// The D3D11 values are checked against Unity's own D3D11 player by the conformance probe `system-info`
// (tests/conformance/probes/system-info.md), whose `missing` case lists what Radical's D3D11 backend doesn't do yet.
#pragma once

#include <cstdint>

namespace radical::gfx {

struct Caps {
    int32_t device_type = 0;          // UnityEngine.Rendering.GraphicsDeviceType
    const char* device_name = "";     // SystemInfo.graphicsDeviceName
    const char* device_version = "";  // SystemInfo.graphicsDeviceVersion
    int32_t shader_level = 0;         // SystemInfo.graphicsShaderLevel
    int32_t npot = 0;                 // UnityEngine.NPOTSupport: 0 None, 1 Restricted, 2 Full
    int32_t max_texture_size = 0;
    int32_t max_cubemap_size = 0;
    int32_t max_render_texture_size = 0;
    bool reversed_z = false;               // SystemInfo.usesReversedZBuffer
    bool mirror_once = false;              // TextureWrapMode.MirrorOnce samples as such
    bool hidden_surface_removal = false;   // SystemInfo.hasHiddenSurfaceRemovalOnGPU
    bool tiled_gpu = false;                // SystemInfo.hasTiledGPU
    bool index32 = false;                  // 32-bit index buffers
    // Colour targets are 8-bit UNorm only: any other colour format is drawn as RGBA8, losing its range or precision,
    // so GraphicsFormatUsage.Render and Blend are reported for formats of 8 bits a channel or fewer (render/formats).
    bool color_targets_8bit = false;
    // Texture formats the backend can actually sample (no CPU decode fallback): GXM has no RGBA32F or RG11B10F.
    bool rgba32f_textures = false;
    bool rg11b10f_textures = false;
    // One bit per UnityEngine.RenderTextureFormat (1u << format): SystemInfo.SupportsRenderTextureFormat, and those
    // blended into (SupportsBlendingOnRenderTextureFormat).
    uint32_t render_texture_formats = 0;
    uint32_t blend_render_texture_formats = 0;
};

// The backend built in: D3D11 on Windows and Linux (DXVK-native, and the null renderer standing in for it), sceGxm on
// the Vita.
const Caps& caps();

bool supports_render_texture_format(int32_t rtf);
bool supports_blending_on_render_texture_format(int32_t rtf);

}  // namespace radical::gfx
