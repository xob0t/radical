// Icalls of Texture, Texture2D, RenderTexture, ImageConversion, GraphicsFormatUtility and the
// format questions of SystemInfo. Earlier bindings pass managed objects and arrays directly.
#include <algorithm>
#include <cmath>
#include <cstring>
#if defined(__ARM_NEON) && defined(__ARMEL__)
#include <arm_neon.h>
#endif

#include "assets/settings.h"
#include "bindings/direct.h"
#include "core/log.h"
#include "render/formats.h"
#include "render/half_color.h"
#include "render/image.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/texture_pack.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

extern "C" int stbi_write_jpg_to_func(void (*func)(void*, void*, int), void* context, int x, int y, int comp,
                                      const void* data, int quality);

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

namespace {

// UnityEngine.RenderTextureDescriptor's field offsets, read from the metadata once.
struct DescLayout {
    int width = -1, height, msaa, volume, mips, gformat, stencil, depth, dimension, shadow, vr, flags, memoryless;
    int depth_index = -1;
    bool ok = false;
};

const DescLayout& desc_layout() {
    static DescLayout d;
    static bool done = false;
    if (done) return d;
    done = true;
    Il2CppClass* k = managed::find_class("UnityEngine", "RenderTextureDescriptor");
    if (!k) return d;
    const int obj_header = int(managed::object_header_size());
    auto off = [&](const char* name) {
        FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(k, name);
        // Value-type field offsets count the boxed object's header.
        return f ? int(il2cpp::il2cpp_field_get_offset(f)) - obj_header : -1;
    };
    d.width = off("<width>k__BackingField");
    d.height = off("<height>k__BackingField");
    d.msaa = off("<msaaSamples>k__BackingField");
    d.volume = off("<volumeDepth>k__BackingField");
    d.mips = off("<mipCount>k__BackingField");
    d.gformat = off("_graphicsFormat");
    d.stencil = off("<stencilFormat>k__BackingField");
    d.depth = off("<depthStencilFormat>k__BackingField");
    if (d.depth < 0) d.depth_index = off("_depthBufferBits");
    d.dimension = off("<dimension>k__BackingField");
    d.shadow = off("<shadowSamplingMode>k__BackingField");
    d.vr = off("<vrUsage>k__BackingField");
    d.flags = off("_flags");
    d.memoryless = off("<memoryless>k__BackingField");
    d.ok = d.width >= 0 && d.height >= 0 && d.gformat >= 0 && (d.depth >= 0 || d.depth_index >= 0) && d.flags >= 0;
    if (!d.ok) RERROR("render", "RenderTextureDescriptor layout not found in the metadata");
    return d;
}

int32_t get_i32(const void* base, int off, int32_t def = 0) {
    if (off < 0) return def;
    int32_t v;
    std::memcpy(&v, static_cast<const char*>(base) + off, 4);
    return v;
}

void put_i32(void* base, int off, int32_t v) {
    if (off >= 0) std::memcpy(static_cast<char*>(base) + off, &v, 4);
}

RenderTextureDescriptor read_descriptor(const void* desc) {
    const DescLayout& l = desc_layout();
    RenderTextureDescriptor d;
    if (!l.ok) return d;
    d.width = get_i32(desc, l.width);
    d.height = get_i32(desc, l.height);
    d.msaa = get_i32(desc, l.msaa, 1);
    d.volume = get_i32(desc, l.volume, 1);
    d.mips = get_i32(desc, l.mips, 1);
    d.gformat = get_i32(desc, l.gformat);
    d.stencil = get_i32(desc, l.stencil);
    d.depth = get_i32(desc, l.depth);
    if (l.depth_index >= 0) {
        // Unity 2020 stores an index into depthFormatBits = {0, 16, 24}.
        const int index = get_i32(desc, l.depth_index);
        d.depth = fmt::depth_from_bits(index == 1 ? 16 : index == 2 ? 24 : 0);
    }
    d.dimension = get_i32(desc, l.dimension, 2);
    d.shadow = get_i32(desc, l.shadow, 2);
    d.vr = get_i32(desc, l.vr);
    d.flags = uint32_t(get_i32(desc, l.flags));
    d.memoryless = get_i32(desc, l.memoryless);
    return d;
}

void apply_descriptor(RenderTexture* rt, const RenderTextureDescriptor& d) { rt->apply_descriptor(d); }

void fill_descriptor(const RenderTexture* rt, void* desc) {
    const DescLayout& l = desc_layout();
    if (!l.ok) return;
    put_i32(desc, l.width, rt->width);
    put_i32(desc, l.height, rt->height);
    put_i32(desc, l.msaa, rt->msaa);
    put_i32(desc, l.volume, rt->volume_depth);
    put_i32(desc, l.mips, rt->mip_count);
    put_i32(desc, l.gformat, rt->color_format);
    put_i32(desc, l.stencil, rt->stencil_format);
    put_i32(desc, l.depth, rt->depth_format);
    if (l.depth_index >= 0) {
        const int bits = fmt::depth_bits(rt->depth_format);
        put_i32(desc, l.depth_index, bits == 0 ? 0 : bits <= 16 ? 1 : 2);
    }
    put_i32(desc, l.dimension, rt->dimension);
    put_i32(desc, l.shadow, rt->shadow_sampling);
    put_i32(desc, l.vr, rt->vr_usage);
    uint32_t flags = rt->creation_flags & ~7u;
    if (rt->use_mipmap) flags |= 1;
    if (rt->auto_generate_mips) flags |= 2;
    if (rt->srgb) flags |= 4;
    put_i32(desc, l.flags, int32_t(flags));
    put_i32(desc, l.memoryless, rt->memoryless);
}

}  // namespace

// --- Texture ----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Texture::GetDataWidth_Injected(System.IntPtr)", int32_t, texture_get_data_width, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->width : 0;
}

RADICAL_ICALL("UnityEngine.Texture::GetDataHeight_Injected(System.IntPtr)", int32_t, texture_get_data_height, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->height : 0;
}

// Texture.texelSize: one texel in UV units, (1 / width, 1 / height); zero for an empty texture. uGUI's RawImage
// scales its UVs by width * texelSize, so a zero here collapsed every RawImage onto one texel (Rubinite's Beast
// finisher showed its RenderTexture's background colour, not the silhouette drawn into it).
RADICAL_ICALL("UnityEngine.Texture::get_texelSize_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              texture_get_texel_size, (intptr_t self, Vector2* ret)) {
    if (!ret) return;
    const Texture* t = object_cast<Texture>(self);
    *ret = {t && t->width > 0 ? 1.0f / float(t->width) : 0.0f, t && t->height > 0 ? 1.0f / float(t->height) : 0.0f};
}

RADICAL_ICALL("UnityEngine.Texture::get_isReadable_Injected(System.IntPtr)", bool, texture_get_is_readable, (intptr_t self)) {
    auto* t = object_cast<Texture>(self);
    return t && t->is_readable();
}

RADICAL_ICALL("UnityEngine.Texture::set_filterMode_Injected(System.IntPtr,UnityEngine.FilterMode)", void,
              texture_set_filter_mode, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self); t && t->filter != mode) {
        t->filter = mode;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::set_wrapMode_Injected(System.IntPtr,UnityEngine.TextureWrapMode)", void,
              texture_set_wrap_mode, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self); t && (t->wrap_u != mode || t->wrap_v != mode || t->wrap_w != mode)) {
        t->wrap_u = t->wrap_v = t->wrap_w = mode;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::get_filterMode_Injected(System.IntPtr)", int32_t, texture_get_filter_mode,
              (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->filter : 1;
}

RADICAL_ICALL("UnityEngine.Texture::get_wrapMode_Injected(System.IntPtr)", int32_t, texture_get_wrap_mode, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->wrap_u : 0;
}

RADICAL_ICALL("UnityEngine.Texture::get_wrapModeU_Injected(System.IntPtr)", int32_t, texture_get_wrap_u, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->wrap_u : 0;
}

RADICAL_ICALL("UnityEngine.Texture::set_wrapModeU_Injected(System.IntPtr,UnityEngine.TextureWrapMode)", void,
              texture_set_wrap_u, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self); t && t->wrap_u != mode) {
        t->wrap_u = mode;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::get_wrapModeV_Injected(System.IntPtr)", int32_t, texture_get_wrap_v, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->wrap_v : 0;
}

RADICAL_ICALL("UnityEngine.Texture::set_wrapModeV_Injected(System.IntPtr,UnityEngine.TextureWrapMode)", void,
              texture_set_wrap_v, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self); t && t->wrap_v != mode) {
        t->wrap_v = mode;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::get_wrapModeW_Injected(System.IntPtr)", int32_t, texture_get_wrap_w, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->wrap_w : 0;
}

RADICAL_ICALL("UnityEngine.Texture::set_wrapModeW_Injected(System.IntPtr,UnityEngine.TextureWrapMode)", void,
              texture_set_wrap_w, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self); t && t->wrap_w != mode) {
        t->wrap_w = mode;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::get_anisoLevel_Injected(System.IntPtr)", int32_t, texture_get_aniso, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->aniso : 1;
}

RADICAL_ICALL("UnityEngine.Texture::set_anisoLevel_Injected(System.IntPtr,System.Int32)", void, texture_set_aniso,
              (intptr_t self, int32_t v)) {
    if (Texture* t = object_cast<Texture>(self); t && t->aniso != v) {
        t->aniso = v;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::get_mipmapCount_Injected(System.IntPtr)", int32_t, texture_get_mipmap_count,
              (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? std::max(1, t->mip_count) : 1;
}

RADICAL_ICALL("UnityEngine.Texture::set_mipMapBias(System.Single)", void, texture_set_mip_map_bias_direct,
              (Il2CppObject* self, float bias)) {
    if (Texture* t = object_cast<Texture>(managed::cached_ptr(self)); t && t->mip_bias != bias) {
        t->mip_bias = bias;
        bump_texture_state_generation_for(t);
    }
}

RADICAL_ICALL("UnityEngine.Texture::GetDimension()", int32_t, texture_get_dimension_direct, (Il2CppObject* self)) {
    Texture* t = object_cast<Texture>(managed::cached_ptr(self));
    return t ? t->texture_dimension() : 0;  // TextureDimension.None
}

RADICAL_DIRECT_CALL0("UnityEngine.Texture::GetDataWidth()", int32_t, texture_width_direct, texture_get_data_width)
RADICAL_DIRECT_CALL0("UnityEngine.Texture::GetDataHeight()", int32_t, texture_height_direct, texture_get_data_height)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_isReadable()", bool, texture_readable_direct, texture_get_is_readable)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_mipmapCount()", int32_t, texture_mips_direct, texture_get_mipmap_count)
RADICAL_DIRECT_VOID1("UnityEngine.Texture::get_texelSize_Injected(UnityEngine.Vector2&)", texture_texel_size_direct,
                     texture_get_texel_size, Vector2*)
RADICAL_DIRECT_SET("UnityEngine.Texture::set_filterMode(UnityEngine.FilterMode)", texture_set_filter_direct,
                   texture_set_filter_mode, int32_t)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_filterMode()", int32_t, texture_get_filter_direct, texture_get_filter_mode)
RADICAL_DIRECT_PROP("UnityEngine.Texture", anisoLevel, int32_t, "System.Int32", texture_get_aniso, texture_set_aniso)
RADICAL_DIRECT_SET("UnityEngine.Texture::set_wrapMode(UnityEngine.TextureWrapMode)", texture_set_wrap_direct,
                   texture_set_wrap_mode, int32_t)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_wrapMode()", int32_t, texture_get_wrap_direct, texture_get_wrap_mode)
RADICAL_DIRECT_SET("UnityEngine.Texture::set_wrapModeU(UnityEngine.TextureWrapMode)", texture_set_wrap_u_direct,
                   texture_set_wrap_u, int32_t)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_wrapModeU()", int32_t, texture_get_wrap_u_direct, texture_get_wrap_u)
RADICAL_DIRECT_SET("UnityEngine.Texture::set_wrapModeV(UnityEngine.TextureWrapMode)", texture_set_wrap_v_direct,
                   texture_set_wrap_v, int32_t)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_wrapModeV()", int32_t, texture_get_wrap_v_direct, texture_get_wrap_v)
RADICAL_DIRECT_SET("UnityEngine.Texture::set_wrapModeW(UnityEngine.TextureWrapMode)", texture_set_wrap_w_direct,
                   texture_set_wrap_w, int32_t)
RADICAL_DIRECT_GET("UnityEngine.Texture::get_wrapModeW()", int32_t, texture_get_wrap_w_direct, texture_get_wrap_w)

// --- Texture2D ----------------------------------------------------------------------------

static bool create_texture2d(Il2CppObject* mono, int32_t w, int32_t h, int32_t mip_count, int32_t format, int32_t flags) {
    auto* t = new Texture2D();
    managed::bind_wrapper(t, mono);
    t->graphics_format = format;
    t->texture_format = fmt::to_texture_format(format);
    bool mips = mip_count != 1 && (flags & 1);
    // New textures start grey-white in Unity (205, 205, 205, 205) unless asked not to fill.
    t->reinitialize(w, h, mips, (flags & 4) ? 0u : 0xcdcdcdcdu);
    if (mips && mip_count > 1) t->mip_count = mip_count;
    return true;
}

RADICAL_ICALL("UnityEngine.Texture2D::Internal_CreateEmptyImpl(UnityEngine.Texture2D)", bool,
              texture2d_create_empty, (Il2CppObject* mono)) {
    auto* t = new Texture2D();
    managed::bind_wrapper(t, mono);
    return true;
}

RADICAL_ICALL("UnityEngine.Texture2D::Internal_CreateImpl_Injected(UnityEngine.Texture2D,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.TextureColorSpace,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, texture2d_create,
              (Il2CppObject* mono, int32_t w, int32_t h, int32_t mip_count, int32_t format, int32_t color_space,
               int32_t flags, intptr_t native_tex, bool ignore_mip_limit, ManagedSpanWrapper* group)) {
    return create_texture2d(mono, w, h, mip_count, format, flags);
}

RADICAL_ICALL("UnityEngine.Texture2D::Internal_CreateImpl(UnityEngine.Texture2D,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)",
              bool, texture2d_create_direct,
              (Il2CppObject* self, int32_t w, int32_t h, int32_t mips, int32_t format, int32_t flags, intptr_t native_tex)) {
    return create_texture2d(self, w, h, mips, format, flags);
}

RADICAL_ICALL("UnityEngine.Texture2D::ApplyImpl_Injected(System.IntPtr,System.Boolean,System.Boolean)", void, texture2d_apply,
              (intptr_t self, bool update_mips, bool make_non_readable)) {
    if (auto* t = object_cast<Texture2D>(self)) t->apply(update_mips, make_non_readable);
}

RADICAL_ICALL("UnityEngine.Texture2D::ReinitializeImpl_Injected(System.IntPtr,System.Int32,System.Int32)", bool,
              texture2d_reinitialize, (intptr_t self, int32_t w, int32_t h)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable) return false;
    t->reinitialize(w, h, t->mip_count > 1, 0xcdcdcdcdu);
    return true;
}

RADICAL_ICALL("UnityEngine.Texture2D::ReinitializeWithTextureFormatImpl_Injected(System.IntPtr,System.Int32,System.Int32,UnityEngine.TextureFormat,System.Boolean)",
              bool, texture2d_reinitialize_format, (intptr_t self, int32_t w, int32_t h, int32_t format, bool mips)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable) return false;
    t->texture_format = format;
    t->graphics_format = fmt::from_texture_format(format, false);
    t->reinitialize(w, h, mips, 0xcdcdcdcdu);
    return true;
}

RADICAL_ICALL("UnityEngine.Texture2D::get_isReadable_Injected(System.IntPtr)", bool, texture2d_get_is_readable, (intptr_t self)) {
    auto* t = object_cast<Texture2D>(self);
    return t && t->is_readable();
}

// --- reading pixels --------------------------------------------------------------------------
// Unity's GetPixels, GetPixels32 and GetRawTextureData go to native code without a managed isReadable check; native
// code throws Texture.CreateNonReadableException's UnityException for a texture that isn't readable. GetPixel and
// GetPixelBilinear check in managed code first.

namespace {

[[noreturn]] void throw_not_readable(const Texture2D* t) {
    managed::raise("UnityEngine", "UnityException",
                   "Texture '" + t->name + "' is not readable, the texture memory can not be accessed from scripts. You "
                   "can make the texture readable in the Texture Import Settings.");
}

// The texels of mip 0 a script reads, or false (logged) for what this doesn't read: other mips, formats read_rgba8
// doesn't take, a region outside the texture.
bool read_for_script(Texture2D* t, int x, int y, int w, int h, int mip, const char* what, std::vector<uint8_t>& rgba) {
    if (!t->is_readable()) throw_not_readable(t);
    if (mip == 0 && t->read_rgba8(x, y, w, h, rgba)) return true;
    RWARN("texture", "%s: '%s' mip %d (%d,%d %dx%d) of format %d isn't read", what, t->name.c_str(), mip, x, y, w, h,
          int(t->pixel_format));
    return false;
}

// Unity's CPU pixel accessors (GetPixel, SetPixel, GetPixelBilinear) wrap only for Repeat (0) and clamp for
// Clamp (1), Mirror (2), and MirrorOnce (3).
int wrap_texel_coord(int i, int n, int wrap_mode) {
    if (n <= 1) return 0;
    if (wrap_mode == 0) {  // Repeat
        int m = i % n;
        return m < 0 ? m + n : m;
    }
    return std::clamp(i, 0, n - 1);
}

float wrap_uv_range(float u, int wrap_mode) {
    if (!std::isfinite(u)) return 0.0f;
    if (wrap_mode == 0) return u - std::floor(u);  // Repeat
    return std::clamp(u, 0.0f, 1.0f);              // Clamp / Mirror / MirrorOnce
}

Color lerp_color(const Color& a, const Color& b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

struct Color32 {
    uint8_t r, g, b, a;
};

}  // namespace

RADICAL_ICALL("UnityEngine.Texture2D::GetPixels_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,System.Int32)",
              Il2CppArray*, texture2d_get_pixels,
              (intptr_t self, int32_t x, int32_t y, int32_t w, int32_t h, int32_t mip)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t) return nullptr;
    if (!t->is_readable()) throw_not_readable(t);
    static Il2CppClass* color = managed::find_class("UnityEngine", "Color");
    if (mip == 0 && t->can_read_uncompressed_mip0(x, y, w, h)) {
        if (!color) return nullptr;
        Il2CppArray* arr = il2cpp::il2cpp_array_new(color, size_t(w) * size_t(h));
        if (!arr) return nullptr;
        t->read_colors_into(x, y, w, h, static_cast<Color*>(managed::array_data(arr)));
        return arr;
    }
    std::vector<uint8_t> rgba;
    if (!read_for_script(t, x, y, w, h, mip, "GetPixels", rgba)) return nullptr;
    if (!color) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(color, size_t(w) * size_t(h));
    auto* out = static_cast<Color*>(managed::array_data(arr));
    constexpr float kInv255 = 1.0f / 255.0f;
    for (size_t i = 0; i < rgba.size() / 4; i++)
        out[i] = {rgba[4 * i] * kInv255, rgba[4 * i + 1] * kInv255, rgba[4 * i + 2] * kInv255,
                  rgba[4 * i + 3] * kInv255};
    return arr;
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixels32_Injected(System.IntPtr,System.Int32)", Il2CppArray*,
              texture2d_get_pixels32, (intptr_t self, int32_t mip)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t) return nullptr;
    if (!t->is_readable()) throw_not_readable(t);
    static Il2CppClass* color32 = managed::find_class("UnityEngine", "Color32");
    if (mip == 0 && t->can_read_uncompressed_mip0(0, 0, t->width, t->height)) {
        if (!color32) return nullptr;
        Il2CppArray* arr = il2cpp::il2cpp_array_new(color32, size_t(t->width) * size_t(t->height));
        if (!arr) return nullptr;
        t->read_rgba8_into(0, 0, t->width, t->height, static_cast<uint8_t*>(managed::array_data(arr)));
        return arr;
    }
    std::vector<uint8_t> rgba;
    if (!read_for_script(t, 0, 0, t->width, t->height, mip, "GetPixels32", rgba)) return nullptr;
    if (!color32) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(color32, rgba.size() / 4);
    std::memcpy(managed::array_data(arr), rgba.data(), rgba.size());
    return arr;
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture2d_get_pixel, (intptr_t self, int32_t image, int32_t mip, int32_t x, int32_t y, Color* c)) {
    (void)image;
    auto* t = object_cast<Texture2D>(self);
    if (!c) return;
    *c = {0, 0, 0, 0};
    if (!t || t->width <= 0 || t->height <= 0) return;
    x = wrap_texel_coord(x, t->width, t->wrap_u);
    y = wrap_texel_coord(y, t->height, t->wrap_v);
    // Hot fast path: already-loaded readable RGBA8 mip 0 (zero C-heap allocations).
    if (mip == 0 && t->readable && (!t->source || t->source_loaded) && t->stored_width == 0 && t->pixels_level == 0 &&
        t->pixel_format == gfx::Format::RGBA8) {
        const size_t level0 = size_t(t->width) * size_t(t->height);
        if (t->pixels.size() >= level0 * 4) {
            const uint8_t* p = t->pixels.data() + (size_t(y) * size_t(t->width) + size_t(x)) * 4;
            *c = {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f};
            return;
        }
    }
    if (!t->is_readable()) throw_not_readable(t);
    if (mip == 0 && t->read_pixel_color(x, y, *c)) return;
    RWARN("texture", "GetPixel: '%s' mip %d (%d,%d 1x1) of format %d isn't read", t->name.c_str(), mip, x, y,
          int(t->pixel_format));
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixelBilinearImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Single,System.Single,UnityEngine.Color&)",
              void, texture2d_get_pixel_bilinear,
              (intptr_t self, int32_t image, int32_t mip, float u, float v, Color* c)) {
    (void)image;
    auto* t = object_cast<Texture2D>(self);
    if (!c) return;
    *c = {0, 0, 0, 0};
    if (!t || t->width <= 0 || t->height <= 0) return;
    if (!t->is_readable()) throw_not_readable(t);
    u = wrap_uv_range(u, t->wrap_u);
    v = wrap_uv_range(v, t->wrap_v);
    const int w = t->width, h = t->height;
    // Unity samples GetPixelBilinear at u * width, v * height (without a -0.5 texel-center bias).
    const float fx = u * float(w);
    const float fy = v * float(h);
    const float f0x = std::floor(fx);
    const float f0y = std::floor(fy);
    const int x0 = int(f0x), y0 = int(f0y);
    const float tx = fx - f0x, ty = fy - f0y;
    const int ix0 = wrap_texel_coord(x0, w, t->wrap_u);
    const int ix1 = wrap_texel_coord(x0 + 1, w, t->wrap_u);
    const int iy0 = wrap_texel_coord(y0, h, t->wrap_v);
    const int iy1 = wrap_texel_coord(y0 + 1, h, t->wrap_v);
    if (mip == 0 && t->can_read_uncompressed_mip0(0, 0, w, h)) {
        Color c00{}, c10{}, c01{}, c11{};
        t->read_pixel_color(ix0, iy0, c00);
        t->read_pixel_color(ix1, iy0, c10);
        t->read_pixel_color(ix0, iy1, c01);
        t->read_pixel_color(ix1, iy1, c11);
        *c = lerp_color(lerp_color(c00, c10, tx), lerp_color(c01, c11, tx), ty);
        return;
    }
    std::vector<uint8_t> rgba;
    if (!read_for_script(t, 0, 0, w, h, mip, "GetPixelBilinear", rgba)) return;
    auto sample = [&](int sx, int sy) -> Color {
        const uint8_t* p = rgba.data() + (size_t(sy) * size_t(w) + size_t(sx)) * 4;
        return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f};
    };
    *c = lerp_color(lerp_color(sample(ix0, iy0), sample(ix1, iy0), tx),
                    lerp_color(sample(ix0, iy1), sample(ix1, iy1), tx), ty);
}

namespace {

Il2CppClass* byte_class() {
    static Il2CppClass* k = managed::find_class("System", "Byte");
    return k ? k : managed::classes.object;
}

Il2CppArray* make_byte_array(const uint8_t* data, size_t size) {
    Il2CppClass* k = byte_class();
    if (!k) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, size);
    if (!arr) return nullptr;
    if (size > 0 && data) std::memcpy(managed::array_data(arr), data, size);
    return arr;
}

bool read_raw_texture_bytes(Texture2D* t, std::vector<uint8_t>& out) {
    if (!t || t->width <= 0 || t->height <= 0) return false;
    t->load_source();
    const size_t n_pixels = size_t(t->width) * size_t(t->height);
    if (t->pixels_level == 0 && !t->pixels.empty()) {
        const size_t mip0 = fmt::mip_size(t->texture_format, t->width, t->height);
        const bool direct_match =
            (t->texture_format == fmt::tex::RGBA32 && t->pixel_format == gfx::Format::RGBA8) ||
            (t->texture_format == fmt::tex::BGRA32 && t->pixel_format == gfx::Format::BGRA8) ||
            (t->texture_format == fmt::tex::R8 && t->pixel_format == gfx::Format::R8) ||
            (t->texture_format == fmt::tex::Alpha8 && t->pixel_format == gfx::Format::A8) ||
            (t->texture_format == fmt::tex::RG16 && t->pixel_format == gfx::Format::RG8) ||
            (t->texture_format == fmt::tex::RGBAHalf && t->pixel_format == gfx::Format::RGBA16F) ||
            (t->texture_format == fmt::tex::RGBAFloat && t->pixel_format == gfx::Format::RGBA32F);
        if (direct_match && mip0 > 0 && t->pixels.size() >= mip0) {
            out.assign(t->pixels.data(), t->pixels.data() + mip0);
            return true;
        }
    }
    std::vector<uint8_t> rgba;
    if (!t->read_rgba8(0, 0, t->width, t->height, rgba)) return false;
    switch (t->texture_format) {
        case fmt::tex::RGB24:
            out.resize(n_pixels * 3);
            for (size_t i = 0; i < n_pixels; ++i) {
                out[i * 3 + 0] = rgba[i * 4 + 0];
                out[i * 3 + 1] = rgba[i * 4 + 1];
                out[i * 3 + 2] = rgba[i * 4 + 2];
            }
            return true;
        case fmt::tex::ARGB32:
            out.resize(n_pixels * 4);
            for (size_t i = 0; i < n_pixels; ++i) {
                out[i * 4 + 0] = rgba[i * 4 + 3];
                out[i * 4 + 1] = rgba[i * 4 + 0];
                out[i * 4 + 2] = rgba[i * 4 + 1];
                out[i * 4 + 3] = rgba[i * 4 + 2];
            }
            return true;
        case fmt::tex::BGRA32:
            out.resize(n_pixels * 4);
            for (size_t i = 0; i < n_pixels; ++i) {
                out[i * 4 + 0] = rgba[i * 4 + 2];
                out[i * 4 + 1] = rgba[i * 4 + 1];
                out[i * 4 + 2] = rgba[i * 4 + 0];
                out[i * 4 + 3] = rgba[i * 4 + 3];
            }
            return true;
        case fmt::tex::Alpha8:
            out.resize(n_pixels);
            for (size_t i = 0; i < n_pixels; ++i) out[i] = rgba[i * 4 + 3];
            return true;
        case fmt::tex::R8:
            out.resize(n_pixels);
            for (size_t i = 0; i < n_pixels; ++i) out[i] = rgba[i * 4 + 0];
            return true;
        default:
            out = std::move(rgba);
            return true;
    }
}

void append_encoded_bytes(void* ctx, void* data, int size) {
    if (!ctx || !data || size <= 0) return;
    auto* out = static_cast<std::vector<uint8_t>*>(ctx);
    const auto* bytes = static_cast<const uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + size);
}

bool read_top_down_rgba8(Texture2D* t, std::vector<uint8_t>& flipped) {
    std::vector<uint8_t> rgba;
    if (!t->read_rgba8(0, 0, t->width, t->height, rgba)) return false;
    const size_t row = size_t(t->width) * 4;
    flipped.resize(rgba.size());
    for (int y = 0; y < t->height; ++y)
        std::memcpy(flipped.data() + size_t(y) * row, rgba.data() + size_t(t->height - 1 - y) * row, row);
    return true;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Texture2D::GetRawTextureData_Injected(System.IntPtr)", Il2CppArray*,
              texture2d_get_raw_texture_data, (intptr_t self)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t) return nullptr;
    if (!t->is_readable()) throw_not_readable(t);
    std::vector<uint8_t> raw;
    if (!read_raw_texture_bytes(t, raw)) {
        RWARN("texture", "GetRawTextureData: '%s' of format %d isn't read", t->name.c_str(), int(t->texture_format));
        return nullptr;
    }
    return make_byte_array(raw.data(), raw.size());
}

RADICAL_DIRECT_CALL0("UnityEngine.Texture2D::GetRawTextureData()", Il2CppArray*, texture2d_get_raw_texture_data_direct,
                     texture2d_get_raw_texture_data)

RADICAL_ICALL("UnityEngine.Texture2D::LoadRawTextureDataImplArray(System.Byte[])", bool,
              texture2d_load_raw_texture_data_array_direct, (Il2CppObject* self, Il2CppArray* data)) {
    auto* t = object_cast<Texture2D>(managed::cached_ptr(self));
    if (!t || !t->readable || !data || t->width <= 0 || t->height <= 0) return false;
    const size_t len = il2cpp::il2cpp_array_length(data);
    const auto* src = static_cast<const uint8_t*>(managed::array_data(data));
    const size_t need = fmt::mip_size(t->texture_format, t->width, t->height);
    if (!src || need == 0 || len < need) return false;
    gfx::Format out_fmt = gfx::Format::RGBA8;
    std::vector<uint8_t> decoded;
    if (!fmt::decode(t->texture_format, t->width, t->height, 1, src, len, out_fmt, decoded)) return false;
    if (t->pack_source >= 0) {
        texture_pack::stand_in_gone(t);
        t->pack_source = -1;
    }
    t->revoke_prewarm_eviction();
    t->clear_stored();
    t->pixel_format = out_fmt;
    t->pixels = std::move(decoded);
    t->pixels_level = 0;
    t->pixels_have_mips = false;
    t->dirty = true;
    bump_texture_state_generation();
    return true;
}

RADICAL_ICALL("UnityEngine.Texture2D::get_format_Injected(System.IntPtr)", int32_t, texture2d_get_format, (intptr_t self)) {
    auto* t = object_cast<Texture2D>(self);
    return t ? t->texture_format : 4;
}

RADICAL_ICALL("UnityEngine.Texture2D::get_whiteTexture_Injected()", intptr_t, texture2d_get_white, ()) {
    return managed::return_object(white_texture());
}

RADICAL_ICALL("UnityEngine.Texture2D::get_blackTexture_Injected()", intptr_t, texture2d_get_black, ()) {
    return managed::return_object(black_texture());
}

namespace {

// Return the writable mip-zero stride, keeping untouched texels on partial updates.
size_t prepare_pixels(Texture2D* t) {
    if (t->texture_format == fmt::tex::RGBAHalf) {
        t->load_source();
        t->revoke_prewarm_eviction();
        t->clear_stored();
        const size_t n = size_t(t->width) * t->height * 8;
        if (t->pixel_format != gfx::Format::RGBA16F || t->pixels_level) {
            t->pixels.clear();
            bump_texture_state_generation();
        }
        t->pixels.resize(n);
        t->pixel_format = gfx::Format::RGBA16F;
        t->pixels_level = 0;
    } else if (t->texture_format == fmt::tex::Alpha8 || t->texture_format == fmt::tex::R8) {
        t->load_source();
        t->revoke_prewarm_eviction();
        t->clear_stored();
        const gfx::Format want_fmt = t->texture_format == fmt::tex::Alpha8 ? gfx::Format::A8 : gfx::Format::R8;
        const size_t n = size_t(t->width) * t->height;
        if (t->pixel_format != want_fmt || t->pixels_level) {
            t->pixels.clear();
            bump_texture_state_generation();
        }
        t->pixels.resize(n);
        t->pixel_format = want_fmt;
        t->pixels_level = 0;
    } else {
        t->cpu_rgba8();
    }
    t->pixels_have_mips = false;
    t->dirty = true;
    if (t->pixel_format == gfx::Format::RGBA16F) return 8;
    if (t->pixel_format == gfx::Format::A8 || t->pixel_format == gfx::Format::R8) return 1;
    return 4;
}

uint8_t color_byte(float f) {
    if (std::isnan(f)) return 0;
    return uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
}

void write_colors(uint8_t* dst, gfx::Format format, bool opaque, size_t stride, const Color* src, size_t count) {
    if (stride == 8) {
        for (size_t i = 0; i < count; ++i) write_half_color(dst + i * 8, src[i]);
        return;
    }
    if (stride == 1) {
        const bool alpha = format == gfx::Format::A8;
        for (size_t i = 0; i < count; ++i) dst[i] = color_byte(alpha ? src[i].a : src[i].r);
        return;
    }
#if defined(__ARM_NEON) && defined(__ARMEL__)
    // ARMv7 VCVT truncates and maps NaN to zero. Keep the scalar multiply and
    // add rounding (non-fused on Cortex-A9), then narrow in RGBA order.
    static_assert(sizeof(Color) == 4 * sizeof(float));
    auto pack = [](const Color& c) {
        const auto v = vminq_f32(vmaxq_f32(vld1q_f32(&c.r), vdupq_n_f32(0)), vdupq_n_f32(1));
        const auto scaled = vmulq_f32(v, vdupq_n_f32(255.0f));
        return vmovn_u32(vcvtq_u32_f32(vaddq_f32(scaled, vdupq_n_f32(0.5f))));
    };
    const auto alpha = vreinterpretq_u8_u32(vdupq_n_u32(opaque ? 0xff000000u : 0));
    for (; count >= 4; count -= 4, src += 4, dst += 16) {
        const auto lo = vmovn_u16(vcombine_u16(pack(src[0]), pack(src[1])));
        const auto hi = vmovn_u16(vcombine_u16(pack(src[2]), pack(src[3])));
        vst1q_u8(dst, vorrq_u8(vcombine_u8(lo, hi), alpha));
    }
#endif
    for (size_t i = 0; i < count; ++i) {
        dst[4 * i] = color_byte(src[i].r);
        dst[4 * i + 1] = color_byte(src[i].g);
        dst[4 * i + 2] = color_byte(src[i].b);
        dst[4 * i + 3] = opaque ? 255 : color_byte(src[i].a);
    }
}

void write_colors(uint8_t* dst, const Texture2D* t, size_t stride, const Color* src, size_t count) {
    write_colors(dst, t->pixel_format, t->texture_format == fmt::tex::RGB24, stride, src, count);
}

void write_rgba8_pixel(uint8_t* dst, const Texture2D* t, size_t stride, const uint8_t* src) {
    if (stride == 8) {
        expand_half_colors(dst, src, 1);
    } else if (stride == 1) {
        dst[0] = (t->pixel_format == gfx::Format::A8) ? src[3] : src[0];
    } else {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = (t->texture_format == fmt::tex::RGB24) ? 255 : src[3];
    }
}

}  // namespace

RADICAL_ICALL("UnityEngine.Texture2D::SetAllPixels32_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, texture2d_set_all_pixels32, (intptr_t self, ManagedSpanWrapper* colors, int32_t miplevel)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || miplevel != 0 || !colors || !colors->begin || colors->length <= 0) return;
    if (t->width <= 0 || t->height <= 0) return;
    const size_t n_px = std::min(size_t(t->width) * size_t(t->height), size_t(colors->length));
    const size_t stride = prepare_pixels(t);
    const auto* src = static_cast<const uint8_t*>(colors->begin);
    if (stride == 8) {
        expand_half_colors(t->pixels.data(), src, n_px);
    } else if (stride == 4 && t->texture_format != fmt::tex::RGB24) {
        std::memcpy(t->pixels.data(), src, n_px * 4);
    } else {
        for (size_t i = 0; i < n_px; ++i) write_rgba8_pixel(t->pixels.data() + i * stride, t, stride, src + i * 4);
    }
}

RADICAL_ICALL("UnityEngine.Texture2D::SetBlockOfPixels32_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, texture2d_set_block_pixels32,
              (intptr_t self, int32_t x, int32_t y, int32_t w, int32_t h, ManagedSpanWrapper* colors, int32_t miplevel)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || miplevel != 0 || !colors || !colors->begin || w <= 0 || h <= 0) return;
    const size_t stride = prepare_pixels(t);
    const auto* src = static_cast<const uint8_t*>(colors->begin);
    for (int32_t row = 0; row < h; row++) {
        int32_t dy = y + row;
        if (dy < 0 || dy >= t->height) continue;
        for (int32_t col = 0; col < w; col++) {
            int32_t dx = x + col;
            if (dx < 0 || dx >= t->width) continue;
            size_t si = size_t(row) * size_t(w) + size_t(col);
            if (si >= size_t(colors->length)) break;
            auto* dst = t->pixels.data() + (size_t(dy) * t->width + dx) * stride;
            write_rgba8_pixel(dst, t, stride, src + si * 4);
        }
    }
}

RADICAL_ICALL("UnityEngine.Texture2D::SetPixelsImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Int32)",
              void, texture2d_set_pixels,
              (intptr_t self, int32_t x, int32_t y, int32_t w, int32_t h, ManagedSpanWrapper* colors, int32_t miplevel,
               int32_t unused)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || miplevel != 0 || !colors || !colors->begin || w <= 0 || h <= 0) return;
    const size_t stride = prepare_pixels(t);
    const auto* src = static_cast<const Color*>(colors->begin);
    // Clip once in destination coordinates. The source still has the original
    // row pitch, even if the left edge is clipped or the final row is short.
    const int left = std::max(0, x), bottom = std::max(0, y);
    const int right = int(std::min<int64_t>(t->width, int64_t(x) + w));
    const int top = int(std::min<int64_t>(t->height, int64_t(y) + h));
    if (left >= right || bottom >= top) return;
    int64_t si = int64_t(bottom - y) * w + (left - x);
    for (int dy = bottom; dy < top && si < colors->length; ++dy, si += w) {
        const size_t count = std::min(size_t(right - left), size_t(colors->length - si));
        auto* dst = t->pixels.data() + (size_t(dy) * t->width + left) * stride;
        write_colors(dst, t, stride, src + si, count);
    }
}

RADICAL_ICALL("UnityEngine.Texture2D::SetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture2d_set_pixel, (intptr_t self, int32_t image, int32_t mip, int32_t x, int32_t y, const Color* c)) {
    (void)image;
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || mip != 0 || !c || t->width <= 0 || t->height <= 0) return;
    x = wrap_texel_coord(x, t->width, t->wrap_u);
    y = wrap_texel_coord(y, t->height, t->wrap_v);
    const size_t stride = prepare_pixels(t);
    write_colors(t->pixels.data() + (size_t(y) * t->width + x) * stride, t, stride, c, 1);
}

RADICAL_DIRECT_GET("UnityEngine.Texture2D::get_isReadable()", bool, texture2d_readable_direct, texture2d_get_is_readable)
RADICAL_DIRECT_GET("UnityEngine.Texture2D::get_format()", int32_t, texture2d_format_direct, texture2d_get_format)

RADICAL_ICALL("UnityEngine.Texture2D::get_whiteTexture()", Il2CppObject*, texture2d_white_direct, ()) {
    return managed::wrapper_of(white_texture());
}

RADICAL_ICALL("UnityEngine.Texture2D::get_blackTexture()", Il2CppObject*, texture2d_black_direct, ()) {
    return managed::wrapper_of(black_texture());
}

RADICAL_DIRECT_VOID2("UnityEngine.Texture2D::ApplyImpl(System.Boolean,System.Boolean)", texture2d_apply_direct,
                     texture2d_apply, bool, bool)

RADICAL_ICALL("UnityEngine.Texture2D::SetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture2d_set_pixel_direct, (Il2CppObject* self, int mip, int x, int y, const Color* c)) {
    texture2d_set_pixel(managed::cached_ptr(self), 0, mip, x, y, c);
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture2d_get_pixel_direct, (Il2CppObject* self, int mip, int x, int y, Color* c)) {
    texture2d_get_pixel(managed::cached_ptr(self), 0, mip, x, y, c);
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixelBilinearImpl_Injected(System.Int32,System.Single,System.Single,UnityEngine.Color&)",
              void, texture2d_get_pixel_bilinear_direct, (Il2CppObject* self, int mip, float u, float v, Color* c)) {
    texture2d_get_pixel_bilinear(managed::cached_ptr(self), 0, mip, u, v, c);
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixels(System.Int32,System.Int32,System.Int32,System.Int32,System.Int32)",
              Il2CppArray*, texture2d_get_pixels_direct, (Il2CppObject* self, int x, int y, int w, int h, int mip)) {
    return texture2d_get_pixels(managed::cached_ptr(self), x, y, w, h, mip);
}

RADICAL_DIRECT_CALL1("UnityEngine.Texture2D::GetPixels32(System.Int32)", Il2CppArray*, texture2d_get_pixels32_direct,
                     texture2d_get_pixels32, int)

static ManagedSpanWrapper pixel_span(Il2CppArray* colors) {
    return {managed::array_data(colors), colors ? int32_t(il2cpp::il2cpp_array_length(colors)) : 0};
}

RADICAL_ICALL("UnityEngine.Texture2D::SetPixelsImpl(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color[],System.Int32,System.Int32)",
              void, texture2d_set_pixels_direct,
              (Il2CppObject* self, int32_t x, int32_t y, int32_t w, int32_t h, Il2CppArray* colors, int32_t mip, int32_t image)) {
    auto span = pixel_span(colors);
    texture2d_set_pixels(managed::cached_ptr(self), x, y, w, h, &span, mip, image);
}

RADICAL_ICALL("UnityEngine.Texture2D::SetAllPixels32(UnityEngine.Color32[],System.Int32)", void, texture2d_set_all_direct,
              (Il2CppObject* self, Il2CppArray* colors, int32_t mip)) {
    auto span = pixel_span(colors);
    texture2d_set_all_pixels32(managed::cached_ptr(self), &span, mip);
}

RADICAL_ICALL("UnityEngine.Texture2D::SetBlockOfPixels32(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color32[],System.Int32)",
              void, texture2d_set_block_direct,
              (Il2CppObject* self, int32_t x, int32_t y, int32_t w, int32_t h, Il2CppArray* colors, int32_t mip)) {
    auto span = pixel_span(colors);
    texture2d_set_block_pixels32(managed::cached_ptr(self), x, y, w, h, &span, mip);
}

// --- render targets into textures, and the pixel data a script writes ---------------------------

namespace {

// Makes the texture's CPU copy its logical-size RGBA8 pixels, keeping what it held (unlike cpu_rgba8, which is for a
// write over all of them): for ReadPixels into part of it, and for a pointer to its pixels.
bool keep_cpu_rgba8(Texture2D* t) {
    const size_t want = size_t(t->width) * size_t(t->height) * 4;
    if (!t->stored_width && t->pixels.size() == want && t->pixel_format == gfx::Format::RGBA8 && t->pixels_level == 0)
        return true;
    std::vector<uint8_t> rgba;
    const bool kept = t->read_rgba8(0, 0, t->width, t->height, rgba);
    t->cpu_rgba8();
    if (kept) t->pixels = std::move(rgba);
    t->pixels_have_mips = false;
    return kept;
}

// The raw pixel APIs currently expose only the RGBA32 layout.
bool rgba32_pixels(Texture2D* t) {
    if (!t->is_readable() || t->texture_format != fmt::tex::RGBA32) return false;
    keep_cpu_rgba8(t);
    return !t->pixels.empty();
}

}  // namespace

// Texture2D.ReadPixels: a rectangle of RenderTexture.active (the screen when none) into the CPU pixels at
// (destX, destY), rows bottom first; Apply uploads them. As Unity, only the part inside both the source and the
// texture is read, with an error for a rectangle that isn't.
RADICAL_ICALL("UnityEngine.Texture2D::ReadPixelsImpl_Injected(System.IntPtr,UnityEngine.Rect&,System.Int32,System.Int32,System.Boolean)",
              void, texture2d_read_pixels,
              (intptr_t self, const Rect* source, int32_t dest_x, int32_t dest_y, bool recalculate_mips)) {
    (void)recalculate_mips;  // run-time pixels keep mip 0; Apply makes the mips
    auto* t = object_cast<Texture2D>(self);
    if (!t || !source) return;
    if (!t->is_readable()) throw_not_readable(t);
    RenderTexture* from = active_target();
    int sw = 0, sh = 0;
    if (from) {
        sw = from->width;
        sh = from->height;
    } else if (gfx::Device* dev = device()) {
        dev->backbuffer_size(sw, sh);
    }
    int x = int(std::lround(source->x)), y = int(std::lround(source->y));
    int w = int(std::lround(source->width)), h = int(std::lround(source->height));
    // Clip to the source, then to the texture at the destination.
    int x0 = std::max({x, 0, x - dest_x}), y0 = std::max({y, 0, y - dest_y});
    int x1 = std::min({x + w, sw, x - dest_x + t->width}), y1 = std::min({y + h, sh, y - dest_y + t->height});
    if (x0 != x || y0 != y || x1 != x + w || y1 != y + h)
        RERROR("texture", "ReadPixels: reading pixels out of bounds of the current active render texture or texture '%s'",
               t->name.c_str());
    if (x1 <= x0 || y1 <= y0) return;
    std::vector<uint8_t> rgba;
    if (!read_back(from, x0, y0, x1 - x0, y1 - y0, rgba)) {
        RWARN("texture", "ReadPixels: '%s' couldn't read back %dx%d of %s", t->name.c_str(), x1 - x0, y1 - y0,
              from ? from->name.c_str() : "the screen");
        return;
    }
    if (t->texture_format == fmt::tex::RGBAHalf) {
        const size_t stride = prepare_pixels(t);
        for (int r = 0; r < y1 - y0; ++r) {
            const size_t at = size_t(dest_y + (y0 - y) + r) * t->width + size_t(dest_x + (x0 - x));
            expand_half_colors(t->pixels.data() + at * stride, rgba.data() + size_t(r) * (x1 - x0) * 4, x1 - x0);
        }
        return;
    }
    keep_cpu_rgba8(t);
    t->revoke_prewarm_eviction();
    const size_t row = size_t(x1 - x0) * 4;
    for (int r = 0; r < y1 - y0; r++) {
        const size_t at = (size_t(dest_y + (y0 - y) + r) * size_t(t->width) + size_t(dest_x + (x0 - x))) * 4;
        std::memcpy(&t->pixels[at], &rgba[size_t(r) * row], row);
    }
    t->dirty = true;
}

RADICAL_DIRECT_VOID4("UnityEngine.Texture2D::ReadPixelsImpl_Injected(UnityEngine.Rect&,System.Int32,System.Int32,System.Boolean)",
                     texture2d_read_pixels_direct, texture2d_read_pixels, const Rect*, int32_t, int32_t, bool)

// GetPixelData / GetRawTextureData<T>: a pointer to the texture's data, which the script may write before Apply.
RADICAL_ICALL("UnityEngine.Texture2D::GetWritableImageData_Injected(System.IntPtr,System.Int32)", intptr_t,
              texture2d_get_writable_image_data, (intptr_t self, int32_t frame)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || frame != 0 || !rgba32_pixels(t)) {
        if (t) {
            RWARN_ONCE("texture", "GetPixelData: texture '%s' of format %d has no CPU data laid out as its format",
                       t->name.c_str(), int(t->texture_format));
        }
        return 0;
    }
    t->revoke_prewarm_eviction();
    t->dirty = true;  // written through the pointer
    return reinterpret_cast<intptr_t>(t->pixels.data());
}

RADICAL_ICALL("UnityEngine.Texture2D::GetImageDataSize_Injected(System.IntPtr)", uint64_t, texture2d_get_image_data_size,
              (intptr_t self)) {
    auto* t = object_cast<Texture2D>(self);
    return t && rgba32_pixels(t) ? uint64_t(t->pixels.size()) : 0;
}

// The bytes and offset of a mip in that data: mip 0 (run-time pixels keep no other).
RADICAL_ICALL("UnityEngine.Texture::GetPixelDataSize_Injected(System.IntPtr,System.Int32,System.Int32)", uint64_t,
              texture_get_pixel_data_size, (intptr_t self, int32_t mip, int32_t element)) {
    auto* t = object_cast<Texture2D>(self);
    return t && mip == 0 && element == 0 && rgba32_pixels(t) ? uint64_t(t->pixels.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Texture::GetPixelDataOffset_Injected(System.IntPtr,System.Int32,System.Int32)", uint64_t,
              texture_get_pixel_data_offset, (intptr_t self, int32_t mip, int32_t element)) {
    (void)self, (void)mip, (void)element;
    return 0;
}

RADICAL_ICALL("UnityEngine.ImageConversion::LoadImage_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean)",
              bool, image_conversion_load_image, (intptr_t tex, ManagedSpanWrapper* data, bool mark_non_readable)) {
    auto* t = object_cast<Texture2D>(tex);
    if (!t || !data || !data->begin || data->length <= 0) return false;
    // A texture pack's source: the texture becomes its stand-in and nothing is decoded (render/texture_pack.h).
    if (texture_pack::adopt(t, static_cast<const uint8_t*>(data->begin), size_t(data->length), mark_non_readable)) return true;
    bool ok = t->load_image(static_cast<const uint8_t*>(data->begin), size_t(data->length), mark_non_readable);
    if (!ok) RWARN("texture", "LoadImage: %d bytes did not decode as PNG or JPEG", data->length);
    return ok;
}

RADICAL_ICALL("UnityEngine.ImageConversion::LoadImage(UnityEngine.Texture2D,System.Byte[],System.Boolean)", bool,
              image_conversion_load_image_direct, (Il2CppObject* tex, Il2CppArray* data, bool mark_non_readable)) {
    auto span = pixel_span(data);
    return image_conversion_load_image(managed::cached_ptr(tex), &span, mark_non_readable);
}

RADICAL_ICALL("UnityEngine.ImageConversion::EncodeToPNG(UnityEngine.Texture2D)", Il2CppArray*,
              image_conversion_encode_png_direct, (Il2CppObject* tex)) {
    auto* t = object_cast<Texture2D>(managed::cached_ptr(tex));
    if (!t || t->width <= 0 || t->height <= 0) return nullptr;
    if (!t->is_readable()) throw_not_readable(t);
    std::vector<uint8_t> flipped;
    if (!read_top_down_rgba8(t, flipped)) return nullptr;
    std::vector<uint8_t> png;
    if (!image::encode_png(flipped.data(), t->width, t->height, png)) return nullptr;
    return make_byte_array(png.data(), png.size());
}

RADICAL_ICALL("UnityEngine.ImageConversion::EncodeToJPG(UnityEngine.Texture2D,System.Int32)", Il2CppArray*,
              image_conversion_encode_jpg_direct, (Il2CppObject* tex, int32_t quality)) {
    auto* t = object_cast<Texture2D>(managed::cached_ptr(tex));
    if (!t || t->width <= 0 || t->height <= 0) return nullptr;
    if (!t->is_readable()) throw_not_readable(t);
    std::vector<uint8_t> flipped;
    if (!read_top_down_rgba8(t, flipped)) return nullptr;
    std::vector<uint8_t> jpg;
    const int q = std::clamp(int(quality), 1, 100);
    if (!stbi_write_jpg_to_func(append_encoded_bytes, &jpg, t->width, t->height, 4, flipped.data(), q)) return nullptr;
    return make_byte_array(jpg.data(), jpg.size());
}

// --- RenderTexture ---------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RenderTexture::Internal_Create(UnityEngine.RenderTexture)", void, render_texture_create_object,
              (Il2CppObject* self)) {
    auto* rt = new RenderTexture();
    managed::bind_wrapper(rt, self);
}

RADICAL_ICALL("UnityEngine.RenderTexture::Create_Injected(System.IntPtr)", bool, render_texture_create, (intptr_t self)) {
    auto* rt = object_cast<RenderTexture>(self);
    return rt && rt->create();
}

// RenderTexture.IsCreated / Release. Rubinite's color grading and grain replacements rebuild their lookup texture
// whenever IsCreated is false: with the stub's false, every frame.
RADICAL_ICALL("UnityEngine.RenderTexture::IsCreated_Injected(System.IntPtr)", bool, render_texture_is_created,
              (intptr_t self)) {
    auto* rt = object_cast<RenderTexture>(self);
    return rt && (rt->is_created() || is_deferred_blit_dst(rt));
}

RADICAL_ICALL("UnityEngine.RenderTexture::Release_Injected(System.IntPtr)", void, render_texture_release,
              (intptr_t self)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        on_render_texture_releasing(rt);
        rt->buffer_token = 0;
        if (rt->created()) {
            rt->released = true;
            mark_render_texture_released();
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::get_width_Injected(System.IntPtr)", int32_t, render_texture_get_width, (intptr_t self)) {
    auto* rt = object_cast<RenderTexture>(self);
    return rt ? rt->width : 0;
}

RADICAL_ICALL("UnityEngine.RenderTexture::get_height_Injected(System.IntPtr)", int32_t, render_texture_get_height,
              (intptr_t self)) {
    auto* rt = object_cast<RenderTexture>(self);
    return rt ? rt->height : 0;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_width_Injected(System.IntPtr,System.Int32)", void, render_texture_set_width,
              (intptr_t self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->width != v) {
            flush_deferred_blit_for(rt);
            rt->width = v;
            bump_render_texture_state_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_height_Injected(System.IntPtr,System.Int32)", void, render_texture_set_height,
              (intptr_t self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->height != v) {
            flush_deferred_blit_for(rt);
            rt->height = v;
            bump_render_texture_state_generation();
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_depthStencilFormat_Injected(System.IntPtr,UnityEngine.Experimental.Rendering.GraphicsFormat)",
              void, render_texture_set_depth_format, (intptr_t self, int32_t f)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->depth_format != f) {
            flush_deferred_blit_for(rt);
            rt->depth_format = f;
        }
    }
}

// RenderTexture.graphicsFormat (and through it .format): the target's colour format, pooled temporaries and camera
// targets alike. Unanswered, it read as None, which RenderTexture.format turns into Depth or Shadowmap.
RADICAL_ICALL("UnityEngine.RenderTexture::GetColorFormat_Injected(System.IntPtr,System.Boolean)", int32_t,
              render_texture_get_color_format, (intptr_t self, bool suppress_warnings)) {
    auto* rt = object_cast<RenderTexture>(self);
    return rt ? rt->color_format : 0;
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetColorFormat_Injected(System.IntPtr,UnityEngine.Experimental.Rendering.GraphicsFormat)",
              void, render_texture_set_color_format, (intptr_t self, int32_t f)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->color_format != f || rt->graphics_format != f) {
            flush_deferred_blit_for(rt);
            rt->color_format = f;
            rt->graphics_format = f;
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetMipMapCount_Injected(System.IntPtr,System.Int32)", void,
              render_texture_set_mip_count, (intptr_t self, int32_t n)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->mip_count != n) {
            flush_deferred_blit_for(rt);
            rt->mip_count = n;
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_useMipMap_Injected(System.IntPtr,System.Boolean)", void,
              render_texture_set_use_mipmap, (intptr_t self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->use_mipmap != v) {
            flush_deferred_blit_for(rt);
            rt->use_mipmap = v;
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetSRGBReadWrite_Injected(System.IntPtr,System.Boolean)", void,
              render_texture_set_srgb, (intptr_t self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) {
        if (rt->srgb != v) {
            flush_deferred_blit_for(rt);
            rt->srgb = v;
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetShadowSamplingMode_Injected(System.IntPtr,UnityEngine.Rendering.ShadowSamplingMode)",
              void, render_texture_set_shadow_mode, (intptr_t self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) rt->shadow_sampling = v;
}

RADICAL_ICALL("UnityEngine.RenderTexture::GetActive_Injected()", intptr_t, render_texture_get_active, ()) {
    return managed::return_object(active_target());
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetActive_Injected(System.IntPtr)", void, render_texture_set_active, (intptr_t rt)) {
    set_active_target(object_cast<RenderTexture>(rt));
}

RADICAL_ICALL("UnityEngine.RenderTexture::GetDescriptor_Injected(System.IntPtr,UnityEngine.RenderTextureDescriptor&)", void,
              render_texture_get_descriptor, (intptr_t self, void* ret)) {
    if (auto* rt = object_cast<RenderTexture>(self)) fill_descriptor(rt, ret);
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetRenderTextureDescriptor_Injected(System.IntPtr,UnityEngine.RenderTextureDescriptor&)",
              void, render_texture_set_descriptor, (intptr_t self, const void* desc)) {
    if (auto* rt = object_cast<RenderTexture>(self)) apply_descriptor(rt, read_descriptor(desc));
}

RADICAL_ICALL("UnityEngine.RenderTexture::GetTemporary_Internal_Injected(UnityEngine.RenderTextureDescriptor&)", intptr_t,
              render_texture_get_temporary, (const void* desc)) {
    RenderTextureDescriptor d = read_descriptor(desc);
    RenderTexture* rt = get_temporary(d.width, d.height, d.gformat, d.depth, d.msaa, d.mips, d.flags, d.dimension, d.volume);
    apply_descriptor(rt, d);
    // The signature used for lookup omits the return type. Unity 2020 returns the wrapper
    // directly here, while Unity 6 unmarshals an IntPtr handle.
    static const bool direct = [] {
        auto* k = managed::find_class("UnityEngine", "RenderTexture");
        auto* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, "GetTemporary_Internal_Injected", 1) : nullptr;
        return m && il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_method_get_return_type(m)) == IL2CPP_TYPE_CLASS;
    }();
    if (direct) return reinterpret_cast<intptr_t>(managed::wrapper_of(rt));
    return managed::return_object(rt);
}

RADICAL_ICALL("UnityEngine.RenderTexture::ReleaseTemporary_Injected(System.IntPtr)", void, render_texture_release_temporary,
              (intptr_t rt)) {
    release_temporary(object_cast<RenderTexture>(rt));
}

RADICAL_DIRECT_CALL0("UnityEngine.RenderTexture::Create()", bool, render_texture_create_direct, render_texture_create)
RADICAL_DIRECT_CALL0("UnityEngine.RenderTexture::IsCreated()", bool, render_texture_created_direct,
                     render_texture_is_created)
RADICAL_DIRECT_VOID0("UnityEngine.RenderTexture::Release()", render_texture_release_direct, render_texture_release)
RADICAL_DIRECT_GET("UnityEngine.RenderTexture::get_width()", int32_t, render_texture_width_direct,
                   render_texture_get_width)
RADICAL_DIRECT_GET("UnityEngine.RenderTexture::get_height()", int32_t, render_texture_height_direct,
                   render_texture_get_height)
RADICAL_DIRECT_SET("UnityEngine.RenderTexture::set_width(System.Int32)", render_texture_set_width_direct,
                   render_texture_set_width, int32_t)
RADICAL_DIRECT_SET("UnityEngine.RenderTexture::set_height(System.Int32)", render_texture_set_height_direct,
                   render_texture_set_height, int32_t)

RADICAL_ICALL("UnityEngine.RenderTexture::get_depth_Injected(System.IntPtr)", int32_t, render_texture_get_depth,
              (intptr_t self)) {
    auto* rt = object_cast<RenderTexture>(self);
    return rt ? fmt::depth_bits(rt->depth_format) : 0;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_depth_Injected(System.IntPtr,System.Int32)", void,
              render_texture_set_depth, (intptr_t self, int32_t bits)) {
    render_texture_set_depth_format(self, fmt::depth_from_bits(std::min(bits, 24)));
}

RADICAL_DIRECT_GET("UnityEngine.RenderTexture::get_depth()", int32_t, render_texture_depth_direct,
                   render_texture_get_depth)

RADICAL_DIRECT_SET("UnityEngine.RenderTexture::set_depth(System.Int32)", render_texture_set_depth_direct,
                   render_texture_set_depth, int32_t)

RADICAL_ICALL("UnityEngine.RenderTexture::get_graphicsFormat()", int32_t, render_texture_format_direct, (Il2CppObject* self)) {
    return render_texture_get_color_format(managed::cached_ptr(self), false);
}

RADICAL_DIRECT_SET("UnityEngine.RenderTexture::set_graphicsFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)",
                   render_texture_set_format_direct, render_texture_set_color_format, int32_t)
RADICAL_DIRECT_VOID1("UnityEngine.RenderTexture::SetSRGBReadWrite(System.Boolean)", render_texture_set_srgb_direct,
                     render_texture_set_srgb, bool)

RADICAL_ICALL("UnityEngine.RenderTexture::get_sRGB()", bool, render_texture_srgb_direct, (Il2CppObject* self)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    return rt && rt->srgb;
}

RADICAL_DIRECT_VOID1("UnityEngine.RenderTexture::GetDescriptor_Injected(UnityEngine.RenderTextureDescriptor&)",
                     render_texture_descriptor_direct, render_texture_get_descriptor, void*)
RADICAL_DIRECT_VOID1(
    "UnityEngine.RenderTexture::SetRenderTextureDescriptor_Injected(UnityEngine.RenderTextureDescriptor&)",
    render_texture_set_descriptor_direct, render_texture_set_descriptor, const void*)
RADICAL_DIRECT_VOID0("UnityEngine.RenderTexture::ReleaseTemporary(UnityEngine.RenderTexture)",
                     render_texture_release_temporary_direct, render_texture_release_temporary)

RADICAL_ICALL("UnityEngine.RenderTexture::GetActive()", Il2CppObject*, render_texture_active_direct, ()) {
    return managed::wrapper_of(active_target());
}

RADICAL_DIRECT_VOID0("UnityEngine.RenderTexture::SetActive(UnityEngine.RenderTexture)",
                     render_texture_set_active_direct, render_texture_set_active)

namespace {
// UnityEngine.RenderTextureCreationFlags bit masks stored in RenderTexture::creation_flags.
constexpr uint32_t kRtFlagEnableRandomWrite = 1u << 4;
constexpr uint32_t kRtFlagDynamicScale = 1u << 10;
constexpr uint32_t kRtFlagBindMS = 1u << 11;
}  // namespace

RADICAL_DIRECT_SET("UnityEngine.RenderTexture::set_useMipMap(System.Boolean)", render_texture_set_use_mipmap_direct,
                   render_texture_set_use_mipmap, bool)

RADICAL_ICALL("UnityEngine.RenderTexture::get_useMipMap()", bool, render_texture_get_use_mipmap_direct,
              (Il2CppObject* self)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    return rt && rt->use_mipmap;
}

RADICAL_ICALL("UnityEngine.RenderTexture::get_antiAliasing()", int32_t, render_texture_get_aa_direct,
              (Il2CppObject* self)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    return rt ? rt->msaa : 1;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_antiAliasing(System.Int32)", void, render_texture_set_aa_direct,
              (Il2CppObject* self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self))) {
        const int next = std::max(1, int(v));
        if (rt->msaa != next) {
            flush_deferred_blit_for(rt);
            rt->msaa = next;
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_autoGenerateMips(System.Boolean)", void,
              render_texture_set_auto_gen_mips_direct, (Il2CppObject* self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self)); rt && rt->auto_generate_mips != v) {
        flush_deferred_blit_for(rt);
        rt->auto_generate_mips = v;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_enableRandomWrite(System.Boolean)", void,
              render_texture_set_enable_random_write_direct, (Il2CppObject* self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self))) {
        if (v) rt->creation_flags |= kRtFlagEnableRandomWrite;
        else rt->creation_flags &= ~kRtFlagEnableRandomWrite;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::get_volumeDepth()", int32_t, render_texture_get_volume_depth_direct,
              (Il2CppObject* self)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    return rt ? rt->volume_depth : 1;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_volumeDepth(System.Int32)", void, render_texture_set_volume_depth_direct,
              (Il2CppObject* self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self))) {
        const int next = std::max(1, int(v));
        if (rt->volume_depth != next) {
            flush_deferred_blit_for(rt);
            rt->volume_depth = next;
        }
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::get_useDynamicScale()", bool, render_texture_get_use_dynamic_scale_direct,
              (Il2CppObject* self)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    return rt && (rt->creation_flags & kRtFlagDynamicScale) != 0;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_useDynamicScale(System.Boolean)", void,
              render_texture_set_use_dynamic_scale_direct, (Il2CppObject* self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self))) {
        if (v) rt->creation_flags |= kRtFlagDynamicScale;
        else rt->creation_flags &= ~kRtFlagDynamicScale;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_bindTextureMS(System.Boolean)", void,
              render_texture_set_bind_texture_ms_direct, (Il2CppObject* self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self))) {
        if (v) rt->creation_flags |= kRtFlagBindMS;
        else rt->creation_flags &= ~kRtFlagBindMS;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_memorylessMode(UnityEngine.RenderTextureMemoryless)", void,
              render_texture_set_memoryless_direct, (Il2CppObject* self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self))) rt->memoryless = v;
}

RADICAL_ICALL("UnityEngine.RenderTexture::get_dimension()", int32_t, render_texture_get_dimension_direct,
              (Il2CppObject* self)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    return rt ? rt->dimension : 2;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_dimension(UnityEngine.Rendering.TextureDimension)", void,
              render_texture_set_dimension_direct, (Il2CppObject* self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self)); rt && rt->dimension != v) {
        flush_deferred_blit_for(rt);
        rt->dimension = v;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_stencilFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)", void,
              render_texture_set_stencil_format_direct, (Il2CppObject* self, int32_t f)) {
    if (auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self)); rt && rt->stencil_format != f) {
        flush_deferred_blit_for(rt);
        rt->stencil_format = f;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::MarkRestoreExpected()", void, render_texture_mark_restore_expected_direct,
              (Il2CppObject* self)) {
    (void)self;
}

RADICAL_ICALL("UnityEngine.RenderTexture::DiscardContents_Injected(System.IntPtr,System.Boolean,System.Boolean)", void,
              render_texture_discard_contents, (intptr_t self, bool discard_color, bool discard_depth)) {
    (void)self;
    (void)discard_color;
    (void)discard_depth;
}

RADICAL_ICALL("UnityEngine.RenderTexture::DiscardContents(System.Boolean,System.Boolean)", void,
              render_texture_discard_contents_direct, (Il2CppObject* self, bool discard_color, bool discard_depth)) {
    render_texture_discard_contents(managed::cached_ptr(self), discard_color, discard_depth);
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetGlobalShaderProperty(System.String)", void,
              render_texture_set_global_shader_property_direct, (Il2CppObject* self, Il2CppString* property_name)) {
    auto* rt = object_cast<RenderTexture>(managed::cached_ptr(self));
    if (!rt || !property_name) return;
    const int32_t id = property_id_utf16(il2cpp::il2cpp_string_chars(property_name),
                                         il2cpp::il2cpp_string_length(property_name));
    global_properties().set_texture(id, rt);
}

// --- Cubemap, Texture3D, Texture2DArray, CubemapArray ---------------------------------------

namespace {

// Script-created Texture3D / Texture2DArray / CubemapArray backed by ClassID::Texture so base
// Texture icalls (width, height, dimension, filterMode, wrapMode, mipMapBias, Destroy) work uniformly.
class ScriptTexture final : public Texture {
public:
    explicit ScriptTexture(int32_t dim) : Texture(ClassID::Texture, DeferRegister{}), dimension_(dim) {
        register_object();
    }
    ~ScriptTexture() override {
        begin_destroy();
        if (!retired_) forget_texture(this);
    }
    void on_retire() override {
        bump_render_texture_state_generation();
        forget_texture(this);
        volume.reset();
        std::vector<uint8_t>().swap(pixels);
    }
    gfx::Texture* gpu() override { return volume.get(); }
    gfx::Texture* resident_gpu() const override { return volume.get(); }
    int32_t texture_dimension() const override { return dimension_; }
    bool is_readable() override { return readable; }

    // SetPixels edits the CPU copy. Only Apply replaces the volume seen by draws.
    void write_volume(size_t first, const Color* colors, size_t count) {
        if (!readable || !colors || dimension_ != 3 || !count) return;
        const size_t stride = gfx::format_bytes(pixel_format);
        const uint64_t n = uint64_t(width) * height * depth_or_slices;
        if (!stride || first >= n || count > n - first || n > pixels.max_size() / stride) return;
        pixels.resize(size_t(n) * stride);
        write_colors(pixels.data() + first * stride, pixel_format, graphics_format == fmt::R8G8B8_UNorm, stride,
                     colors, count);
    }

    void apply_volume(bool discard) {
        if (!readable || dimension_ != 3) return;
        if (!pixels.empty()) {
            gfx::TextureDesc desc;
            desc.width = width;
            desc.height = height;
            desc.format = pixel_format;
            auto* dev = device();
            auto tex = dev ? dev->create_volume(desc, depth_or_slices, pixels) : nullptr;
            if (tex) {
                bump_render_texture_state_generation();
                volume = std::move(tex);
            } else {
                RWARN("render", "failed to upload %dx%dx%d Texture3D (format %d)", width, height, depth_or_slices,
                      graphics_format);
            }
        }
        if (discard) {
            readable = false;
            std::vector<uint8_t>().swap(pixels);
        }
    }

    int32_t dimension_ = 2;
    int32_t depth_or_slices = 1;
    bool readable = true;
    gfx::Format pixel_format = gfx::Format::Unknown;
    std::vector<uint8_t> pixels;
    std::unique_ptr<gfx::Texture> volume;
};

ScriptTexture* script_texture_cast(Il2CppObject* self) {
    Object* o = object_from_ptr(managed::cached_ptr(self));
    return (o && o->class_id == ClassID::Texture) ? static_cast<ScriptTexture*>(o) : nullptr;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Cubemap::Internal_CreateImpl(UnityEngine.Cubemap,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)",
              bool, cubemap_create_direct,
              (Il2CppObject* self, int32_t ext, int32_t mip_count, int32_t format, int32_t flags, intptr_t native_tex)) {
    (void)flags;
    (void)native_tex;
    auto* c = new Cubemap();
    managed::bind_wrapper(c, self);
    c->width = ext;
    c->height = ext;
    c->graphics_format = format;
    c->mip_count = std::max(1, int(mip_count));
    c->readable = true;
    return true;
}

RADICAL_ICALL("UnityEngine.Cubemap::get_isReadable()", bool, cubemap_get_is_readable_direct, (Il2CppObject* self)) {
    auto* c = object_cast<Cubemap>(managed::cached_ptr(self));
    return c && c->readable;
}

RADICAL_ICALL("UnityEngine.Cubemap::SetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, cubemap_set_pixel_direct,
              (Il2CppObject* self, int32_t face, int32_t x, int32_t y, const Color* color)) {
    (void)self;
    (void)face;
    (void)x;
    (void)y;
    (void)color;
}

RADICAL_ICALL("UnityEngine.Cubemap::ApplyImpl(System.Boolean,System.Boolean)", void, cubemap_apply_direct,
              (Il2CppObject* self, bool update_mipmaps, bool make_no_longer_readable)) {
    (void)update_mipmaps;
    if (auto* c = object_cast<Cubemap>(managed::cached_ptr(self)); c && make_no_longer_readable) c->readable = false;
}

RADICAL_ICALL("UnityEngine.Texture3D::Internal_CreateImpl(UnityEngine.Texture3D,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)",
              bool, texture3d_create_direct,
              (Il2CppObject* self, int32_t w, int32_t h, int32_t d, int32_t mip_count, int32_t format, int32_t flags,
               intptr_t native_tex)) {
    // Script uploads of single-level volumes. Mip chains and external handles
    // need different storage and must not silently turn into mip-zero copies.
    if (native_tex || (mip_count != 1 && (flags & 1)) || w <= 0 || h <= 0 || d <= 0 ||
        w > 2048 || h > 2048 || d > 2048) return false;
    gfx::Format pixels;
    switch (format) {
        case fmt::A8_UNorm: pixels = gfx::Format::A8; break;
        case fmt::R8_UNorm: pixels = gfx::Format::R8; break;
        case fmt::R8G8B8_UNorm:
        case fmt::R8G8B8A8_UNorm: pixels = gfx::Format::RGBA8; break;
        case fmt::R8G8B8A8_SRGB: pixels = gfx::Format::RGBA8_SRGB; break;
        case fmt::R16G16B16A16_SFloat: pixels = gfx::Format::RGBA16F; break;
        default: return false;
    }
    auto* t = new ScriptTexture(3);  // TextureDimension.Tex3D
    managed::bind_wrapper(t, self);
    t->width = w;
    t->height = h;
    t->depth_or_slices = d;
    t->pixel_format = pixels;
    t->graphics_format = format;
    t->readable = true;
    return true;
}

RADICAL_ICALL("UnityEngine.Texture3D::get_isReadable()", bool, texture3d_get_is_readable_direct, (Il2CppObject* self)) {
    auto* t = script_texture_cast(self);
    return t && t->readable;
}

RADICAL_ICALL("UnityEngine.Texture3D::SetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture3d_set_pixel_direct,
              (Il2CppObject* self, int32_t mip, int32_t x, int32_t y, int32_t z, const Color* color)) {
    auto* t = script_texture_cast(self);
    if (!t || mip || x < 0 || y < 0 || z < 0 || x >= t->width || y >= t->height || z >= t->depth_or_slices) return;
    t->write_volume((size_t(z) * t->height + y) * t->width + x, color, 1);
}

RADICAL_ICALL("UnityEngine.Texture3D::SetPixels(UnityEngine.Color[],System.Int32)", void, texture3d_set_pixels_direct,
              (Il2CppObject* self, Il2CppArray* colors, int32_t miplevel)) {
    auto* t = script_texture_cast(self);
    if (!t || miplevel || !colors) return;
    const size_t n = il2cpp::il2cpp_array_length(colors);
    if (uint64_t(t->width) * t->height * t->depth_or_slices == n)
        t->write_volume(0, static_cast<const Color*>(managed::array_data(colors)), n);
}

RADICAL_ICALL("UnityEngine.Texture3D::ApplyImpl(System.Boolean,System.Boolean)", void, texture3d_apply_direct,
              (Il2CppObject* self, bool update_mipmaps, bool make_no_longer_readable)) {
    (void)update_mipmaps;
    if (auto* t = script_texture_cast(self)) t->apply_volume(make_no_longer_readable);
}

RADICAL_ICALL("UnityEngine.Texture2DArray::Internal_CreateImpl(UnityEngine.Texture2DArray,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags)",
              bool, texture2d_array_create_direct,
              (Il2CppObject* self, int32_t w, int32_t h, int32_t depth, int32_t mip_count, int32_t format,
               int32_t flags)) {
    (void)flags;
    auto* t = new ScriptTexture(5);  // TextureDimension.Tex2DArray
    managed::bind_wrapper(t, self);
    t->width = w;
    t->height = h;
    t->depth_or_slices = depth;
    t->mip_count = std::max(1, int(mip_count));
    t->graphics_format = format;
    t->readable = true;
    return true;
}

RADICAL_ICALL("UnityEngine.Texture2DArray::get_allSlices()", int32_t, texture2d_array_get_all_slices_direct, ()) {
    return -1;
}

RADICAL_ICALL("UnityEngine.Texture2DArray::get_isReadable()", bool, texture2d_array_get_is_readable_direct,
              (Il2CppObject* self)) {
    auto* t = script_texture_cast(self);
    return t && t->readable;
}

RADICAL_ICALL("UnityEngine.CubemapArray::Internal_CreateImpl(UnityEngine.CubemapArray,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags)",
              bool, cubemap_array_create_direct,
              (Il2CppObject* self, int32_t ext, int32_t count, int32_t mip_count, int32_t format, int32_t flags)) {
    (void)flags;
    auto* t = new ScriptTexture(6);  // TextureDimension.CubeArray
    managed::bind_wrapper(t, self);
    t->width = ext;
    t->height = ext;
    t->depth_or_slices = count * 6;
    t->mip_count = std::max(1, int(mip_count));
    t->graphics_format = format;
    t->readable = true;
    return true;
}

RADICAL_ICALL("UnityEngine.CubemapArray::get_isReadable()", bool, cubemap_array_get_is_readable_direct,
              (Il2CppObject* self)) {
    auto* t = script_texture_cast(self);
    return t && t->readable;
}

RADICAL_ICALL("UnityEngine.CubemapArray::SetPixels(UnityEngine.Color[],UnityEngine.CubemapFace,System.Int32,System.Int32)",
              void, cubemap_array_set_pixels_direct,
              (Il2CppObject* self, Il2CppArray* colors, int32_t face, int32_t array_element, int32_t miplevel)) {
    (void)self;
    (void)colors;
    (void)face;
    (void)array_element;
    (void)miplevel;
}

RADICAL_ICALL("UnityEngine.CubemapArray::ApplyImpl(System.Boolean,System.Boolean)", void, cubemap_array_apply_direct,
              (Il2CppObject* self, bool update_mipmaps, bool make_no_longer_readable)) {
    (void)update_mipmaps;
    if (auto* t = script_texture_cast(self); t && make_no_longer_readable) t->readable = false;
}

// --- GraphicsFormatUtility, SystemInfo -------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_RenderTextureFormat(UnityEngine.RenderTextureFormat,System.Boolean)",
              int32_t, gfu_from_rtf, (int32_t f, bool srgb)) {
    return fmt::from_render_texture_format(f, srgb);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_TextureFormat(UnityEngine.TextureFormat,System.Boolean)",
              int32_t, gfu_from_tf, (int32_t f, bool srgb)) {
    return fmt::from_texture_format(f, srgb);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetRenderTextureFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)",
              int32_t, gfu_to_rtf, (int32_t f)) {
    return fmt::to_render_texture_format(f);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetDepthStencilFormatFromBitsLegacy_Native(System.Int32)",
              int32_t, gfu_depth_from_bits, (int32_t bits)) {
    return fmt::depth_from_bits(bits);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsSRGBFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)",
              bool, gfu_is_srgb, (int32_t f)) {
    return fmt::is_srgb(f);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsDepthStencilFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)",
              bool, gfu_is_depth_stencil, (int32_t f)) {
    return fmt::is_depth_stencil(f);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsPVRTCFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)",
              bool, gfu_is_pvrtc, (int32_t f)) {
    return f >= 110 && f <= 117;
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCompressedFormat_Native_TextureFormat(UnityEngine.TextureFormat)",
              bool, gfu_is_compressed_tf, (int32_t tf)) {
    return tf == 10 || tf == 12 || (tf >= 24 && tf <= 53) || (tf >= 64 && tf <= 71);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCompressedTextureFormat(UnityEngine.TextureFormat)",
              bool, gfu_is_compressed_texture_format_direct, (int32_t tf)) {
    return gfu_is_compressed_tf(tf);
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCrunchFormat(UnityEngine.TextureFormat)", bool,
              gfu_is_crunch, (int32_t tf)) {
    return tf == 28 || tf == 29 || tf == 64 || tf == 65;
}

RADICAL_ICALL("UnityEngine.Experimental.Rendering.GraphicsFormatUtility::CanDecompressFormat(UnityEngine.Experimental.Rendering.GraphicsFormat,System.Boolean)",
              bool, gfu_can_decompress, (int32_t f, bool wholeImage)) {
    return fmt::is_compressed(f);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetCompatibleFormat(UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.GraphicsFormatUsage)",
              int32_t, system_info_compatible_format, (int32_t f, int32_t usage)) {
    return fmt::compatible(f, usage);
}

RADICAL_ICALL("UnityEngine.SystemInfo::IsFormatSupported(UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.GraphicsFormatUsage)",
              bool, system_info_is_format_supported, (int32_t f, int32_t usage)) {
    return fmt::supported(f, usage);
}

// Unity 2020 FormatUsage is the bit position in GraphicsFormatUsage. Only defined
// ordinals are valid (3, 14 and 15 are gaps, 16 is StencilSampling).
static int32_t format_usage_mask(int32_t usage) {
    if ((usage >= 0 && usage <= 2) || (usage >= 4 && usage <= 13) || usage == 16) return 1 << usage;
    return 0;
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetCompatibleFormat(UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.FormatUsage)",
              int32_t, system_info_compatible_format_direct, (int32_t f, int32_t usage)) {
    const int32_t mask = format_usage_mask(usage);
    return mask ? fmt::compatible(f, mask) : fmt::None;
}

RADICAL_ICALL("UnityEngine.SystemInfo::IsFormatSupported(UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.FormatUsage)",
              bool, system_info_is_format_supported_direct, (int32_t f, int32_t usage)) {
    const int32_t mask = format_usage_mask(usage);
    return mask && fmt::supported(f, mask);
}

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsFormat(UnityEngine.Experimental.Rendering.DefaultFormat)", int32_t,
              system_info_default_format, (int32_t df)) {
    return fmt::default_format_for_color_space(df, assets::settings().active_color_space);
}

RADICAL_ICALL("UnityEngine.SystemInfo::SupportsTextureFormatNative(UnityEngine.TextureFormat)", bool,
              system_info_supports_texture_format, (int32_t tf)) {
    return fmt::supports_texture_format(tf);
}
