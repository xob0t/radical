// UnityEngine.Experimental.Rendering.GraphicsFormat, TextureFormat and RenderTextureFormat, and
// the answers a Unity 6 D3D11 player gives about them (GraphicsFormatUtility, SystemInfo).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "gfx/device.h"

namespace radical::render::fmt {

// GraphicsFormat values used by name.
enum : int32_t {
    None = 0,
    R8_SRGB = 1, R8G8_SRGB = 2, R8G8B8_SRGB = 3, R8G8B8A8_SRGB = 4,
    R8_UNorm = 5, R8G8_UNorm = 6, R8G8B8_UNorm = 7, R8G8B8A8_UNorm = 8,
    R16_UNorm = 21, R16G16_UNorm = 22, R16G16B16A16_UNorm = 24,
    R16G16B16A16_UInt = 32,
    R32_SInt = 41, R32G32_SInt = 42, R32G32B32A32_SInt = 44,
    R16_SFloat = 45, R16G16_SFloat = 46, R16G16B16A16_SFloat = 48,
    R32_SFloat = 49, R32G32_SFloat = 50, R32G32B32A32_SFloat = 52,
    A8_UNorm = 55,
    B8G8R8_SRGB = 56, B8G8R8A8_SRGB = 57, B8G8R8_UNorm = 58, B8G8R8A8_UNorm = 59,
    B4G4R4A4_UNormPack16 = 67, B5G6R5_UNormPack16 = 69, B5G5R5A1_UNormPack16 = 71,
    B10G11R11_UFloatPack32 = 74, A2B10G10R10_UNormPack32 = 75,
    D16_UNorm = 90, D24_UNorm = 91, D24_UNorm_S8_UInt = 92, D32_SFloat = 93, D32_SFloat_S8_UInt = 94, S8_UInt = 95,
    RGBA_DXT1_SRGB = 96, RGBA_DXT1_UNorm = 97, RGBA_DXT3_SRGB = 98, RGBA_DXT3_UNorm = 99,
    RGBA_DXT5_SRGB = 100, RGBA_DXT5_UNorm = 101, R_BC4_UNorm = 102, R_BC4_SNorm = 103,
    RG_BC5_UNorm = 104, RG_BC5_SNorm = 105, RGB_BC6H_UFloat = 106, RGB_BC6H_SFloat = 107,
    RGBA_BC7_SRGB = 108, RGBA_BC7_UNorm = 109,
    D16_UNorm_S8_UInt = 151,
};

// TextureFormat values used by name.
namespace tex {
enum : int32_t {
    Alpha8 = 1, ARGB4444 = 2, RGB24 = 3, RGBA32 = 4, ARGB32 = 5, RGB565 = 7, R16 = 9, DXT1 = 10, DXT5 = 12,
    RGBA4444 = 13, BGRA32 = 14, RHalf = 15, RGHalf = 16, RGBAHalf = 17, RFloat = 18, RGFloat = 19, RGBAFloat = 20,
    BC6H = 24, BC7 = 25, BC4 = 26, BC5 = 27, RG16 = 62, R8 = 63,
};
}

int32_t from_render_texture_format(int32_t rtf, bool srgb);  // GetGraphicsFormat_Native_RenderTextureFormat
int32_t from_texture_format(int32_t tf, bool srgb);          // GetGraphicsFormat_Native_TextureFormat
int32_t to_render_texture_format(int32_t gf);                // GetRenderTextureFormat
int32_t to_texture_format(int32_t gf);                       // GetTextureFormat_Native_GraphicsFormat
int32_t depth_from_bits(int32_t bits);                       // GetDepthStencilFormatFromBitsLegacy_Native
int32_t depth_bits(int32_t gf);
bool is_srgb(int32_t gf);
bool is_depth_stencil(int32_t gf);
bool is_compressed(int32_t gf);
// SystemInfo.IsFormatSupported / GetCompatibleFormat. usage: GraphicsFormatUsage flags.
bool supported(int32_t gf, int32_t usage);
int32_t compatible(int32_t gf, int32_t usage);
bool supports_texture_format(int32_t tf);  // SystemInfo.SupportsTextureFormatNative
int32_t default_format(int32_t default_format, bool linear_color_space);  // SystemInfo.GetGraphicsFormat(DefaultFormat)
// The same for the project's PlayerSettings colour space (assets::Settings::active_color_space: 0 Gamma, 1 Linear).
int32_t default_format_for_color_space(int32_t default_format, int32_t active_color_space);

// The device format for a colour/depth GraphicsFormat (render textures, run-time textures).
// In gamma colour space textures sample without sRGB decoding, so sRGB formats map to UNorm.
gfx::Format to_device(int32_t gf);

// Converts serialized texture data (all mips, Unity's layout) to something the device takes.
// Returns false for formats we can't decode (then out is empty).
bool decode(int32_t texture_format, int width, int height, int mips, const uint8_t* data, size_t size,
            gfx::Format& out_format, std::vector<uint8_t>& out);
// The same for data the caller gives up. Formats the device takes as stored (block formats, RGBA32, ...) move `data`
// into `out`, trimmed to the whole mips it holds, so a large chain isn't held twice.
bool decode(int32_t texture_format, int width, int height, int mips, std::vector<uint8_t>&& data,
            gfx::Format& out_format, std::vector<uint8_t>& out);
// The bytes of mips 0 .. first-1 in a TextureFormat's serialized chain: where mip `first` starts. 0 for a format
// whose chain can't be entered part way (crunched) or that decode() doesn't know.
size_t mip_offset(int32_t texture_format, int width, int height, int first);
// Serialized byte size of a single mip of size `width` x `height`, or 0 for crunched/unknown formats.
size_t mip_size(int32_t texture_format, int width, int height);
// Decoded device byte size of a single sequential mip of size `width` x `height` (expanded to RGBA8 for
// expand formats, equal to mip_size for passthrough formats), or 0 for crunched/unknown/overflowing dimensions.
size_t decoded_mip_size(int32_t texture_format, int width, int height);
// Whether `texture_format` is a non-crunched format stored as sequential mips of known size.
// Sets `out_format` to the device format (RGBA8 when `out_expand` is true) and `out_expand` to whether each pixel
// expands to RGBA8. False for crunched and unknown formats.
bool mip_layout(int32_t texture_format, gfx::Format& out_format, bool& out_expand);

// Reads `len` bytes starting at `offset` into `dst`.
using DataReader = std::function<bool(uint64_t offset, void* dst, size_t len)>;

// Reads and decodes one sequential mip (`width` x `height`) starting at `base_offset` directly into caller-owned
// `dst[0..dst_bytes)` without C-heap allocation (`dst_bytes` must be at least `decoded_mip_size(...)`).
bool decode_mip_stream_into(int32_t texture_format, int width, int height, uint64_t base_offset,
                            const DataReader& read_data, uint8_t* dst, size_t dst_bytes);
// Reads and decodes one sequential mip (`width` x `height`) starting at `base_offset` into `out` (reusing `out`'s
// capacity). Expand formats stream through a small fixed chunk buffer so raw and RGBA8 copies are never held together.
bool decode_mip_stream(int32_t texture_format, int width, int height, uint64_t base_offset,
                       const DataReader& read_data, std::vector<uint8_t>& out);

// Downsamples an interleaved 8-bit UNorm image (channels in {1, 2, 4}: A8/R8, RG8, RGBA8/BGRA8)
// in-place by 2^steps per axis via single-pass box filtering, folding trailing odd pixels into the
// last output texel. Preserves `pixels` capacity when shrinking. Returns false without modifying
// `width`/`height` if dimensions <= 0, channels not in {1, 2, 4}, steps < 0, or `pixels.size()`
// does not equal `width * height * channels`.
bool box_downsample_unorm(std::vector<uint8_t>& pixels, int& width, int& height, int channels, int steps);
// Reads and decodes up to `mips` sequential mip levels (or a crunched chain) from `available_bytes` starting at
// `base_offset`, without holding a separate full raw buffer for sequential formats.
bool decode_stream(int32_t texture_format, int width, int height, int mips, uint64_t base_offset,
                   uint64_t available_bytes, const DataReader& read_data, gfx::Format& out_format,
                   std::vector<uint8_t>& out);
// The first mip of a width x height texture whose sides both fit max_side.
int fit_level(int width, int height, int max_side);

}  // namespace radical::render::fmt
