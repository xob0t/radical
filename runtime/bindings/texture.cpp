// Icalls of Texture, Texture2D, RenderTexture, ImageConversion, GraphicsFormatUtility and the
// format questions of SystemInfo, answered as a Unity 6 D3D11 player does.
#include <algorithm>
#include <cstring>

#include "assets/settings.h"
#include "core/log.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/texture_pack.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::ManagedSpanWrapper;

namespace {

// UnityEngine.RenderTextureDescriptor's field offsets, read from the metadata once.
struct DescLayout {
    int width = -1, height, msaa, volume, mips, gformat, stencil, depth, dimension, shadow, vr, flags, memoryless;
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
    d.dimension = off("<dimension>k__BackingField");
    d.shadow = off("<shadowSamplingMode>k__BackingField");
    d.vr = off("<vrUsage>k__BackingField");
    d.flags = off("_flags");
    d.memoryless = off("<memoryless>k__BackingField");
    d.ok = d.width >= 0 && d.height >= 0 && d.gformat >= 0 && d.depth >= 0 && d.flags >= 0;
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

struct Desc {
    int32_t width = 0, height = 0, msaa = 1, volume = 1, mips = 1, gformat = 0, stencil = 0, depth = 0, dimension = 2,
            shadow = 2, vr = 0, memoryless = 0;
    uint32_t flags = 0;
};

Desc read_descriptor(const void* desc) {
    const DescLayout& l = desc_layout();
    Desc d;
    if (!l.ok) return d;
    d.width = get_i32(desc, l.width);
    d.height = get_i32(desc, l.height);
    d.msaa = get_i32(desc, l.msaa, 1);
    d.volume = get_i32(desc, l.volume, 1);
    d.mips = get_i32(desc, l.mips, 1);
    d.gformat = get_i32(desc, l.gformat);
    d.stencil = get_i32(desc, l.stencil);
    d.depth = get_i32(desc, l.depth);
    d.dimension = get_i32(desc, l.dimension, 2);
    d.shadow = get_i32(desc, l.shadow, 2);
    d.vr = get_i32(desc, l.vr);
    d.flags = uint32_t(get_i32(desc, l.flags));
    d.memoryless = get_i32(desc, l.memoryless);
    return d;
}

void apply_descriptor(RenderTexture* rt, const Desc& d) {
    rt->width = d.width;
    rt->height = d.height;
    rt->msaa = d.msaa;
    rt->volume_depth = d.volume;
    rt->mip_count = d.mips;
    rt->color_format = d.gformat;
    rt->graphics_format = d.gformat;
    rt->stencil_format = d.stencil;
    rt->depth_format = d.depth;
    rt->dimension = d.dimension;
    rt->shadow_sampling = d.shadow;
    rt->vr_usage = d.vr;
    rt->creation_flags = d.flags;
    rt->memoryless = d.memoryless;
    rt->use_mipmap = (d.flags & 1u) != 0;
    rt->auto_generate_mips = (d.flags & 2u) != 0;
    rt->srgb = (d.flags & 4u) != 0;
}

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

RADICAL_ICALL("UnityEngine.Texture::get_isReadable_Injected(System.IntPtr)", bool, texture_get_is_readable, (intptr_t self)) {
    auto* t = object_cast<Texture2D>(self);
    return t && t->is_readable();
}

RADICAL_ICALL("UnityEngine.Texture::set_filterMode_Injected(System.IntPtr,UnityEngine.FilterMode)", void,
              texture_set_filter_mode, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self)) t->filter = mode;
}

RADICAL_ICALL("UnityEngine.Texture::set_wrapMode_Injected(System.IntPtr,UnityEngine.TextureWrapMode)", void,
              texture_set_wrap_mode, (intptr_t self, int32_t mode)) {
    if (Texture* t = object_cast<Texture>(self)) t->wrap_u = t->wrap_v = mode;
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

RADICAL_ICALL("UnityEngine.Texture::get_anisoLevel_Injected(System.IntPtr)", int32_t, texture_get_aniso, (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? t->aniso : 1;
}

RADICAL_ICALL("UnityEngine.Texture::set_anisoLevel_Injected(System.IntPtr,System.Int32)", void, texture_set_aniso,
              (intptr_t self, int32_t v)) {
    if (Texture* t = object_cast<Texture>(self)) t->aniso = v;
}

RADICAL_ICALL("UnityEngine.Texture::get_mipmapCount_Injected(System.IntPtr)", int32_t, texture_get_mipmap_count,
              (intptr_t self)) {
    Texture* t = object_cast<Texture>(self);
    return t ? std::max(1, t->mip_count) : 1;
}

// --- Texture2D ----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Texture2D::Internal_CreateImpl_Injected(UnityEngine.Texture2D,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.TextureColorSpace,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, texture2d_create,
              (Il2CppObject* mono, int32_t w, int32_t h, int32_t mip_count, int32_t format, int32_t color_space,
               int32_t flags, intptr_t native_tex, bool ignore_mip_limit, ManagedSpanWrapper* group)) {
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

struct Color32 {
    uint8_t r, g, b, a;
};

}  // namespace

RADICAL_ICALL("UnityEngine.Texture2D::GetPixels_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,System.Int32)",
              Il2CppArray*, texture2d_get_pixels,
              (intptr_t self, int32_t x, int32_t y, int32_t w, int32_t h, int32_t mip)) {
    auto* t = object_cast<Texture2D>(self);
    std::vector<uint8_t> rgba;
    if (!t || !read_for_script(t, x, y, w, h, mip, "GetPixels", rgba)) return nullptr;
    static Il2CppClass* color = managed::find_class("UnityEngine", "Color");
    if (!color) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(color, rgba.size() / 4);
    auto* out = static_cast<Color*>(managed::array_data(arr));
    for (size_t i = 0; i < rgba.size() / 4; i++)
        out[i] = {rgba[4 * i] / 255.0f, rgba[4 * i + 1] / 255.0f, rgba[4 * i + 2] / 255.0f, rgba[4 * i + 3] / 255.0f};
    return arr;
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixels32_Injected(System.IntPtr,System.Int32)", Il2CppArray*,
              texture2d_get_pixels32, (intptr_t self, int32_t mip)) {
    auto* t = object_cast<Texture2D>(self);
    std::vector<uint8_t> rgba;
    if (!t || !read_for_script(t, 0, 0, t->width, t->height, mip, "GetPixels32", rgba)) return nullptr;
    static Il2CppClass* color32 = managed::find_class("UnityEngine", "Color32");
    if (!color32) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(color32, rgba.size() / 4);
    std::memcpy(managed::array_data(arr), rgba.data(), rgba.size());
    return arr;
}

RADICAL_ICALL("UnityEngine.Texture2D::GetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture2d_get_pixel, (intptr_t self, int32_t image, int32_t mip, int32_t x, int32_t y, Color* c)) {
    auto* t = object_cast<Texture2D>(self);
    if (!c) return;
    *c = {0, 0, 0, 0};
    if (!t || t->width <= 0 || t->height <= 0) return;
    // Out-of-range coordinates clamp (the default wrap mode's answer).
    std::vector<uint8_t> rgba;
    if (!read_for_script(t, std::clamp(x, 0, t->width - 1), std::clamp(y, 0, t->height - 1), 1, 1, mip, "GetPixel",
                         rgba))
        return;
    *c = {rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f, rgba[3] / 255.0f};
}

RADICAL_ICALL("UnityEngine.Texture2D::GetRawTextureData_Injected(System.IntPtr)", Il2CppArray*,
              texture2d_get_raw_texture_data, (intptr_t self)) {
    auto* t = object_cast<Texture2D>(self);
    if (t && !t->is_readable()) throw_not_readable(t);
    if (t) RWARN("texture", "GetRawTextureData: '%s' isn't read (not implemented)", t->name.c_str());
    return nullptr;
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

RADICAL_ICALL("UnityEngine.Texture2D::SetAllPixels32_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, texture2d_set_all_pixels32, (intptr_t self, ManagedSpanWrapper* colors, int32_t miplevel)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || miplevel != 0 || !colors || !colors->begin || colors->length <= 0) return;
    if (t->width <= 0 || t->height <= 0) return;
    size_t want = size_t(t->width) * size_t(t->height) * 4;
    t->cpu_rgba8();
    t->pixels_have_mips = false;
    size_t copy_bytes = std::min(want, size_t(colors->length) * 4);
    std::memcpy(t->pixels.data(), colors->begin, copy_bytes);
    t->dirty = true;
}

RADICAL_ICALL("UnityEngine.Texture2D::SetBlockOfPixels32_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, texture2d_set_block_pixels32,
              (intptr_t self, int32_t x, int32_t y, int32_t w, int32_t h, ManagedSpanWrapper* colors, int32_t miplevel)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || miplevel != 0 || !colors || !colors->begin || w <= 0 || h <= 0) return;
    t->cpu_rgba8();
    t->pixels_have_mips = false;
    const auto* src = static_cast<const uint8_t*>(colors->begin);
    for (int32_t row = 0; row < h; row++) {
        int32_t dy = y + row;
        if (dy < 0 || dy >= t->height) continue;
        for (int32_t col = 0; col < w; col++) {
            int32_t dx = x + col;
            if (dx < 0 || dx >= t->width) continue;
            size_t si = size_t(row) * size_t(w) + size_t(col);
            if (si >= size_t(colors->length)) break;
            std::memcpy(&t->pixels[(size_t(dy) * size_t(t->width) + size_t(dx)) * 4], src + si * 4, 4);
        }
    }
    t->dirty = true;
}

RADICAL_ICALL("UnityEngine.Texture2D::SetPixelsImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Int32)",
              void, texture2d_set_pixels,
              (intptr_t self, int32_t x, int32_t y, int32_t w, int32_t h, ManagedSpanWrapper* colors, int32_t miplevel,
               int32_t unused)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || miplevel != 0 || !colors || !colors->begin || w <= 0 || h <= 0) return;
    t->cpu_rgba8();
    t->pixels_have_mips = false;
    const auto* src = static_cast<const Color*>(colors->begin);
    auto u8 = [](float f) -> uint8_t { return uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
    for (int32_t row = 0; row < h; row++) {
        int32_t dy = y + row;
        if (dy < 0 || dy >= t->height) continue;
        for (int32_t col = 0; col < w; col++) {
            int32_t dx = x + col;
            if (dx < 0 || dx >= t->width) continue;
            size_t si = size_t(row) * size_t(w) + size_t(col);
            if (si >= size_t(colors->length)) break;
            uint8_t* dst = &t->pixels[(size_t(dy) * size_t(t->width) + size_t(dx)) * 4];
            dst[0] = u8(src[si].r);
            dst[1] = u8(src[si].g);
            dst[2] = u8(src[si].b);
            dst[3] = u8(src[si].a);
        }
    }
    t->dirty = true;
}

RADICAL_ICALL("UnityEngine.Texture2D::SetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)",
              void, texture2d_set_pixel, (intptr_t self, int32_t image, int32_t mip, int32_t x, int32_t y, const Color* c)) {
    auto* t = object_cast<Texture2D>(self);
    if (!t || !t->readable || mip != 0 || !c || x < 0 || y < 0 || x >= t->width || y >= t->height) return;
    t->cpu_rgba8();
    auto u8 = [](float f) -> uint8_t { return uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
    uint8_t* dst = &t->pixels[(size_t(y) * size_t(t->width) + size_t(x)) * 4];
    dst[0] = u8(c->r);
    dst[1] = u8(c->g);
    dst[2] = u8(c->b);
    dst[3] = u8(c->a);
    t->dirty = true;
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
    if (auto* rt = object_cast<RenderTexture>(self)) rt->width = v;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_height_Injected(System.IntPtr,System.Int32)", void, render_texture_set_height,
              (intptr_t self, int32_t v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) rt->height = v;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_depthStencilFormat_Injected(System.IntPtr,UnityEngine.Experimental.Rendering.GraphicsFormat)",
              void, render_texture_set_depth_format, (intptr_t self, int32_t f)) {
    if (auto* rt = object_cast<RenderTexture>(self)) rt->depth_format = f;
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
        rt->color_format = f;
        rt->graphics_format = f;
    }
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetMipMapCount_Injected(System.IntPtr,System.Int32)", void,
              render_texture_set_mip_count, (intptr_t self, int32_t n)) {
    if (auto* rt = object_cast<RenderTexture>(self)) rt->mip_count = n;
}

RADICAL_ICALL("UnityEngine.RenderTexture::set_useMipMap_Injected(System.IntPtr,System.Boolean)", void,
              render_texture_set_use_mipmap, (intptr_t self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) rt->use_mipmap = v;
}

RADICAL_ICALL("UnityEngine.RenderTexture::SetSRGBReadWrite_Injected(System.IntPtr,System.Boolean)", void,
              render_texture_set_srgb, (intptr_t self, bool v)) {
    if (auto* rt = object_cast<RenderTexture>(self)) rt->srgb = v;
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
    Desc d = read_descriptor(desc);
    RenderTexture* rt = get_temporary(d.width, d.height, d.gformat, d.depth, d.msaa, d.mips, d.flags, d.dimension, d.volume);
    apply_descriptor(rt, d);
    return managed::return_object(rt);
}

RADICAL_ICALL("UnityEngine.RenderTexture::ReleaseTemporary_Injected(System.IntPtr)", void, render_texture_release_temporary,
              (intptr_t rt)) {
    release_temporary(object_cast<RenderTexture>(rt));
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

RADICAL_ICALL("UnityEngine.SystemInfo::GetGraphicsFormat(UnityEngine.Experimental.Rendering.DefaultFormat)", int32_t,
              system_info_default_format, (int32_t df)) {
    return fmt::default_format_for_color_space(df, assets::settings().active_color_space);
}

RADICAL_ICALL("UnityEngine.SystemInfo::SupportsTextureFormatNative(UnityEngine.TextureFormat)", bool,
              system_info_supports_texture_format, (int32_t tf)) {
    return fmt::supports_texture_format(tf);
}
