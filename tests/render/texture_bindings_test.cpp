// Exercise both texture binding ABIs with synthetic managed wrappers, arrays and descriptor metadata.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "render/formats.h"
#include "render/objects.h"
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
}  // namespace

int main(int argc, char**) {
    modern = argc > 1;
    install_runtime();
    formats();
    pixels();
    targets();
    return failures ? 1 : 0;
}
