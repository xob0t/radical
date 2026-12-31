#include "render/formats.h"

#include <algorithm>
#include <climits>
#include <cstring>

#include "gfx/caps.h"
#include "render/crunch.h"

namespace radical::render::fmt {

int32_t from_render_texture_format(int32_t rtf, bool srgb) {
    switch (rtf) {
        case 0: case 7: return srgb ? R8G8B8A8_SRGB : R8G8B8A8_UNorm;  // ARGB32, Default
        case 1: case 3: return None;                                    // Depth, Shadowmap
        case 2: case 9: return R16G16B16A16_SFloat;                     // ARGBHalf, DefaultHDR
        case 4: return B5G6R5_UNormPack16;
        case 5: return B4G4R4A4_UNormPack16;
        case 6: return 72;  // ARGB1555: A1R5G5B5_UNormPack16
        case 8: return A2B10G10R10_UNormPack32;
        case 10: return R16G16B16A16_UNorm;
        case 11: return R32G32B32A32_SFloat;
        case 12: return R32G32_SFloat;
        case 13: return R16G16_SFloat;
        case 14: return R32_SFloat;
        case 15: return R16_SFloat;
        case 16: return srgb ? R8_SRGB : R8_UNorm;
        case 17: return R32G32B32A32_SInt;
        case 18: return R32G32_SInt;
        case 19: return R32_SInt;
        case 20: return srgb ? B8G8R8A8_SRGB : B8G8R8A8_UNorm;
        case 22: return B10G11R11_UFloatPack32;
        case 23: return R16G16_UNorm;
        case 24: return R16G16B16A16_UInt;
        case 25: return srgb ? R8G8_SRGB : R8G8_UNorm;
        case 28: return R16_UNorm;
    }
    return srgb ? R8G8B8A8_SRGB : R8G8B8A8_UNorm;
}

int32_t to_render_texture_format(int32_t gf) {
    switch (gf) {
        case R8G8B8A8_SRGB: case R8G8B8A8_UNorm: return 0;
        case R16G16B16A16_SFloat: return 2;
        case B5G6R5_UNormPack16: return 4;
        case B4G4R4A4_UNormPack16: return 5;
        case 72: return 6;
        case A2B10G10R10_UNormPack32: return 8;
        case R16G16B16A16_UNorm: return 10;
        case R32G32B32A32_SFloat: return 11;
        case R32G32_SFloat: return 12;
        case R16G16_SFloat: return 13;
        case R32_SFloat: return 14;
        case R16_SFloat: return 15;
        case R8_SRGB: case R8_UNorm: return 16;
        case R32G32B32A32_SInt: return 17;
        case R32G32_SInt: return 18;
        case R32_SInt: return 19;
        case B8G8R8A8_SRGB: case B8G8R8A8_UNorm: return 20;
        case B10G11R11_UFloatPack32: return 22;
        case R16G16_UNorm: return 23;
        case R16G16B16A16_UInt: return 24;
        case R8G8_SRGB: case R8G8_UNorm: return 25;
        case R16_UNorm: return 28;
    }
    if (is_depth_stencil(gf)) return 1;
    return 0;
}

int32_t from_texture_format(int32_t tf, bool srgb) {
    switch (tf) {
        case tex::Alpha8: return A8_UNorm;
        case tex::ARGB4444: return B4G4R4A4_UNormPack16;
        case tex::RGB24: return srgb ? R8G8B8_SRGB : R8G8B8_UNorm;
        case tex::RGBA32: case tex::ARGB32: return srgb ? R8G8B8A8_SRGB : R8G8B8A8_UNorm;
        case tex::RGB565: return B5G6R5_UNormPack16;
        case tex::R16: return R16_UNorm;
        case tex::DXT1: case 28: return srgb ? RGBA_DXT1_SRGB : RGBA_DXT1_UNorm;
        case tex::DXT5: case 29: return srgb ? RGBA_DXT5_SRGB : RGBA_DXT5_UNorm;
        case tex::RGBA4444: return 66;
        case tex::BGRA32: return srgb ? B8G8R8A8_SRGB : B8G8R8A8_UNorm;
        case tex::RHalf: return R16_SFloat;
        case tex::RGHalf: return R16G16_SFloat;
        case tex::RGBAHalf: return R16G16B16A16_SFloat;
        case tex::RFloat: return R32_SFloat;
        case tex::RGFloat: return R32G32_SFloat;
        case tex::RGBAFloat: return R32G32B32A32_SFloat;
        case 22: return 73;  // RGB9e5Float
        case tex::BC6H: return RGB_BC6H_UFloat;
        case tex::BC7: return srgb ? RGBA_BC7_SRGB : RGBA_BC7_UNorm;
        case tex::BC4: return R_BC4_UNorm;
        case tex::BC5: return RG_BC5_UNorm;
        case tex::RG16: return srgb ? R8G8_SRGB : R8G8_UNorm;
        case tex::R8: return srgb ? R8_SRGB : R8_UNorm;
    }
    return None;
}

int32_t to_texture_format(int32_t gf) {
    switch (gf) {
        case R8G8B8A8_SRGB: case R8G8B8A8_UNorm: return tex::RGBA32;
        case R8G8B8_SRGB: case R8G8B8_UNorm: return tex::RGB24;
        case B8G8R8A8_SRGB: case B8G8R8A8_UNorm: return tex::BGRA32;
        case R8_SRGB: case R8_UNorm: return tex::R8;
        case A8_UNorm: return tex::Alpha8;
        case R8G8_SRGB: case R8G8_UNorm: return tex::RG16;
        case R16_SFloat: return tex::RHalf;
        case R16G16_SFloat: return tex::RGHalf;
        case R16G16B16A16_SFloat: return tex::RGBAHalf;
        case R32_SFloat: return tex::RFloat;
        case R32G32_SFloat: return tex::RGFloat;
        case R32G32B32A32_SFloat: return tex::RGBAFloat;
        case RGBA_DXT1_SRGB: case RGBA_DXT1_UNorm: return tex::DXT1;
        case RGBA_DXT5_SRGB: case RGBA_DXT5_UNorm: return tex::DXT5;
        case RGBA_BC7_SRGB: case RGBA_BC7_UNorm: return tex::BC7;
        case R_BC4_UNorm: return tex::BC4;
        case RG_BC5_UNorm: return tex::BC5;
        case RGB_BC6H_UFloat: return tex::BC6H;
        case R16_UNorm: return tex::R16;
        case B5G6R5_UNormPack16: return tex::RGB565;
        case 66: return tex::RGBA4444;
        case B4G4R4A4_UNormPack16: return tex::ARGB4444;
    }
    return tex::RGBA32;
}

int32_t depth_from_bits(int32_t bits) {
    if (bits <= 0) return None;
    if (bits <= 16) return D16_UNorm;
    if (bits <= 24) return D24_UNorm_S8_UInt;
    return D32_SFloat_S8_UInt;
}

int32_t depth_bits(int32_t gf) {
    switch (gf) {
        case D16_UNorm: case D16_UNorm_S8_UInt: return 16;
        case D24_UNorm: case D24_UNorm_S8_UInt: return 24;
        case D32_SFloat: case D32_SFloat_S8_UInt: return 32;
    }
    return 0;
}

bool is_srgb(int32_t gf) {
    switch (gf) {
        case 1: case 2: case 3: case 4: case 56: case 57: case 81: case 83: case 85:
        case 96: case 98: case 100: case 108: case 110: case 112: case 114: case 116:
        case 119: case 121: case 123: case 129: case 131: case 133: case 135: case 137: case 139:
            return true;
    }
    return false;
}

bool is_depth_stencil(int32_t gf) { return (gf >= D16_UNorm && gf <= S8_UInt) || gf == D16_UNorm_S8_UInt; }

bool is_compressed(int32_t gf) { return (gf >= 96 && gf <= 140) || (gf >= 145 && gf <= 150); }

namespace {
constexpr int32_t kRender = 0x10, kBlend = 0x20, kReadPixels = 0x200, kLoadStore = 0x400, kMSAA = 0x800 | 0x1000 | 0x2000;

bool three_channel(int32_t gf) {
    switch (gf) {
        case 3: case 7: case 11: case 15: case 19: case 23: case 27: case 31: case 35: case 47:
        case 56: case 58: case 60: case 62: case 64: case 39: case 43: case 51:
            return true;
    }
    return false;
}

// UNorm colour formats of 8 bits a channel or fewer: R8..R8G8B8A8 (sRGB and UNorm), B8G8R8(A8), the 16-bit packed
// ones (R4G4B4A4 .. A1R5G5B5).
bool unorm8_or_less(int32_t gf) {
    return (gf >= R8_SRGB && gf <= R8G8B8A8_UNorm) || gf == A8_UNorm || (gf >= B8G8R8_SRGB && gf <= B8G8R8A8_UNorm) ||
           (gf >= 66 && gf <= 72);
}
}  // namespace

bool supported(int32_t gf, int32_t usage) {
    if (gf <= None) return false;
    if (is_compressed(gf)) {
        if (gf > RGBA_BC7_UNorm) return false;  // PVRTC, ETC, EAC, ASTC: not on D3D11
        return !(usage & (kRender | kBlend | kReadPixels | kLoadStore | kMSAA));
    }
    if (is_depth_stencil(gf)) {
        if (gf == D24_UNorm || gf == S8_UInt || gf == D16_UNorm_S8_UInt) return false;
        return !(usage & (kBlend | kReadPixels | kLoadStore));
    }
    if (three_channel(gf)) {
        // No 24/48-bit formats in D3D11; Unity expands them for sampling only.
        if (gf == 3 || gf == 7 || gf == 56 || gf == 58) return !(usage & (kRender | kBlend | kLoadStore | kMSAA));
        return false;
    }
    if (gf == A8_UNorm) return !(usage & (kRender | kBlend | kLoadStore | kMSAA));
    if (gf > 95 && gf != D16_UNorm_S8_UInt) return false;
    if (gf >= 81 && gf <= 86) return false;  // XR formats
    if (gf == R32G32B32A32_SFloat && !gfx::caps().rgba32f_textures) return false;
    if (gf == B10G11R11_UFloatPack32 && !gfx::caps().rg11b10f_textures) return false;
    // A backend whose colour targets are 8-bit (sceGxm) draws any other colour format as RGBA8: only formats of 8 bits
    // a channel or fewer keep their range and precision there (gfx/caps.h).
    if ((usage & (kRender | kBlend | kMSAA)) && gfx::caps().color_targets_8bit && !unorm8_or_less(gf)) return false;
    return true;
}

int32_t compatible(int32_t gf, int32_t usage) {
    if (gf <= None) return None;
    if (supported(gf, usage)) return gf;
    switch (gf) {
        case R8G8B8_SRGB: return R8G8B8A8_SRGB;
        case R8G8B8_UNorm: return R8G8B8A8_UNorm;
        case B8G8R8_SRGB: return B8G8R8A8_SRGB;
        case B8G8R8_UNorm: return B8G8R8A8_UNorm;
        case D24_UNorm: return D24_UNorm_S8_UInt;
        case D16_UNorm_S8_UInt: return D24_UNorm_S8_UInt;
    }
    if (is_depth_stencil(gf)) return D32_SFloat_S8_UInt;
    return is_srgb(gf) ? R8G8B8A8_SRGB : R8G8B8A8_UNorm;
}

bool supports_texture_format(int32_t tf) {
    if (tf >= 30 && tf <= 34) return false;  // PVRTC, ETC_RGB4
    if (tf >= 41 && tf <= 53) return false;  // EAC, ETC2, ASTC
    if (tf >= 64 && tf <= 71) return false;  // ETC crunched, ASTC HDR
    if (tf == tex::RGBAFloat && !gfx::caps().rgba32f_textures) return false;
    return tf > 0;
}

int32_t default_format(int32_t df, bool linear) {
    switch (df) {
        case 0: return linear ? R8G8B8A8_SRGB : R8G8B8A8_UNorm;  // LDR
        case 1: return R16G16B16A16_SFloat;                       // HDR
        case 2: return D32_SFloat_S8_UInt;                        // DepthStencil
        case 3: return D32_SFloat;                                // Shadow
        case 4: return R8G8B8A8_UNorm;                            // Video
    }
    return R8G8B8A8_UNorm;
}

int32_t default_format_for_color_space(int32_t df, int32_t active_color_space) {
    return default_format(df, active_color_space == 1);
}

gfx::Format to_device(int32_t gf) {
    switch (gf) {
        case R8G8B8A8_SRGB: case R8G8B8A8_UNorm: return gfx::Format::RGBA8;
        case B8G8R8A8_SRGB: case B8G8R8A8_UNorm: return gfx::Format::BGRA8;
        case R8_SRGB: case R8_UNorm: return gfx::Format::R8;
        case A8_UNorm: return gfx::Format::A8;
        case R8G8_SRGB: case R8G8_UNorm: return gfx::Format::RG8;
        case R16_SFloat: return gfx::Format::R16F;
        case R16G16_SFloat: return gfx::Format::RG16F;
        case B10G11R11_UFloatPack32: return gfx::Format::RG11B10F;  // RenderTexture::create: half float where unsupported
        case R16G16B16A16_UNorm: return gfx::Format::RGBA16_UNorm;
        case R16G16B16A16_SFloat: case A2B10G10R10_UNormPack32: return gfx::Format::RGBA16F;
        case R32_SFloat: return gfx::Format::R32F;
        case R32G32_SFloat: return gfx::Format::RG32F;
        case R32G32B32A32_SFloat: return gfx::Format::RGBA32F;
        case D16_UNorm: return gfx::Format::D16;
        case D24_UNorm: case D24_UNorm_S8_UInt: case D16_UNorm_S8_UInt: return gfx::Format::D24S8;
        case D32_SFloat: return gfx::Format::D32F;
        case D32_SFloat_S8_UInt: return gfx::Format::D32FS8;
    }
    return gfx::Format::RGBA8;
}

namespace {

bool mul_size_checked(size_t a, size_t b, size_t& out) {
    if (a != 0 && b > SIZE_MAX / a) return false;
    out = a * b;
    return true;
}

bool mul3_size_checked(size_t a, size_t b, size_t c, size_t& out) {
    size_t ab = 0;
    return mul_size_checked(a, b, ab) && mul_size_checked(ab, c, out);
}

size_t src_mip_size(int32_t tf, int w, int h) {
    if (w <= 0 || h <= 0) return 0;
    size_t n = 0;
    switch (tf) {
        case tex::DXT1: case tex::BC4:
            return mul3_size_checked((size_t(w) + 3u) / 4u, (size_t(h) + 3u) / 4u, 8u, n) ? n : 0;
        case tex::DXT5: case tex::BC5: case tex::BC6H: case tex::BC7:
            return mul3_size_checked((size_t(w) + 3u) / 4u, (size_t(h) + 3u) / 4u, 16u, n) ? n : 0;
        case tex::Alpha8: case tex::R8:
            return mul_size_checked(size_t(w), size_t(h), n) ? n : 0;
        case tex::ARGB4444: case tex::RGBA4444: case tex::RGB565: case tex::R16: case tex::RG16: case tex::RHalf:
            return mul3_size_checked(size_t(w), size_t(h), 2u, n) ? n : 0;
        case tex::RGB24:
            return mul3_size_checked(size_t(w), size_t(h), 3u, n) ? n : 0;
        case tex::RGBA32: case tex::ARGB32: case tex::BGRA32: case tex::RGHalf: case tex::RFloat:
            return mul3_size_checked(size_t(w), size_t(h), 4u, n) ? n : 0;
        case tex::RGBAHalf: case tex::RGFloat:
            return mul3_size_checked(size_t(w), size_t(h), 8u, n) ? n : 0;
        case tex::RGBAFloat:
            return mul3_size_checked(size_t(w), size_t(h), 16u, n) ? n : 0;
    }
    return 0;
}

}  // namespace

namespace {

// The device format of a TextureFormat that decode() converts mip by mip, and whether each pixel is converted to
// RGBA8 (`expand`) or the bytes are taken as they are. False for crunched and unknown formats.
bool device_format(int32_t tf, gfx::Format& f, bool& expand) {
    expand = false;
    switch (tf) {
        case tex::Alpha8: f = gfx::Format::A8; break;
        case tex::RGBA32: f = gfx::Format::RGBA8; break;
        case tex::BGRA32: f = gfx::Format::BGRA8; break;
        case tex::R8: f = gfx::Format::R8; break;
        case tex::RG16: f = gfx::Format::RG8; break;
        case tex::RHalf: f = gfx::Format::R16F; break;
        case tex::RGHalf: f = gfx::Format::RG16F; break;
        case tex::RGBAHalf: f = gfx::Format::RGBA16F; break;
        case tex::RFloat: f = gfx::Format::R32F; break;
        case tex::RGFloat: f = gfx::Format::RG32F; break;
        case tex::RGBAFloat: f = gfx::Format::RGBA32F; break;
        case tex::DXT1: f = gfx::Format::BC1; break;
        case tex::DXT5: f = gfx::Format::BC3; break;
        case tex::BC4: f = gfx::Format::BC4; break;
        case tex::BC5: f = gfx::Format::BC5; break;
        case tex::BC7: f = gfx::Format::BC7; break;
        case tex::ARGB32: case tex::RGB24: case tex::RGB565: case tex::ARGB4444: case tex::RGBA4444:
        case tex::R16:
            f = gfx::Format::RGBA8;
            expand = true;
            break;
        default:
            return false;
    }
    return true;
}

size_t expand_src_bpp(int32_t tf) {
    switch (tf) {
        case tex::ARGB32: return 4;
        case tex::RGB24: return 3;
        case tex::R16: case tex::RGB565: case tex::ARGB4444: case tex::RGBA4444: return 2;
    }
    return 0;
}

void expand_pixels(int32_t tf, const uint8_t* s, uint8_t* d, size_t px) {
    for (size_t i = 0; i < px; i++, d += 4) {
        switch (tf) {
            case tex::ARGB32: d[0] = s[i * 4 + 1]; d[1] = s[i * 4 + 2]; d[2] = s[i * 4 + 3]; d[3] = s[i * 4]; break;
            case tex::RGB24: d[0] = s[i * 3]; d[1] = s[i * 3 + 1]; d[2] = s[i * 3 + 2]; d[3] = 255; break;
            case tex::Alpha8: d[0] = d[1] = d[2] = 0; d[3] = s[i]; break;
            case tex::R16: d[0] = s[i * 2 + 1]; d[1] = d[2] = 0; d[3] = 255; break;
            case tex::RGB565: {
                uint16_t v = uint16_t(s[i * 2] | s[i * 2 + 1] << 8);
                d[0] = uint8_t(((v >> 11) & 31) * 255 / 31);
                d[1] = uint8_t(((v >> 5) & 63) * 255 / 63);
                d[2] = uint8_t((v & 31) * 255 / 31);
                d[3] = 255;
                break;
            }
            case tex::ARGB4444: case tex::RGBA4444: {
                uint16_t v = uint16_t(s[i * 2] | s[i * 2 + 1] << 8);
                uint8_t n0 = uint8_t((v >> 12) & 15), n1 = uint8_t((v >> 8) & 15), n2 = uint8_t((v >> 4) & 15), n3 = uint8_t(v & 15);
                if (tf == tex::ARGB4444) { d[3] = n0 * 17; d[0] = n1 * 17; d[1] = n2 * 17; d[2] = n3 * 17; }
                else { d[0] = n0 * 17; d[1] = n1 * 17; d[2] = n2 * 17; d[3] = n3 * 17; }
                break;
            }
        }
    }
}

}  // namespace

bool mip_layout(int32_t tf, gfx::Format& out_format, bool& out_expand) {
    return device_format(tf, out_format, out_expand);
}

size_t mip_size(int32_t tf, int width, int height) {
    gfx::Format f;
    bool expand;
    if (!device_format(tf, f, expand) || width <= 0 || height <= 0) return 0;
    return src_mip_size(tf, width, height);
}

size_t decoded_mip_size(int32_t tf, int width, int height) {
    gfx::Format f;
    bool expand = false;
    if (width <= 0 || height <= 0 || !device_format(tf, f, expand)) return 0;
    if (!expand) return src_mip_size(tf, width, height);
    if (expand_src_bpp(tf) == 0 || src_mip_size(tf, width, height) == 0) return 0;
    size_t n = 0;
    return mul3_size_checked(size_t(width), size_t(height), 4u, n) ? n : 0;
}

int fit_level(int width, int height, int max_side) {
    max_side = std::max(1, max_side);
    int level = 0;
    while ((width >> level) > max_side || (height >> level) > max_side) level++;
    return level;
}

size_t mip_offset(int32_t tf, int width, int height, int first) {
    gfx::Format f;
    bool expand;
    if (!device_format(tf, f, expand)) return 0;
    size_t pos = 0;
    for (int m = 0; m < first; m++) pos += src_mip_size(tf, std::max(1, width >> m), std::max(1, height >> m));
    return pos;
}

bool decode(int32_t tf, int width, int height, int mips, std::vector<uint8_t>&& data, gfx::Format& out_format,
            std::vector<uint8_t>& out) {
    gfx::Format f;
    bool expand;
    if (!device_format(tf, f, expand) || expand) {
        const std::vector<uint8_t> in = std::move(data);
        return decode(tf, width, height, mips, in.data(), in.size(), out_format, out);
    }
    // Taken as stored: the whole mips the data holds, without a copy.
    size_t pos = 0;
    for (int m = 0; m < mips; m++) {
        size_t n = src_mip_size(tf, std::max(1, width >> m), std::max(1, height >> m));
        if (pos + n > data.size()) break;
        pos += n;
    }
    out_format = f;
    data.resize(pos);
    out = std::move(data);
    data.clear();
    return !out.empty();
}

bool decode(int32_t tf, int width, int height, int mips, const uint8_t* data, size_t size, gfx::Format& out_format,
            std::vector<uint8_t>& out) {
    out.clear();
    if (tf == 28 || tf == 29) {  // DXT1Crunched, DXT5Crunched
        return crunch::decode(data, size, width, height, mips, out_format, out);
    }
    gfx::Format f;
    bool expand = false;  // converted to RGBA8 pixel by pixel
    if (!device_format(tf, f, expand)) return false;
    out_format = f;
    size_t pos = 0;
    for (int m = 0; m < mips; m++) {
        int w = std::max(1, width >> m), h = std::max(1, height >> m);
        size_t n = src_mip_size(tf, w, h);
        if (pos + n > size) break;
        const uint8_t* s = data + pos;
        pos += n;
        if (!expand) {
            out.insert(out.end(), s, s + n);
            continue;
        }
        size_t px = size_t(w) * h;
        size_t base = out.size();
        out.resize(base + px * 4);
        expand_pixels(tf, s, out.data() + base, px);
    }
    return !out.empty();
}

bool decode_mip_stream_into(int32_t tf, int width, int height, uint64_t base_offset, const DataReader& read_data,
                            uint8_t* dst, size_t dst_bytes) {
    gfx::Format f;
    bool expand = false;
    if (!read_data || !dst || width <= 0 || height <= 0 || !device_format(tf, f, expand)) return false;
    const size_t need = decoded_mip_size(tf, width, height);
    if (need == 0 || dst_bytes < need) return false;
    if (!expand) return read_data(base_offset, dst, need);
    const size_t bpp = expand_src_bpp(tf);
    if (bpp == 0) return false;
    const size_t px = size_t(width) * size_t(height);
    constexpr size_t kChunkPixels = 1024;  // <= 4 KiB stack scratch, zero C-heap allocation
    uint8_t chunk[kChunkPixels * 4];
    for (size_t done = 0; done < px;) {
        const size_t take = std::min(kChunkPixels, px - done);
        if (!read_data(base_offset + uint64_t(done) * bpp, chunk, take * bpp)) return false;
        expand_pixels(tf, chunk, dst + done * 4, take);
        done += take;
    }
    return true;
}

bool decode_mip_stream(int32_t tf, int width, int height, uint64_t base_offset, const DataReader& read_data,
                       std::vector<uint8_t>& out) {
    const size_t need = decoded_mip_size(tf, width, height);
    if (need == 0 || !read_data) return false;
    out.resize(need);
    return decode_mip_stream_into(tf, width, height, base_offset, read_data, out.data(), out.size());
}

bool decode_stream(int32_t tf, int width, int height, int mips, uint64_t base_offset, uint64_t available_bytes,
                   const DataReader& read_data, gfx::Format& out_format, std::vector<uint8_t>& out) {
    out.clear();
    if (!read_data || width <= 0 || height <= 0 || mips <= 0 || available_bytes == 0) return false;
    if (tf == 28 || tf == 29) {  // DXT1Crunched, DXT5Crunched
        if (available_bytes > SIZE_MAX) return false;
        std::vector<uint8_t> raw(static_cast<size_t>(available_bytes));
        if (!read_data(base_offset, raw.data(), raw.size())) return false;
        return crunch::decode(raw.data(), raw.size(), width, height, mips, out_format, out);
    }
    gfx::Format f;
    bool expand = false;
    if (!device_format(tf, f, expand)) return false;
    out_format = f;
    if (!expand) {
        size_t total = 0;
        for (int m = 0; m < mips; m++) {
            const size_t n = src_mip_size(tf, std::max(1, width >> m), std::max(1, height >> m));
            if (uint64_t(total) + n > available_bytes) break;
            total += n;
        }
        if (total == 0) return false;
        out.resize(total);
        if (!read_data(base_offset, out.data(), total)) {
            out.clear();
            return false;
        }
        return true;
    }
    const size_t bpp = expand_src_bpp(tf);
    if (bpp == 0) return false;
    uint64_t src_total = 0;
    size_t dst_total = 0;
    int count = 0;
    for (int m = 0; m < mips; m++) {
        const int w = std::max(1, width >> m), h = std::max(1, height >> m);
        const size_t n = src_mip_size(tf, w, h);
        if (src_total + n > available_bytes) break;
        src_total += n;
        dst_total += size_t(w) * size_t(h) * 4;
        count++;
    }
    if (count == 0) return false;
    out.resize(dst_total);
    constexpr size_t kChunkPixels = 16384;  // <= 64 KiB raw scratch
    std::vector<uint8_t> chunk(std::min(dst_total / 4, kChunkPixels) * bpp);
    uint64_t src_pos = base_offset;
    size_t dst_pos = 0;
    for (int m = 0; m < count; m++) {
        const int w = std::max(1, width >> m), h = std::max(1, height >> m);
        const size_t px = size_t(w) * size_t(h);
        for (size_t done = 0; done < px;) {
            const size_t take = std::min(kChunkPixels, px - done);
            if (!read_data(src_pos, chunk.data(), take * bpp)) {
                out.clear();
                return false;
            }
            expand_pixels(tf, chunk.data(), out.data() + dst_pos, take);
            src_pos += uint64_t(take) * bpp;
            dst_pos += take * 4;
            done += take;
        }
    }
    return true;
}

bool box_downsample_unorm(std::vector<uint8_t>& pixels, int& width, int& height, int channels, int steps) {
    if (width <= 0 || height <= 0 || steps < 0 || (channels != 1 && channels != 2 && channels != 4)) return false;
    const uint64_t expected = uint64_t(width) * uint64_t(height) * uint64_t(channels);
    if (pixels.size() != expected) return false;
    if (steps == 0 || (width == 1 && height == 1)) return true;

    const int eff_steps = std::min(steps, 30);
    const int out_w = std::max(1, width >> eff_steps);
    const int out_h = std::max(1, height >> eff_steps);
    const int step_px = (eff_steps < 30) ? (1 << eff_steps) : INT_MAX;
    const size_t ch = size_t(channels);

    // Stream one output row at a time into a tiny row accumulator and write directly back into
    // `pixels` in-place (for every oy >= 0, oy * out_w <= y0 * width, so completed output rows
    // never overwrite unread input rows, and `pixels.capacity()` is preserved across cubemap faces).
    std::vector<uint64_t> row_sum(size_t(out_w) * ch);
    std::vector<uint64_t> row_cnt(static_cast<size_t>(out_w));
    const uint8_t* src = pixels.data();
    uint8_t* dst = pixels.data();

    for (int oy = 0; oy < out_h; ++oy) {
        std::fill(row_sum.begin(), row_sum.end(), 0ull);
        std::fill(row_cnt.begin(), row_cnt.end(), 0ull);
        const int y0 = (oy == 0) ? 0 : oy * step_px;
        const int y1 = (oy == out_h - 1) ? height : std::min(height, (oy + 1) * step_px);
        for (int y = y0; y < y1; ++y) {
            const uint8_t* srow = src + size_t(y) * size_t(width) * ch;
            for (int x = 0; x < width; ++x) {
                const int ox = std::min(x >> eff_steps, out_w - 1);
                row_cnt[size_t(ox)] += 1ull;
                uint64_t* acc = row_sum.data() + size_t(ox) * ch;
                const uint8_t* px = srow + size_t(x) * ch;
                for (size_t c = 0; c < ch; ++c) acc[c] += px[c];
            }
        }
        uint8_t* drow = dst + size_t(oy) * size_t(out_w) * ch;
        for (int ox = 0; ox < out_w; ++ox) {
            const uint64_t cnt = row_cnt[size_t(ox)];
            const uint64_t* acc = row_sum.data() + size_t(ox) * ch;
            uint8_t* out = drow + size_t(ox) * ch;
            for (size_t c = 0; c < ch; ++c) out[c] = uint8_t((acc[c] + (cnt >> 1)) / cnt);
        }
    }
    pixels.resize(size_t(out_w) * size_t(out_h) * ch);
    width = out_w;
    height = out_h;
    return true;
}

}  // namespace radical::render::fmt
