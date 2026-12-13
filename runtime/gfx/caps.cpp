#include "gfx/caps.h"

#include <initializer_list>

namespace radical::gfx {

namespace {

// UnityEngine.RenderTextureFormat.
enum Rtf : int32_t {
    ARGB32 = 0, Depth = 1, ARGBHalf = 2, Shadowmap = 3, RGB565 = 4, ARGB4444 = 5, ARGB1555 = 6, Default = 7,
    ARGB2101010 = 8, DefaultHDR = 9, ARGB64 = 10, ARGBFloat = 11, RGFloat = 12, RGHalf = 13, RFloat = 14, RHalf = 15,
    R8 = 16, ARGBInt = 17, RGInt = 18, RInt = 19, BGRA32 = 20, RGB111110Float = 22, RG32 = 23, RGBAUShort = 24,
    RG16 = 25, R16 = 28,
};

constexpr uint32_t bits(std::initializer_list<int32_t> formats) {
    uint32_t m = 0;
    for (int32_t f : formats) m |= 1u << f;
    return m;
}

#ifdef __vita__

// sceGxm on the Vita's SGX543MP4+. Unity can't be run there to record these; each value is the GPU's, as far as
// Radical's GXM backend (gfx/gxm/device_gxm.cpp) delivers it:
//   - PlayStationVita (12), the device type Unity's own Vita player reported (the enum value Unity 6 still has).
//   - Shader level 30: the GPU runs shader-model-3-class programs (GXP: no geometry or tessellation stages, no
//     compute, no integer render targets). Standard Assets' image effects need 20 or 30; DX11-only paths need 50.
//   - NPOT Restricted: GXM samples textures of any size, but one whose sides aren't powers of two can only clamp
//     (the backend clamps its wrap modes) and block-compressed ones must be powers of two.
//   - 4096: SCE_GXM_MAX_TEXTURE_DIMENSION, for textures, cubemaps and render targets.
//   - Reversed Z and v = 0 at the top: the backend draws in Direct3D's conventions (gfx/device.h).
//   - Hidden surface removal and a tiled GPU: the SGX is a tile-based deferred renderer.
//   - Colour targets: the backend draws RGBA8 and R8 (U8U8U8U8_ABGR, U8_R) and every other colour format as RGBA8,
//     so a format of 8 bits a channel or fewer draws at its precision or better and is reported; the float, 10-bit
//     and 16-bit ones would lose range or precision and are not (no HDR targets on the Vita: Device::hdr_targets).
//     Depth: the camera depth texture (Camera.depthTextureMode). No shadow maps (no shadow sampling).
//   - Sampled textures: GXM has no RGBA32F or RG11B10F texture format (device_gxm.cpp texture_format) and neither is
//     CPU-decoded (bc::decodable), so SupportsTextureFormat(RGBAFloat) and IsFormatSupported(R32G32B32A32_SFloat /
//     B10G11R11_UFloatPack32) report false.
constexpr Caps kCaps = {
    /*device_type*/ 12,
    /*device_name*/ "Radical GXM",
    /*device_version*/ "sceGxm",
    /*shader_level*/ 30,
    /*npot*/ 1,
    /*max_texture_size*/ 4096,
    /*max_cubemap_size*/ 4096,
    /*max_render_texture_size*/ 4096,
    /*reversed_z*/ true,
    /*mirror_once*/ true,  // SCE_GXM_TEXTURE_ADDR_MIRROR_CLAMP
    /*hidden_surface_removal*/ true,
    /*tiled_gpu*/ true,
    /*index32*/ true,
    /*color_targets_8bit*/ true,
    /*rgba32f_textures*/ false,
    /*rg11b10f_textures*/ false,
    bits({ARGB32, Depth, RGB565, ARGB4444, ARGB1555, Default, R8, BGRA32, RG16}),
    bits({ARGB32, RGB565, ARGB4444, ARGB1555, Default, R8, BGRA32, RG16}),
};

#else

// Direct3D 11, as Unity 6's D3D11 player reports it (the conformance probe system-info records them), less what
// Radical's D3D11 backend doesn't do: no shadow maps (no comparison sampling), no 16-bit UNorm targets (ARGB64 draws
// as half floats, R16 and RG32 not at all) and no integer targets.
constexpr Caps kCaps = {
    /*device_type*/ 2,  // Direct3D11
    /*device_name*/ "Radical D3D11",
    /*device_version*/ "Direct3D 11.0",
    /*shader_level*/ 50,
    /*npot*/ 2,
    /*max_texture_size*/ 16384,
    /*max_cubemap_size*/ 16384,
    /*max_render_texture_size*/ 16384,
    /*reversed_z*/ true,
    /*mirror_once*/ true,
    /*hidden_surface_removal*/ false,
    /*tiled_gpu*/ false,
    /*index32*/ true,
    /*color_targets_8bit*/ false,
    /*rgba32f_textures*/ true,
    /*rg11b10f_textures*/ true,
    bits({ARGB32, Depth, ARGBHalf, RGB565, ARGB4444, ARGB1555, Default, ARGB2101010, DefaultHDR, ARGBFloat, RGFloat,
          RGHalf, RFloat, RHalf, R8, BGRA32, RGB111110Float, RG16}),
    bits({ARGB32, ARGBHalf, RGB565, ARGB4444, ARGB1555, Default, ARGB2101010, DefaultHDR, ARGBFloat, RGFloat, RGHalf,
          RFloat, RHalf, R8, BGRA32, RGB111110Float, RG16}),
};

#endif

bool has(uint32_t mask, int32_t rtf) { return rtf >= 0 && rtf < 32 && (mask >> rtf) & 1u; }

}  // namespace

const Caps& caps() { return kCaps; }

bool supports_render_texture_format(int32_t rtf) { return has(kCaps.render_texture_formats, rtf); }

bool supports_blending_on_render_texture_format(int32_t rtf) { return has(kCaps.blend_render_texture_formats, rtf); }

}  // namespace radical::gfx
