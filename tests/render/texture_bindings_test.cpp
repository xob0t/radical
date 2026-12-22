// Exercise both texture binding ABIs with synthetic managed wrappers, arrays and descriptor metadata.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace {
using namespace radical;
using namespace radical::render;

bool modern = false;
int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) std::printf("FAIL: %s\n", what), ++failures;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) {
        std::printf("Missing binding: %s\n", name);
        std::exit(1);
    }
    return reinterpret_cast<F>(fn);
}

// Just the fields the test uses, with a boxed header in the reported offsets.
struct Descriptor {
    int32_t width, height, format, depth, flags;
};
struct Colors {
    uint32_t length;
    Color values[2];
};
intptr_t temporary_wrapper;
Il2CppObject* handle_target;

void install_runtime() {
    using namespace il2cpp;
    il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** field, void* value) { *field = value; };
    il2cpp_object_get_class = [](Il2CppObject*) { return managed::classes.object; };
    il2cpp_object_new = [](const Il2CppClass*) { return reinterpret_cast<Il2CppObject*>(&temporary_wrapper); };
    il2cpp_array_new = [](Il2CppClass*, uintptr_t n) -> Il2CppArray* {
        static Colors result;
        if (n > 2) std::abort();
        result.length = uint32_t(n);
        return reinterpret_cast<Il2CppArray*>(&result);
    };
    il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<Colors*>(a)->length; };
    il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<Colors*>(a)->values; };
    il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) {
        static const Il2CppAssembly* assembly = nullptr;
        *n = 1;
        return &assembly;
    };
    il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp_image_get_name = [](const Il2CppImage*) { return "Test"; };
    static int dummy;
    managed::classes.object = reinterpret_cast<Il2CppClass*>(&dummy);
    il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char*) { return managed::classes.object; };
    il2cpp_class_instance_size = [](Il2CppClass*) { return int32_t(sizeof(void*)); };
    il2cpp_class_get_field_from_name = [](Il2CppClass*, const char* field) -> FieldInfo* {
        static const char* names[] = {"<width>k__BackingField", "<height>k__BackingField", "_graphicsFormat",
                                      modern ? "<depthStencilFormat>k__BackingField" : "_depthBufferBits", "_flags"};
        static size_t offset;
        for (size_t i = 0; i < 5; ++i) {
            if (std::strcmp(field, names[i])) continue;
            offset = sizeof(void*) + i * sizeof(int32_t);
            return reinterpret_cast<FieldInfo*>(&offset);
        }
        return nullptr;
    };
    il2cpp_field_get_offset = [](FieldInfo* f) { return *reinterpret_cast<size_t*>(f); };
    il2cpp_class_get_method_from_name = [](Il2CppClass*, const char* name, int argc) {
        check(!std::strcmp(name, "GetTemporary_Internal_Injected") && argc == 1, "temporary return type lookup");
        return reinterpret_cast<const MethodInfo*>(&dummy);
    };
    il2cpp_method_get_return_type = [](const MethodInfo*) { return reinterpret_cast<const Il2CppType*>(&dummy); };
    il2cpp_type_get_type = [](const Il2CppType*) -> int { return modern ? IL2CPP_TYPE_I : IL2CPP_TYPE_CLASS; };
    il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> void* {
        handle_target = obj;
        return &handle_target;
    };
}

void formats() {
    auto supported = icall<bool (*)(int32_t, int32_t)>(
        "UnityEngine.SystemInfo::IsFormatSupported(UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.FormatUsage)");
    auto compatible = icall<int32_t (*)(int32_t, int32_t)>(
        "UnityEngine.SystemInfo::GetCompatibleFormat(UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.FormatUsage)");
    const auto rgb = fmt::R8G8B8_UNorm, rgba = fmt::R8G8B8A8_UNorm;
    check(supported(rgb, 0) && compatible(rgb, 0) == rgb, "Sample keeps RGB");
    check(!supported(rgb, 4) && compatible(rgb, 4) == rgba && supported(rgba, 4), "Render expands RGB to RGBA");
    check(!supported(fmt::RGBA_DXT1_UNorm, 9), "ReadPixels rejects compressed data");
    check(supported(fmt::D24_UNorm_S8_UInt, 16), "StencilSampling is a valid ordinal");
    for (int usage : {-1, 3, 14, 15, 17, 31, 32, INT32_MAX})
        check(!supported(rgba, usage) && compatible(rgba, usage) == fmt::None, "invalid FormatUsage");
}

void anisotropy() {
    auto set_mode = icall<void (*)(int32_t)>(
        "UnityEngine.QualitySettings::set_anisotropicFiltering(UnityEngine.AnisotropicFiltering)");
    auto mode = icall<int32_t (*)()>("UnityEngine.QualitySettings::get_anisotropicFiltering()");
    auto set = icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Texture::set_anisoLevel(System.Int32)");
    auto get = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Texture::get_anisoLevel()");
    Texture2D tex;
    intptr_t ptr = reinterpret_cast<intptr_t>(&tex);
    auto* obj = reinterpret_cast<Il2CppObject*>(&ptr);
    const int saved = mode();
    set(obj, 4);
    set_mode(-1);
    check(mode() == 0 && tex.sampler().aniso == 1 && get(obj) == 4, "disabled keeps the authored level");
    set_mode(1);
    check(tex.sampler().aniso == 4, "enabled uses the texture level");
    set_mode(3);
    check(mode() == 2 && tex.sampler().aniso == 9 && get(obj) == 4, "force raises only the effective level");
    set(obj, 16);
    check(tex.sampler().aniso == 16, "force preserves higher anisotropy");
    set(obj, 0);
    check(tex.sampler().aniso == 1 && get(obj) == 0, "zero opts out of forced anisotropy");
    set(obj, 1);
    tex.filter = 0;
    check(tex.sampler().filter == gfx::Filter::Point && tex.sampler().aniso == 1, "force leaves point sampling alone");
    set_mode(saved);
}

void sampling_state_generation() {
    auto set_filter_direct = icall<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Texture::set_filterMode(UnityEngine.FilterMode)");
    auto set_filter_injected = icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Texture::set_filterMode_Injected(System.IntPtr,UnityEngine.FilterMode)");
    auto set_wrap_direct = icall<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Texture::set_wrapMode(UnityEngine.TextureWrapMode)");
    auto set_wrap_injected = icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Texture::set_wrapMode_Injected(System.IntPtr,UnityEngine.TextureWrapMode)");

    Texture2D tex;
    intptr_t ptr = reinterpret_cast<intptr_t>(&tex);
    auto* obj = reinterpret_cast<Il2CppObject*>(&ptr);
    // Defaults: filter = 1 (Bilinear), wrap_u = 0 (Repeat), wrap_v = 0 (Repeat).
    uint64_t gen = texture_state_generation();
    set_filter_direct(obj, 1);
    check(texture_state_generation() == gen, "unchanged filterMode (direct) does not bump generation");
    set_filter_direct(obj, 0);
    check(tex.filter == 0 && texture_state_generation() == gen + 1, "changed filterMode (direct) bumps generation");

    gen = texture_state_generation();
    set_filter_injected(ptr, 0);
    check(texture_state_generation() == gen, "unchanged filterMode (injected) does not bump generation");
    set_filter_injected(ptr, 2);
    check(tex.filter == 2 && texture_state_generation() == gen + 1, "changed filterMode (injected) bumps generation");

    gen = texture_state_generation();
    set_wrap_direct(obj, 0);
    check(texture_state_generation() == gen, "unchanged wrapMode (direct) does not bump generation");
    set_wrap_direct(obj, 1);
    check(tex.wrap_u == 1 && tex.wrap_v == 1 && texture_state_generation() == gen + 1,
          "changed wrapMode (direct) bumps generation");

    gen = texture_state_generation();
    set_wrap_injected(ptr, 1);
    check(texture_state_generation() == gen, "unchanged wrapMode (injected) does not bump generation");
    // Asymmetric wrap axes (e.g. from serialized TextureSettings): changing wrap_v alone must still bump.
    tex.wrap_v = 2;
    set_wrap_injected(ptr, 1);
    check(tex.wrap_u == 1 && tex.wrap_v == 1 && texture_state_generation() == gen + 1,
          "wrapMode (injected) bumps generation when only wrap_v differs");

    gen = texture_state_generation();
    set_wrap_injected(ptr, 0);
    check(tex.wrap_u == 0 && tex.wrap_v == 0 && texture_state_generation() == gen + 1,
          "changed wrapMode (injected) bumps generation");
}

void pixels() {
    auto create = icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, int32_t, intptr_t)>(
        "UnityEngine.Texture2D::Internal_CreateImpl(UnityEngine.Texture2D,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)");
    auto set = icall<void (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, Il2CppArray*, int32_t, int32_t)>(
        "UnityEngine.Texture2D::SetPixelsImpl(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color[],System.Int32,System.Int32)");
    auto apply = icall<void (*)(Il2CppObject*, bool, bool)>("UnityEngine.Texture2D::ApplyImpl(System.Boolean,System.Boolean)");
    auto readable = icall<bool (*)(Il2CppObject*)>("UnityEngine.Texture::get_isReadable()");
    auto width = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Texture::GetDataWidth()");
    auto height = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Texture::GetDataHeight()");
    intptr_t ptr = 0;
    auto* obj = reinterpret_cast<Il2CppObject*>(&ptr);
    check(create(obj, 3, 2, 1, fmt::R8G8B8A8_UNorm, 0, 0), "create Texture2D");
    auto* tex = object_cast<Texture2D>(ptr);
    check(tex && readable(obj) && width(obj) == 3 && height(obj) == 2, "direct wrapper sees size and readability");
    icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Texture::set_wrapMode(UnityEngine.TextureWrapMode)")(obj, 1);
    icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Texture::set_filterMode(UnityEngine.FilterMode)")(obj, 0);
    check(tex && tex->wrap_u == 1 && tex->wrap_v == 1 && tex->filter == 0, "sampling state reaches the texture");
    Colors colors{2, {{1, 0, 0, 1}, {0, 0.5f, 1, 1}}};
    set(obj, 1, 1, 2, 1, reinterpret_cast<Il2CppArray*>(&colors), 0, 0);
    apply(obj, false, false);
    const uint8_t expected[] = {255, 0, 0, 255, 0, 128, 255, 255};
    check(readable(obj) && tex->pixels.size() == 24 && !std::memcmp(tex->pixels.data() + 16, expected, sizeof expected),
          "SetPixels uses the array data, offset and RGBA conversion");
    apply(obj, false, true);
    check(!readable(obj), "Apply can drop readability");
    delete tex;

    ptr = 0;
    check(create(obj, 3, 2, 1, fmt::R16G16B16A16_SFloat, 0, 0), "create RGBAHalf");
    tex = object_cast<Texture2D>(ptr);
    constexpr float step = 1.0f / 1024;
    Colors data{2, {{step, 3 * step, -0.125f, 1.25f}, {2, -1, 0, 0.5f}}};
    set(obj, 1, 0, 1, 2, reinterpret_cast<Il2CppArray*>(&data), 0, 0);
    apply(obj, false, false);
    const uint16_t first[] = {0x1400, 0x1a00, 0xb000, 0x3d00};
    const uint16_t last[] = {0x4000, 0xbc00, 0, 0x3800};
    check(tex && tex->pixel_format == gfx::Format::RGBA16F && tex->pixels.size() == 48 &&
              !std::memcmp(tex->pixels.data() + 8, first, sizeof first) &&
              !std::memcmp(tex->pixels.data() + 32, last, sizeof last),
          "half texture keeps small offsets, signed and HDR channels in bottom-up rows");
    auto get = icall<void (*)(intptr_t, int, int, int, int, Color*)>(
        "UnityEngine.Texture2D::GetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
    Color c{};
    get(ptr, 0, 0, 1, 0, &c);
    check(c.r == step && c.g == 3 * step && c.b == -0.125f && c.a == 1.25f, "half readback retains precision");
    check(tex->gpu() && tex->gpu()->desc.format == gfx::Format::RGBA16F, "device texture uses RGBA16F");
    auto single = icall<void (*)(Il2CppObject*, int, int, int, const Color*)>(
        "UnityEngine.Texture2D::SetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
    auto read = icall<void (*)(Il2CppObject*, int, int, int, Color*)>(
        "UnityEngine.Texture2D::GetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
    single(obj, 0, 1, 1, &c);
    Color pixel{};
    read(obj, 0, 1, 1, &pixel);
    check(pixel.g == c.g && pixel.a == c.a, "direct Color access");
    auto region = icall<Il2CppArray* (*)(Il2CppObject*, int, int, int, int, int)>(
        "UnityEngine.Texture2D::GetPixels(System.Int32,System.Int32,System.Int32,System.Int32,System.Int32)");
    auto* column = reinterpret_cast<Colors*>(region(obj, 1, 0, 1, 2, 0));
    check(column && column->length == 2 && column->values[0].b == c.b && column->values[1].r == c.r,
          "direct column read uses the texture row stride");
    std::vector<uint8_t> bytes;
    check(tex->read_rgba8(1, 0, 1, 1, bytes) && bytes == std::vector<uint8_t>({0, 1, 0, 255}) &&
              tex->pixel_format == gfx::Format::RGBA16F, "byte conversion does not discard original data");
    delete tex;
}

void targets() {
    auto get = icall<intptr_t (*)(const void*)>(
        "UnityEngine.RenderTexture::GetTemporary_Internal_Injected(UnityEngine.RenderTextureDescriptor&)");
    auto release = icall<void (*)(Il2CppObject*)>("UnityEngine.RenderTexture::ReleaseTemporary(UnityEngine.RenderTexture)");
    auto read = icall<void (*)(Il2CppObject*, void*)>(
        "UnityEngine.RenderTexture::GetDescriptor_Injected(UnityEngine.RenderTextureDescriptor&)");
    auto write = icall<void (*)(Il2CppObject*, const void*)>(
        "UnityEngine.RenderTexture::SetRenderTextureDescriptor_Injected(UnityEngine.RenderTextureDescriptor&)");
    auto create = icall<bool (*)(Il2CppObject*)>("UnityEngine.RenderTexture::Create()");
    auto created = icall<bool (*)(Il2CppObject*)>("UnityEngine.RenderTexture::IsCreated()");
    auto drop = icall<void (*)(Il2CppObject*)>("UnityEngine.RenderTexture::Release()");
    Descriptor d{32, 16, fmt::R8G8B8A8_UNorm, modern ? fmt::D24_UNorm_S8_UInt : 2, 0};
    const intptr_t result = get(&d);
    auto* obj = reinterpret_cast<Il2CppObject*>(&temporary_wrapper);
    check(modern ? result == intptr_t(&handle_target) && handle_target == obj : result == intptr_t(obj) && !handle_target,
          "GetTemporary returns the requested wrapper or handle");
    auto* rt = object_cast<RenderTexture>(temporary_wrapper);
    check(rt && rt->width == 32 && rt->height == 16 && rt->depth_format == fmt::D24_UNorm_S8_UInt, "temporary depth");
    release(obj);
    check(rt && !rt->temporary_in_use, "direct temporary release");
    intptr_t ptr = 0;
    obj = reinterpret_cast<Il2CppObject*>(&ptr);
    icall<void (*)(Il2CppObject*)>("UnityEngine.RenderTexture::Internal_Create(UnityEngine.RenderTexture)")(obj);
    rt = object_cast<RenderTexture>(ptr);
    using Setter = void (*)(Il2CppObject*, int32_t);
    icall<Setter>("UnityEngine.RenderTexture::set_width(System.Int32)")(obj, 24);
    icall<Setter>("UnityEngine.RenderTexture::set_height(System.Int32)")(obj, 12);
    icall<Setter>("UnityEngine.RenderTexture::set_depth(System.Int32)")(obj, 16);
    icall<Setter>("UnityEngine.RenderTexture::set_graphicsFormat(UnityEngine.Experimental.Rendering.GraphicsFormat)")(
        obj, fmt::R8_UNorm);
    check(rt && rt->width == 24 && rt->height == 12 && rt->depth_format == fmt::D16_UNorm &&
              rt->graphics_format == fmt::R8_UNorm && rt->color_format == fmt::R8_UNorm,
          "constructor setters configure the same native target");
    int index = 0;
    for (int bits : {0, 16, 24}) {
        d.depth = modern ? fmt::depth_from_bits(bits) : index++;
        write(obj, &d);
        Descriptor roundtrip{};
        read(obj, &roundtrip);
        check(rt && rt->depth_format == fmt::depth_from_bits(bits) && roundtrip.depth == d.depth, "depth round trip");
    }
    check(!created(obj) && create(obj) && created(obj), "explicit creation allocates a target");
    drop(obj);
    check(!created(obj) && rt->gpu() && created(obj), "first use brings a released target back");
    delete rt;
}

struct Buffer {
    int32_t id;
    uintptr_t token;
};
struct Pair {
    Buffer color, depth;
};

Pair buffers(RenderTexture* rt) {
    intptr_t ptr = intptr_t(rt);
    Pair result{};
    if (modern) {
        using Get = void (*)(intptr_t, Buffer*);
        icall<Get>("UnityEngine.RenderTexture::GetColorBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)")(
            ptr, &result.color);
        icall<Get>("UnityEngine.RenderTexture::GetDepthBuffer_Injected(System.IntPtr,UnityEngine.RenderBuffer&)")(
            ptr, &result.depth);
    } else {
        using Get = void (*)(Il2CppObject*, Buffer*);
        auto* obj = reinterpret_cast<Il2CppObject*>(&ptr);
        icall<Get>("UnityEngine.RenderTexture::GetColorBuffer_Injected(UnityEngine.RenderBuffer&)")(obj, &result.color);
        icall<Get>("UnityEngine.RenderTexture::GetDepthBuffer_Injected(UnityEngine.RenderBuffer&)")(obj, &result.depth);
    }
    return result;
}

void render_buffers() {
    auto set = icall<void (*)(const Buffer*, const Buffer*, int32_t, int32_t, int32_t)>(
        "UnityEngine.Graphics::Internal_SetRTSimple_Injected(UnityEngine.RenderBuffer&,UnityEngine.RenderBuffer&,System.Int32,UnityEngine.CubemapFace,System.Int32)");
    auto screen = icall<void (*)()>("UnityEngine.Graphics::Internal_SetNullRT()");
    auto clear = icall<void (*)(bool, bool, const Color*, float)>(
        "UnityEngine.GL::GLClear_Injected(System.Boolean,System.Boolean,UnityEngine.Color&,System.Single)");
    RenderTexture a;
    a.width = 8;
    a.height = 4;
    a.depth_format = fmt::D24_UNorm_S8_UInt;
    auto temporary = [] { return get_temporary(4, 8, fmt::R8G8B8A8_UNorm, fmt::None, 1, 1, 0, 2, 1); };
    auto* b = temporary();
    const auto defaults = [](const RenderTexture& rt, int aniso) {
        return rt.wrap_u == 1 && rt.wrap_v == 1 && rt.filter == 1 && rt.aniso == aniso && rt.mip_bias == 0;
    };
    check(defaults(a, 1), "new render target clamps both axes");
    check(defaults(*b, 0), "temporary clamps and opts out of forced anisotropy");
    a.wrap_u = a.wrap_v = 0;
    a.filter = 0;
    Pair first = buffers(&a), second = buffers(b);
    check(first.color.id == a.instance_id && first.depth.id == a.instance_id &&
              first.color.token && first.depth.token && first.color.token != first.depth.token,
          "pair identifies one owner and distinct attachments");
    const Color red{1, 0, 0, 1}, green{0, 1, 0, 1};
    set(&first.color, &first.depth, 0, -1, 0);
    check(active_target() == &a && pixel_viewport().width == 8 && pixel_viewport().height == 4, "first viewport");
    clear(false, true, &red, 1);
    set(&second.color, &second.depth, 0, -1, 0);
    check(active_target() == b && !b->depth && pixel_viewport().width == 4 && pixel_viewport().height == 8,
          "depthless target and viewport");
    clear(false, true, &green, 1);

    Texture2D readback;
    readback.reinitialize(2, 1, false, 0);
    auto read = icall<void (*)(Il2CppObject*, const Rect*, int32_t, int32_t, bool)>(
        "UnityEngine.Texture2D::ReadPixelsImpl_Injected(UnityEngine.Rect&,System.Int32,System.Int32,System.Boolean)");
    intptr_t ptr = reinterpret_cast<intptr_t>(&readback);
    const Rect sample{2, 3, 1, 1};
    read(reinterpret_cast<Il2CppObject*>(&ptr), &sample, 1, 0, false);
    check(readback.pixels[1] == 0 && readback.pixels[5] == 255, "direct ReadPixels copies a sample at the offset");

    Pair empty = buffers(nullptr);
    check(!empty.color.id && !empty.color.token && !empty.depth.id && !empty.depth.token, "missing owner");
    set(&empty.color, &empty.depth, 0, -1, 0);
    set(&first.color, &second.depth, 0, -1, 0);
    set(&first.depth, &first.color, 0, -1, 0);
    set(&first.color, &first.depth, 1, -1, 0);
    set(&first.color, &first.depth, 0, 0, 0);
    set(&first.color, &first.depth, 0, -1, 1);
    a.dimension = 3;
    set(&first.color, &first.depth, 0, -1, 0);
    a.dimension = 2;
    a.msaa = 4;
    set(&first.color, &first.depth, 0, -1, 0);
    a.msaa = 1;
    check(active_target() == b && pixel_viewport().height == 8, "unsupported selections leave the target unchanged");
    screen();
    int w, h;
    device()->backbuffer_size(w, h);
    check(!active_target() && pixel_viewport().width == w && pixel_viewport().height == h, "restore screen viewport");
    std::vector<uint8_t> px;
    const Color blue{0, 0, 1, 1};
    clear(false, true, &blue, 1);
    check(read_back(nullptr, 0, 0, 1, 1, px) && px.size() == 4 && px[2] == 255, "clear reaches screen");
    check(read_back(&a, 0, 0, 1, 1, px) && px == std::vector<uint8_t>{255, 0, 0, 255}, "first clear survives");
    check(read_back(b, 0, 0, 1, 1, px) && px == std::vector<uint8_t>{0, 255, 0, 255}, "second clear reaches target");

    icall<void (*)(intptr_t)>("UnityEngine.RenderTexture::Release_Injected(System.IntPtr)")(intptr_t(&a));
    set(&first.color, &first.depth, 0, -1, 0);
    check(!active_target() && !a.is_created(), "old pair cannot resurrect a released target");
    Pair fresh = buffers(&a);
    check(a.wrap_u == 0 && a.wrap_v == 0 && a.filter == 0, "release and recreation keep explicit sampling");
    set(&first.color, &first.depth, 0, -1, 0);
    check(!active_target(), "old pair stays invalid after recreation");
    a.width = 16;
    check(a.create(), "resize replaces attachments");
    set(&fresh.color, &fresh.depth, 0, -1, 0);
    check(!active_target(), "old pair rejected after resize");
    fresh = buffers(&a);
    set(&fresh.color, &fresh.depth, 0, -1, 0);
    check(active_target() == &a && a.is_created(), "new pair can bind again");
    b->wrap_u = 2;
    b->wrap_v = 0;
    b->filter = 0;
    b->aniso = 4;
    b->mip_bias = 0.5f;
    release_temporary(b);
    set(&second.color, &second.depth, 0, -1, 0);
    check(active_target() == &a, "returned temporary rejected");
    check(temporary() == b, "same temporary checked out again");
    check(defaults(*b, 0), "checkout resets both wrap axes, filter, anisotropy and mip bias");
    Pair reused = buffers(b);
    set(&second.color, &second.depth, 0, -1, 0);
    check(active_target() == &a, "old pair rejected after pool reuse");
    set(&reused.color, &reused.depth, 0, -1, 0);
    check(active_target() == b, "new pair accepted after pool reuse");
    delete b;
    set(&reused.color, &reused.depth, 0, -1, 0);
    check(!active_target(), "destroyed target unbound and stale pair rejected");
    check(set_instance_id(&a, reused.color.id), "reuse the destroyed target's instance ID");
    set(&reused.color, &reused.depth, 0, -1, 0);
    check(!active_target(), "instance ID reuse cannot revive stale buffers");
}
}  // namespace

int main(int argc, char**) {
    modern = argc > 1;
    install_runtime();
    formats();
    anisotropy();
    sampling_state_generation();
    pixels();
    targets();
    render_buffers();
    return failures ? 1 : 0;
}
