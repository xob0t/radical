// Exercise both texture binding ABIs with synthetic managed wrappers, arrays and descriptor metadata.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "render/formats.h"
#include "render/image.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "gfx/d3d11/hlsl.h"

namespace {
std::atomic<bool> g_count_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};
std::atomic<uint64_t> g_delete_count{0};
}  // namespace

void* operator new(size_t n) {
    if (g_count_allocs.load(std::memory_order_relaxed)) g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void* p) noexcept {
    if (p) g_delete_count.fetch_add(1, std::memory_order_relaxed);
    std::free(p);
}
void operator delete(void* p, size_t) noexcept {
    if (p) g_delete_count.fetch_add(1, std::memory_order_relaxed);
    std::free(p);
}

namespace {
using namespace radical;
using namespace radical::render;

bool modern = false;
int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) std::printf("FAIL: %s\n", what), ++failures;
}

bool nearf(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }
bool near_color(Color a, Color b, float eps = 1e-5f) {
    return nearf(a.r, b.r, eps) && nearf(a.g, b.g, eps) && nearf(a.b, b.b, eps) && nearf(a.a, b.a, eps);
}

struct ScopedZeroAllocCheck {
    const char* what;
    ScopedZeroAllocCheck(const char* w) : what(w) {
        g_alloc_count.store(0, std::memory_order_relaxed);
        g_count_allocs.store(true, std::memory_order_relaxed);
    }
    ~ScopedZeroAllocCheck() {
        g_count_allocs.store(false, std::memory_order_relaxed);
        const uint64_t n = g_alloc_count.load(std::memory_order_relaxed);
        if (n != 0) {
            std::printf("FAIL: %s (expected 0 heap allocs, got %llu)\n", what, (unsigned long long)n);
            ++failures;
        }
    }
};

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
struct SyntheticArray {
    uint32_t length = 0;
    uint8_t* data = nullptr;
};
std::vector<uint8_t> array_backing(160u * 48u * sizeof(Color));
SyntheticArray array_result{};
intptr_t temporary_wrapper;
Il2CppObject* handle_target;

void install_runtime() {
    using namespace il2cpp;
    il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** field, void* value) { *field = value; };
    il2cpp_object_get_class = [](Il2CppObject*) { return managed::classes.object; };
    il2cpp_object_new = [](const Il2CppClass*) { return reinterpret_cast<Il2CppObject*>(&temporary_wrapper); };
    il2cpp_array_new = [](Il2CppClass*, uintptr_t n) -> Il2CppArray* {
        const size_t need = size_t(n) * sizeof(Color);
        if (need > array_backing.size()) array_backing.resize(need);
        array_result.length = uint32_t(n);
        array_result.data = array_backing.data();
        return reinterpret_cast<Il2CppArray*>(&array_result);
    };
    il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<SyntheticArray*>(a)->length; };
    il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<SyntheticArray*>(a)->data; };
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

void volume_pixels() {
    intptr_t ptr = 0;
    auto* wrapper = reinterpret_cast<Il2CppObject*>(&ptr);
    auto create = icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, intptr_t)>(
        "UnityEngine.Texture3D::Internal_CreateImpl(UnityEngine.Texture3D,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)");
    auto readable = icall<bool (*)(Il2CppObject*)>("UnityEngine.Texture::get_isReadable()");
    auto volume_readable = icall<bool (*)(Il2CppObject*)>("UnityEngine.Texture3D::get_isReadable()");
    auto set = icall<void (*)(Il2CppObject*, Il2CppArray*, int32_t)>("UnityEngine.Texture3D::SetPixels(UnityEngine.Color[],System.Int32)");
    auto pixel = icall<void (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, const Color*)>(
        "UnityEngine.Texture3D::SetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
    auto apply = icall<void (*)(Il2CppObject*, bool, bool)>("UnityEngine.Texture3D::ApplyImpl(System.Boolean,System.Boolean)");
    check(!create(wrapper, -1, 2, 2, 1, fmt::A8_UNorm, 0, 0) && !ptr, "reject invalid volume width");
    check(create(wrapper, 2, 2, 2, 1, fmt::A8_UNorm, 0, 0) && ptr, "create 2x2x2 Alpha8 volume");
    if (!ptr) return;
    std::unique_ptr<Texture> volume(object_cast<Texture>(ptr));
    check(readable(wrapper) && volume_readable(wrapper), "Texture and Texture3D report readable");
    Color colors[8]{};
    for (int i = 0; i < 8; ++i) colors[i] = Color{1, 0, 0, float(16 + 30 * i) / 255};
    SyntheticArray array{8, reinterpret_cast<uint8_t*>(colors)};
    set(wrapper, reinterpret_cast<Il2CppArray*>(&array), 0);
    check(!volume->gpu(), "SetPixels stages CPU data");
    apply(wrapper, true, false);
    auto* tex = volume->gpu();
    check(tex && tex == volume->resident_gpu() && readable(wrapper), "Apply publishes a readable volume");
    if (!tex) return;
    const auto id = tex->alloc_id;
    const Color new_pixel{0, 0, 0, 1};
    pixel(wrapper, 0, 0, 1, 1, &new_pixel);
    check(volume->gpu()->alloc_id == id, "single voxel edit waits for Apply");
    apply(wrapper, false, true);
    check(!readable(wrapper) && !volume_readable(wrapper) && volume->gpu() && volume->gpu()->alloc_id != id,
          "discard removes CPU access and retains updated volume");
#ifdef _WIN32
    auto* dev = device();
    auto vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex,
        "float4 main(uint id:SV_VertexID):SV_Position {"
        "return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0.5, 1);}");
    auto ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment,
        "Texture3D tex:register(t0); SamplerState samp:register(s0);"
        "float4 main():SV_Target {return float4("
        "tex.SampleLevel(samp, float3(.75,.25,.25),0).a,"
        "tex.SampleLevel(samp, float3(.25,.75,.75),0).a,"
        "tex.SampleLevel(samp, float3(.75,.75,1.25),0).a, 1);}");
    auto target = dev->create_texture({4, 4, 1, gfx::Format::RGBA8, true});
    check(vs && ps && target, "compile 3D sampler and make target");
    if (!vs || !ps || !target) return;
    dev->set_render_target(target.get(), nullptr);
    dev->set_viewport({0, 0, 4, 4});
    dev->set_texture(gfx::Stage::Fragment, 0, volume->gpu());
    gfx::DrawCall draw;
    draw.vs = vs.get();
    draw.ps = ps.get();
    draw.index_count = 3;
    draw.state.ztest = 8;
    draw.state.zwrite = false;
    draw.state.cull = 0;
    auto sample = [&](int blue) {
        dev->set_sampler(gfx::Stage::Fragment, 0, volume->sampler());
        dev->draw(draw);
        std::vector<uint8_t> px;
        return dev->read_pixels(target.get(), 2, 2, 1, 1, px) && px.size() == 4 &&
               px[0] == 46 && px[1] == 255 && px[2] == blue;
    };
    check(sample(106), "Alpha8 sampling preserves XYZ ordering, voxel edit and default W repeat");
    icall<void (*)(Il2CppObject*, int)>("UnityEngine.Texture::set_wrapModeW(UnityEngine.TextureWrapMode)")(wrapper, 1);
    check(sample(226), "W clamp selects final slice and invalidates the sampler cache");
    dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
    dev->set_render_target(nullptr, nullptr);
#endif
}

void volume_unsupported_device() {
    struct NoVolumeDevice final : gfx::Device {
        std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc&, const void*, size_t) override {
            return nullptr;
        }
        void update_texture(gfx::Texture*, int, const void*, size_t) override {}
        void generate_mips(gfx::Texture*) override {}
        std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*, gfx::BufferUsage) override {
            return nullptr;
        }
        bool update_buffer(gfx::Buffer*, const void*, size_t) override { return false; }
        bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return false; }
        uint64_t insert_fence() override { return 1; }
        bool fence_done(uint64_t) override { return true; }
        std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                     const gfx::ProgramLayout*) override {
            return nullptr;
        }
        void set_render_target(gfx::Texture*, gfx::Texture*) override {}
        void target_size(int& w, int& h) const override { w = 4; h = 4; }
        void set_viewport(const gfx::Viewport&) override {}
        void set_scissor(const gfx::Viewport&) override {}
        void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
        void set_constants(gfx::Stage, int, const void*, size_t) override {}
        void set_texture(gfx::Stage, int, gfx::Texture*) override {}
        void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
        void draw(const gfx::DrawCall&) override {}
        void backbuffer_size(int& w, int& h) const override { w = 4; h = 4; }
        void resize(int, int) override {}
        void present(int) override {}
        bool pump_events() override { return true; }
        bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
        void copy_texture(gfx::Texture*, gfx::Texture*) override {}
    };
    NoVolumeDevice no_vol_dev;
    set_device_for_test(&no_vol_dev);
    struct RestoreDev {
        ~RestoreDev() { set_device_for_test(nullptr); }
    } restore;

    intptr_t ptr = 0;
    auto* wrapper = reinterpret_cast<Il2CppObject*>(&ptr);
    auto create = icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, intptr_t)>(
        "UnityEngine.Texture3D::Internal_CreateImpl(UnityEngine.Texture3D,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)");
    auto readable = icall<bool (*)(Il2CppObject*)>("UnityEngine.Texture::get_isReadable()");
    auto volume_readable = icall<bool (*)(Il2CppObject*)>("UnityEngine.Texture3D::get_isReadable()");
    auto set = icall<void (*)(Il2CppObject*, Il2CppArray*, int32_t)>("UnityEngine.Texture3D::SetPixels(UnityEngine.Color[],System.Int32)");
    auto apply = icall<void (*)(Il2CppObject*, bool, bool)>("UnityEngine.Texture3D::ApplyImpl(System.Boolean,System.Boolean)");

    check(create(wrapper, 4, 4, 4, 1, fmt::R8G8B8A8_UNorm, 0, 0) && ptr, "create 4x4x4 volume on unsupported device");
    if (!ptr) return;
    std::unique_ptr<Texture> volume(object_cast<Texture>(ptr));
    std::vector<Color> colors(64, Color{0.25f, 0.5f, 0.75f, 1.0f});
    SyntheticArray array{64, reinterpret_cast<uint8_t*>(colors.data())};
    set(wrapper, reinterpret_cast<Il2CppArray*>(&array), 0);
    apply(wrapper, true, false);
    check(!volume->gpu() && readable(wrapper) && volume_readable(wrapper),
          "unsupported device Apply(discard=false) keeps CPU copy readable");

    const uint64_t deletes_before = g_delete_count.load(std::memory_order_relaxed);
    apply(wrapper, false, true);
    const uint64_t deletes_after = g_delete_count.load(std::memory_order_relaxed);
    check(!volume->gpu() && !readable(wrapper) && !volume_readable(wrapper) && deletes_after > deletes_before,
          "unsupported device Apply(discard=true) clears readability and frees CPU pixel buffer");
    {
        ScopedZeroAllocCheck zc("SetPixels/Apply after discard on unsupported device allocates nothing");
        set(wrapper, reinterpret_cast<Il2CppArray*>(&array), 0);
        apply(wrapper, false, false);
    }
    check(!readable(wrapper) && !volume_readable(wrapper), "discarded volume stays non-readable");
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
    SyntheticArray colors_arr{2, reinterpret_cast<uint8_t*>(colors.values)};
    set(obj, 1, 1, 2, 1, reinterpret_cast<Il2CppArray*>(&colors_arr), 0, 0);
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
    SyntheticArray data_arr{2, reinterpret_cast<uint8_t*>(data.values)};
    set(obj, 1, 0, 1, 2, reinterpret_cast<Il2CppArray*>(&data_arr), 0, 0);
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
    auto* column = reinterpret_cast<SyntheticArray*>(region(obj, 1, 0, 1, 2, 0));
    auto* col_vals = column ? reinterpret_cast<const Color*>(column->data) : nullptr;
    check(column && column->length == 2 && col_vals[0].b == c.b && col_vals[1].r == c.r,
          "direct column read uses the texture row stride");
    std::vector<uint8_t> bytes;
    check(tex->read_rgba8(1, 0, 1, 1, bytes) && bytes == std::vector<uint8_t>({0, 1, 0, 255}) &&
              tex->pixel_format == gfx::Format::RGBA16F, "byte conversion does not discard original data");
    delete tex;
}

void set_pixel_blocks() {
    auto set = icall<void (*)(intptr_t, int, int, int, int, managed::ManagedSpanWrapper*, int, int)>(
        "UnityEngine.Texture2D::SetPixelsImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Int32)");
    std::vector<Color> colors;
    for (int i = 0; i < 255; ++i) {
        const float split = (i + 0.5f) / 255.0f;
        colors.push_back({std::nextafter(split, 0.0f), split, std::nextafter(split, 1.0f), 1.0f - split});
    }
    colors.push_back({-INFINITY, INFINITY, NAN, -0.0f});
    colors.push_back({1.5f, -0.5f, 0.5f, NAN});
    managed::ManagedSpanWrapper span{colors.data(), int32_t(colors.size())};
    auto byte = [](float f) -> uint8_t {
        if (!(f > 0)) return 0;
        return f >= 1 ? 255 : uint8_t(f * 255.0f + 0.5f);
    };
    for (int format : {fmt::tex::RGBA32, fmt::tex::RGB24, fmt::tex::R8, fmt::tex::Alpha8}) {
        Texture2D tex;
        tex.width = span.length;
        tex.height = 1;
        tex.texture_format = format;
        set(reinterpret_cast<intptr_t>(&tex), 0, 0, tex.width, 1, &span, 0, 0);
        std::vector<uint8_t> expected;
        for (const auto& c : colors) {
            if (format == fmt::tex::Alpha8) expected.push_back(byte(c.a));
            else if (format == fmt::tex::R8) expected.push_back(byte(c.r));
            else expected.insert(expected.end(), {byte(c.r), byte(c.g), byte(c.b),
                                                  format == fmt::tex::RGB24 ? uint8_t(255) : byte(c.a)});
        }
        check(tex.pixels == expected, "SetPixels byte boundaries, channel selection, NaN and saturation");
    }

    Texture2D tex;
    tex.reinitialize(7, 4, false, 0);
    auto ptr = reinterpret_cast<intptr_t>(&tex);
    const auto before = tex.pixels;
    tex.dirty = false;
    span.length = 25;
    set(ptr, -2, -1, 10, 4, &span, 1, 0);
    check(!tex.dirty && tex.pixels == before, "SetPixels ignores nonzero mips");
    {
        ScopedZeroAllocCheck no_alloc("SetPixels on existing RGBA8 storage");
        set(ptr, -2, -1, 10, 4, &span, 0, 0);
    }
    auto expected = before;
    // Source row 0 is below the texture. Row 1 covers all 7 columns, row 2 ends after 3.
    size_t offset = 0;
    for (int index : {12, 13, 14, 15, 16, 17, 18, 22, 23, 24}) {
        const auto& c = colors[index];
        const uint8_t rgba[] = {byte(c.r), byte(c.g), byte(c.b), byte(c.a)};
        std::memcpy(expected.data() + offset, rgba, 4);
        offset += 4;
    }
    check(tex.dirty && tex.pixels == expected, "SetPixels clips with source pitch and stops mid-row at span end");
}

void pixel_fast_paths() {
    auto get_pixel = icall<void (*)(intptr_t, int32_t, int32_t, int32_t, int32_t, Color*)>(
        "UnityEngine.Texture2D::GetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
    auto get_pixel_direct = icall<void (*)(Il2CppObject*, int32_t, int32_t, int32_t, Color*)>(
        "UnityEngine.Texture2D::GetPixelImpl_Injected(System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
    auto get_bilinear = icall<void (*)(intptr_t, int32_t, int32_t, float, float, Color*)>(
        "UnityEngine.Texture2D::GetPixelBilinearImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Single,System.Single,UnityEngine.Color&)");
    auto get_bilinear_direct = icall<void (*)(Il2CppObject*, int32_t, float, float, Color*)>(
        "UnityEngine.Texture2D::GetPixelBilinearImpl_Injected(System.Int32,System.Single,System.Single,UnityEngine.Color&)");
    auto get_pixels = icall<Il2CppArray* (*)(intptr_t, int32_t, int32_t, int32_t, int32_t, int32_t)>(
        "UnityEngine.Texture2D::GetPixels_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,System.Int32)");
    auto get_pixels32 = icall<Il2CppArray* (*)(intptr_t, int32_t)>(
        "UnityEngine.Texture2D::GetPixels32_Injected(System.IntPtr,System.Int32)");
    auto get_pixels32_direct = icall<Il2CppArray* (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Texture2D::GetPixels32(System.Int32)");
    auto read_pixels = icall<void (*)(intptr_t, const Rect*, int32_t, int32_t, bool)>(
        "UnityEngine.Texture2D::ReadPixelsImpl_Injected(System.IntPtr,UnityEngine.Rect&,System.Int32,System.Int32,System.Boolean)");
    auto set_active = icall<void (*)(intptr_t)>("UnityEngine.RenderTexture::SetActive_Injected(System.IntPtr)");
    auto clear = icall<void (*)(bool, bool, const Color*, float)>(
        "UnityEngine.GL::GLClear_Injected(System.Boolean,System.Boolean,UnityEngine.Color&,System.Single)");

    // 1. NPOT 160x48 RGBA8: verify exact pixels, OOB clamping, GetPixels/GetPixels32, and zero C-heap allocs.
    {
        constexpr int W = 160, H = 48;
        Texture2D tex;
        tex.name = "npot160x48";
        tex.reinitialize(W, H, false, 0);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t* p = tex.pixels.data() + (size_t(y) * W + x) * 4;
                p[0] = uint8_t((x * 3 + y) & 255);
                p[1] = uint8_t((y * 5 + 17) & 255);
                p[2] = uint8_t(((x ^ y) * 7) & 255);
                p[3] = uint8_t(255 - ((x + y) & 127));
            }
        }
        intptr_t ptr = reinterpret_cast<intptr_t>(&tex);
        auto* obj = reinterpret_cast<Il2CppObject*>(&ptr);
        // Warm up static Il2CppClass* lookups before zero-alloc checks.
        (void)get_pixels(ptr, 0, 0, 1, 1, 0);
        (void)get_pixels32(ptr, 0);

        {
            ScopedZeroAllocCheck no_alloc("GetPixel x 7680 on NPOT 160x48 RGBA8");
            bool all_match = true;
            for (int y = 0; y < H && all_match; ++y) {
                for (int x = 0; x < W; ++x) {
                    Color c{};
                    get_pixel(ptr, 0, 0, x, y, &c);
                    const uint8_t* p = tex.pixels.data() + (size_t(y) * W + x) * 4;
                    if (!near_color(c, {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f})) {
                        all_match = false;
                        break;
                    }
                }
            }
            check(all_match, "GetPixel matches all 7680 pixels of NPOT 160x48 RGBA8");
        }
        // OOB coordinate wrapping under Repeat (default) and clamping under Clamp (injected and direct).
        {
            ScopedZeroAllocCheck no_alloc("GetPixel OOB Repeat wrapping and Clamp clamping");
            Color c_neg{}, c_wrap_max{}, c_hi{}, c_zero{}, c_dir{}, c_corner{};
            get_pixel(ptr, 0, 0, -1, -1, &c_neg);
            get_pixel(ptr, 0, 0, W - 1, H - 1, &c_wrap_max);
            get_pixel(ptr, 0, 0, W, H, &c_hi);
            get_pixel(ptr, 0, 0, 0, 0, &c_zero);
            check(near_color(c_neg, c_wrap_max) && near_color(c_hi, c_zero),
                  "GetPixel wraps negative and oversized coordinates under Repeat");
            tex.wrap_u = tex.wrap_v = 1;  // Clamp
            get_pixel(ptr, 0, 0, -10, -3, &c_neg);
            get_pixel(ptr, 0, 0, W + 5, H + 9, &c_hi);
            get_pixel_direct(obj, 0, W + 100, -1, &c_dir);
            get_pixel(ptr, 0, 0, W - 1, 0, &c_corner);
            check(near_color(c_neg, c_zero) && near_color(c_hi, c_wrap_max) && near_color(c_dir, c_corner),
                  "GetPixel clamps negative and oversized coordinates under Clamp");
            tex.wrap_u = tex.wrap_v = 0;
        }
        // Bulk GetPixels32 and GetPixels with zero C-heap allocs.
        {
            ScopedZeroAllocCheck no_alloc("GetPixels32 on NPOT 160x48 RGBA8");
            auto* arr = reinterpret_cast<SyntheticArray*>(get_pixels32(ptr, 0));
            check(arr && arr->length == uint32_t(W * H) &&
                      std::memcmp(arr->data, tex.pixels.data(), size_t(W) * H * 4) == 0,
                  "GetPixels32 copies NPOT 160x48 RGBA8 bit-exact with zero heap allocs");
            auto* arr_d = reinterpret_cast<SyntheticArray*>(get_pixels32_direct(obj, 0));
            check(arr_d && arr_d->length == uint32_t(W * H) &&
                      std::memcmp(arr_d->data, tex.pixels.data(), size_t(W) * H * 4) == 0,
                  "GetPixels32 direct copies NPOT 160x48 RGBA8 bit-exact");
        }
        {
            ScopedZeroAllocCheck no_alloc("GetPixels sub-rect on NPOT 160x48 RGBA8");
            auto* arr = reinterpret_cast<SyntheticArray*>(get_pixels(ptr, 13, 7, 11, 5, 0));
            bool ok = arr && arr->length == 55;
            if (ok) {
                const auto* got = reinterpret_cast<const Color*>(arr->data);
                for (int r = 0; r < 5 && ok; ++r) {
                    for (int col = 0; col < 11; ++col) {
                        const uint8_t* p = tex.pixels.data() + (size_t(7 + r) * W + (13 + col)) * 4;
                        if (!near_color(got[r * 11 + col],
                                        {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f, p[3] / 255.0f})) {
                            ok = false;
                            break;
                        }
                    }
                }
            }
            check(ok, "GetPixels sub-rect matches exact colors with zero heap allocs");
        }
        // Non-zero mip rejected cleanly.
        {
            Color c{1, 1, 1, 1};
            get_pixel(ptr, 0, 1, 0, 0, &c);
            check(near_color(c, {0, 0, 0, 0}), "GetPixel non-zero mip returns zero color");
            check(get_pixels(ptr, 0, 0, 1, 1, 1) == nullptr, "GetPixels non-zero mip returns null");
            check(get_pixels32(ptr, 1) == nullptr, "GetPixels32 non-zero mip returns null");
            c = {1, 1, 1, 1};
            get_bilinear(ptr, 0, 1, 0.5f, 0.5f, &c);
            check(near_color(c, {0, 0, 0, 0}), "GetPixelBilinear non-zero mip returns zero color");
        }
    }

    // 2. Uncompressed CPU formats: RGB24 (decoded -> RGBA8), ARGB32 (decoded -> RGBA8), BGRA32 (BGRA8),
    //    R8, Alpha8 (A8), RG16 (RG8), RGBAFloat (RGBA32F).
    {
        auto test_decoded = [&](int32_t tf, const std::vector<uint8_t>& raw, Color expect0, Color expect1,
                                const char* label) {
            Texture2D tex;
            tex.width = 2;
            tex.height = 1;
            tex.texture_format = tf;
            tex.readable = true;
            tex.source_loaded = true;
            check(fmt::decode(tf, 2, 1, 1, raw.data(), raw.size(), tex.pixel_format, tex.pixels), label);
            intptr_t ptr = reinterpret_cast<intptr_t>(&tex);
            ScopedZeroAllocCheck no_alloc(label);
            Color c0{}, c1{};
            get_pixel(ptr, 0, 0, 0, 0, &c0);
            get_pixel(ptr, 0, 0, 1, 0, &c1);
            check(near_color(c0, expect0, 1e-4f) && near_color(c1, expect1, 1e-4f), label);
            auto* arr = reinterpret_cast<SyntheticArray*>(get_pixels(ptr, 0, 0, 2, 1, 0));
            const auto* got = arr ? reinterpret_cast<const Color*>(arr->data) : nullptr;
            check(arr && arr->length == 2 && near_color(got[0], expect0, 1e-4f) && near_color(got[1], expect1, 1e-4f),
                  label);
            auto* arr32 = reinterpret_cast<SyntheticArray*>(get_pixels32(ptr, 0));
            auto u8 = [](float f) { return uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
            const uint8_t want32[8] = {u8(expect0.r), u8(expect0.g), u8(expect0.b), u8(expect0.a),
                                       u8(expect1.r), u8(expect1.g), u8(expect1.b), u8(expect1.a)};
            check(arr32 && arr32->length == 2 && std::memcmp(arr32->data, want32, 8) == 0, label);
        };
        test_decoded(fmt::tex::RGB24, {10, 20, 30, 200, 100, 50},
                     {10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 1.0f},
                     {200 / 255.0f, 100 / 255.0f, 50 / 255.0f, 1.0f}, "RGB24 GetPixel/GetPixels/GetPixels32");
        test_decoded(fmt::tex::ARGB32, {64, 10, 20, 30, 192, 200, 100, 50},
                     {10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 64 / 255.0f},
                     {200 / 255.0f, 100 / 255.0f, 50 / 255.0f, 192 / 255.0f}, "ARGB32 GetPixel/GetPixels/GetPixels32");
        test_decoded(fmt::tex::BGRA32, {30, 20, 10, 64, 50, 100, 200, 192},
                     {10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 64 / 255.0f},
                     {200 / 255.0f, 100 / 255.0f, 50 / 255.0f, 192 / 255.0f}, "BGRA32 GetPixel/GetPixels/GetPixels32");
        test_decoded(fmt::tex::R8, {51, 204}, {51 / 255.0f, 1.0f, 1.0f, 1.0f}, {204 / 255.0f, 1.0f, 1.0f, 1.0f},
                     "R8 GetPixel/GetPixels/GetPixels32");
        test_decoded(fmt::tex::Alpha8, {85, 170}, {1.0f, 1.0f, 1.0f, 85 / 255.0f}, {1.0f, 1.0f, 1.0f, 170 / 255.0f},
                     "Alpha8 GetPixel/GetPixels/GetPixels32");
        test_decoded(fmt::tex::RG16, {12, 34, 56, 78}, {12 / 255.0f, 34 / 255.0f, 0.0f, 1.0f},
                     {56 / 255.0f, 78 / 255.0f, 0.0f, 1.0f}, "RG16 GetPixel/GetPixels/GetPixels32");
        std::vector<uint8_t> f32(32);
        const float fp[8] = {0.25f, 0.5f, 0.75f, 1.0f, 1.5f, -0.25f, 0.0f, 0.5f};
        std::memcpy(f32.data(), fp, sizeof fp);
        test_decoded(fmt::tex::RGBAFloat, f32, {0.25f, 0.5f, 0.75f, 1.0f}, {1.5f, -0.25f, 0.0f, 0.5f},
                     "RGBAFloat GetPixel/GetPixels/GetPixels32");
    }

    // 3. GetPixelBilinear: Unity's (u*w, v*h) sampling, 50/50 blend, Clamp vs Repeat wrap modes, zero heap allocs.
    {
        Texture2D tex;
        tex.reinitialize(2, 2, false, 0);
        // (0,0)=red, (1,0)=green, (0,1)=blue, (1,1)=white
        const uint8_t px[16] = {
            255, 0, 0, 255,   0, 255, 0, 255,
            0, 0, 255, 255,   255, 255, 255, 255,
        };
        std::memcpy(tex.pixels.data(), px, sizeof px);
        intptr_t ptr = reinterpret_cast<intptr_t>(&tex);
        auto* obj = reinterpret_cast<Il2CppObject*>(&ptr);
        {
            ScopedZeroAllocCheck no_alloc("GetPixelBilinear RGBA8");
            Color c{};
            tex.wrap_u = tex.wrap_v = 1;  // Clamp
            get_bilinear(ptr, 0, 0, 0.0f, 0.0f, &c);
            check(near_color(c, {1, 0, 0, 1}), "GetPixelBilinear texel (0,0)");
            get_bilinear(ptr, 0, 0, 0.5f, 0.0f, &c);
            check(near_color(c, {0, 1, 0, 1}), "GetPixelBilinear texel (1,0)");
            get_bilinear(ptr, 0, 0, 0.25f, 0.25f, &c);
            check(near_color(c, {0.5f, 0.5f, 0.5f, 1.0f}), "GetPixelBilinear 2x2 center average");
            get_bilinear(ptr, 0, 0, 1.0f, 1.0f, &c);
            check(near_color(c, {1, 1, 1, 1}), "GetPixelBilinear Clamp at (1,1)");
            tex.wrap_u = tex.wrap_v = 0;  // Repeat
            get_bilinear_direct(obj, 0, 0.75f, 0.0f, &c);
            check(near_color(c, {0.5f, 0.5f, 0.0f, 1.0f}), "GetPixelBilinear Repeat wraps x across seam");
        }
    }

    // 3b. Per-axis wrapModeU/V/W icalls and OOB SetPixel wrapping/clamping.
    {
        auto set_wu = icall<void (*)(intptr_t, int32_t)>("UnityEngine.Texture::set_wrapModeU_Injected(System.IntPtr,UnityEngine.TextureWrapMode)");
        auto get_wu = icall<int32_t (*)(intptr_t)>("UnityEngine.Texture::get_wrapModeU_Injected(System.IntPtr)");
        auto set_wv = icall<void (*)(intptr_t, int32_t)>("UnityEngine.Texture::set_wrapModeV_Injected(System.IntPtr,UnityEngine.TextureWrapMode)");
        auto get_wv = icall<int32_t (*)(intptr_t)>("UnityEngine.Texture::get_wrapModeV_Injected(System.IntPtr)");
        auto set_ww = icall<void (*)(intptr_t, int32_t)>("UnityEngine.Texture::set_wrapModeW_Injected(System.IntPtr,UnityEngine.TextureWrapMode)");
        auto get_ww = icall<int32_t (*)(intptr_t)>("UnityEngine.Texture::get_wrapModeW_Injected(System.IntPtr)");
        auto set_px = icall<void (*)(intptr_t, int32_t, int32_t, int32_t, int32_t, const Color*)>(
            "UnityEngine.Texture2D::SetPixelImpl_Injected(System.IntPtr,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Color&)");
        Texture2D tex;
        tex.reinitialize(4, 2, false, 0);
        intptr_t ptr = reinterpret_cast<intptr_t>(&tex);
        set_wu(ptr, 0);
        set_wv(ptr, 1);
        set_ww(ptr, 2);
        check(get_wu(ptr) == 0 && get_wv(ptr) == 1 && get_ww(ptr) == 2, "wrapModeU/V/W round trip independently");
        const Color red{1, 0, 0, 1};
        set_px(ptr, 0, 0, -1, -5, &red);  // u wraps to 3, v clamps to 0
        Color got{};
        get_pixel(ptr, 0, 0, 3, 0, &got);
        check(near_color(got, red), "SetPixel wraps Repeat U and clamps Clamp V");
    }

    // 4. ReadPixels -> GetPixel / GetPixels32 / GetPixels equivalence on an NPOT 160x48 RenderTexture.
    {
        constexpr int W = 160, H = 48;
        RenderTexture rt;
        rt.width = W;
        rt.height = H;
        rt.color_format = fmt::R8G8B8A8_UNorm;
        rt.depth_format = fmt::None;
        check(rt.create(), "create 160x48 RenderTexture for ReadPixels");
        set_active(reinterpret_cast<intptr_t>(&rt));
        const Color fill{120 / 255.0f, 60 / 255.0f, 200 / 255.0f, 1.0f};
        clear(false, true, &fill, 1.0f);

        Texture2D dst;
        dst.reinitialize(W, H, false, 0);
        const intptr_t dptr = reinterpret_cast<intptr_t>(&dst);
        const Rect src_rect{0, 0, float(W), float(H)};
        read_pixels(dptr, &src_rect, 0, 0, false);
        set_active(0);

        auto* arr32 = reinterpret_cast<SyntheticArray*>(get_pixels32(dptr, 0));
        check(arr32 && arr32->length == uint32_t(W * H), "ReadPixels -> GetPixels32 returns 160x48 pixels");
        std::vector<uint8_t> copy32(arr32->data, arr32->data + size_t(W) * H * 4);
        auto* arr_c = reinterpret_cast<SyntheticArray*>(get_pixels(dptr, 0, 0, W, H, 0));
        check(arr_c && arr_c->length == uint32_t(W * H), "ReadPixels -> GetPixels returns 160x48 pixels");
        const auto* got_c = reinterpret_cast<const Color*>(arr_c->data);
        bool equiv = true;
        {
            ScopedZeroAllocCheck no_alloc("ReadPixels -> GetPixel x 7680 equivalence");
            for (int y = 0; y < H && equiv; ++y) {
                for (int x = 0; x < W; ++x) {
                    const size_t i = size_t(y) * W + x;
                    Color gp{};
                    get_pixel(dptr, 0, 0, x, y, &gp);
                    const uint8_t* p32 = copy32.data() + i * 4;
                    const Color from32{p32[0] / 255.0f, p32[1] / 255.0f, p32[2] / 255.0f, p32[3] / 255.0f};
                    if (!near_color(gp, from32) || !near_color(gp, got_c[i]) ||
                        !near_color(gp, fill, 1.5f / 255.0f)) {
                        equiv = false;
                        break;
                    }
                }
            }
        }
        check(equiv, "ReadPixels -> GetPixel, GetPixels32, and GetPixels agree on 160x48 RT");
    }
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

void u2020_texture_and_image_conversion() {
    // GraphicsFormatUtility::IsCompressedTextureFormat
    auto is_comp = icall<bool (*)(int32_t)>(
        "UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCompressedTextureFormat(UnityEngine.TextureFormat)");
    check(!is_comp(fmt::tex::RGBA32) && !is_comp(fmt::tex::RGB24) && !is_comp(fmt::tex::Alpha8),
          "uncompressed TextureFormats report false");
    check(is_comp(fmt::tex::DXT1) && is_comp(fmt::tex::DXT5) && is_comp(fmt::tex::BC7) && is_comp(48),
          "compressed TextureFormats (DXT1/DXT5/BC7/ASTC) report true");

    // Texture2D::GetRawTextureData / LoadRawTextureDataImplArray & ImageConversion::EncodeToPNG / EncodeToJPG
    auto get_raw = icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Texture2D::GetRawTextureData()");
    auto load_raw = icall<bool (*)(Il2CppObject*, Il2CppArray*)>(
        "UnityEngine.Texture2D::LoadRawTextureDataImplArray(System.Byte[])");
    auto encode_png = icall<Il2CppArray* (*)(Il2CppObject*)>(
        "UnityEngine.ImageConversion::EncodeToPNG(UnityEngine.Texture2D)");
    auto encode_jpg = icall<Il2CppArray* (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.ImageConversion::EncodeToJPG(UnityEngine.Texture2D,System.Int32)");

    Texture2D src;
    src.reinitialize(4, 4, false, 0);
    // Distinct bottom row (y=0: red) vs top row (y=3: blue) in Unity bottom-first layout.
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            uint8_t* p = src.pixels.data() + (size_t(y) * 4 + x) * 4;
            p[0] = y < 2 ? 255 : 0;
            p[1] = uint8_t(x * 60);
            p[2] = y >= 2 ? 255 : 0;
            p[3] = 255;
        }
    }
    intptr_t src_ptr = reinterpret_cast<intptr_t>(&src);
    auto* src_obj = reinterpret_cast<Il2CppObject*>(&src_ptr);

    auto* raw_arr = reinterpret_cast<SyntheticArray*>(get_raw(src_obj));
    check(raw_arr && raw_arr->length == 64 && std::memcmp(raw_arr->data, src.pixels.data(), 64) == 0,
          "GetRawTextureData returns exact RGBA32 bytes");
    std::vector<uint8_t> saved_raw(raw_arr->data, raw_arr->data + raw_arr->length);

    Texture2D loaded;
    loaded.reinitialize(4, 4, false, 0);
    intptr_t loaded_ptr = reinterpret_cast<intptr_t>(&loaded);
    SyntheticArray raw_in{uint32_t(saved_raw.size()), saved_raw.data()};
    check(load_raw(reinterpret_cast<Il2CppObject*>(&loaded_ptr), reinterpret_cast<Il2CppArray*>(&raw_in)) &&
              loaded.pixels == src.pixels,
          "LoadRawTextureDataImplArray round-trips RGBA32 pixels");

    auto* png_arr = reinterpret_cast<SyntheticArray*>(encode_png(src_obj));
    const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    check(png_arr && png_arr->length > 32 && std::memcmp(png_arr->data, png_sig, 8) == 0,
          "EncodeToPNG produces valid PNG signature");
    std::vector<uint8_t> decoded_png;
    int dw = 0, dh = 0;
    check(image::decode(png_arr->data, png_arr->length, decoded_png, dw, dh, true) && dw == 4 && dh == 4 &&
              decoded_png == src.pixels,
          "EncodeToPNG decodes back to bit-exact bottom-first pixels");

    auto* jpg_arr = reinterpret_cast<SyntheticArray*>(encode_jpg(src_obj, 95));
    check(jpg_arr && jpg_arr->length > 32 && jpg_arr->data[0] == 0xff && jpg_arr->data[1] == 0xd8 &&
              jpg_arr->data[2] == 0xff,
          "EncodeToJPG produces valid JPEG SOI header");
    std::vector<uint8_t> decoded_jpg;
    dw = dh = 0;
    check(image::decode(jpg_arr->data, jpg_arr->length, decoded_jpg, dw, dh, true) && dw == 4 && dh == 4 &&
              decoded_jpg[0] > 180 && decoded_jpg[2] < 80 && decoded_jpg[12 * 4 + 2] > 180 &&
              decoded_jpg[12 * 4 + 0] < 80,
          "EncodeToJPG decodes back with correct orientation and colors");

    // RenderTexture Unity 2020 properties & Texture::GetDimension / mipMapBias
    RenderTexture rt;
    intptr_t rt_ptr = reinterpret_cast<intptr_t>(&rt);
    auto* rt_obj = reinterpret_cast<Il2CppObject*>(&rt_ptr);
    icall<void (*)(Il2CppObject*, bool)>("UnityEngine.RenderTexture::set_useMipMap(System.Boolean)")(rt_obj, true);
    check(icall<bool (*)(Il2CppObject*)>("UnityEngine.RenderTexture::get_useMipMap()")(rt_obj), "RT useMipMap");
    icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RenderTexture::set_antiAliasing(System.Int32)")(rt_obj, 4);
    check(icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RenderTexture::get_antiAliasing()")(rt_obj) == 4, "RT aa");
    icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RenderTexture::set_volumeDepth(System.Int32)")(rt_obj, 8);
    check(icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RenderTexture::get_volumeDepth()")(rt_obj) == 8, "RT volumeDepth");
    icall<void (*)(Il2CppObject*, bool)>("UnityEngine.RenderTexture::set_useDynamicScale(System.Boolean)")(rt_obj, true);
    check(icall<bool (*)(Il2CppObject*)>("UnityEngine.RenderTexture::get_useDynamicScale()")(rt_obj), "RT dynamicScale");
    icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RenderTexture::set_dimension(UnityEngine.Rendering.TextureDimension)")(rt_obj, 3);
    check(icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RenderTexture::get_dimension()")(rt_obj) == 3 &&
              icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Texture::GetDimension()")(rt_obj) == 3,
          "RT dimension matches Texture::GetDimension");
    icall<void (*)(Il2CppObject*, float)>("UnityEngine.Texture::set_mipMapBias(System.Single)")(src_obj, -0.5f);
    check(nearf(src.mip_bias, -0.5f), "Texture::set_mipMapBias stores bias");

    // Cubemap / Texture3D / Texture2DArray / CubemapArray creation & dimensions
    auto get_dim = icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Texture::GetDimension()");
    intptr_t p_t3d = 0, p_t2a = 0, p_cube = 0, p_ca = 0;
    auto* o_t3d = reinterpret_cast<Il2CppObject*>(&p_t3d);
    auto* o_t2a = reinterpret_cast<Il2CppObject*>(&p_t2a);
    auto* o_cube = reinterpret_cast<Il2CppObject*>(&p_cube);
    auto* o_ca = reinterpret_cast<Il2CppObject*>(&p_ca);
    check(icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, intptr_t)>(
              "UnityEngine.Texture3D::Internal_CreateImpl(UnityEngine.Texture3D,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)")(
              o_t3d, 8, 8, 8, 1, fmt::R8G8B8A8_UNorm, 0, 0) &&
              get_dim(o_t3d) == 3,
          "Texture3D created with Tex3D dimension");
    check(icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t)>(
              "UnityEngine.Texture2DArray::Internal_CreateImpl(UnityEngine.Texture2DArray,System.Int32,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags)")(
              o_t2a, 8, 8, 4, 1, fmt::R8G8B8A8_UNorm, 0) &&
              get_dim(o_t2a) == 5 &&
              icall<int32_t (*)()>("UnityEngine.Texture2DArray::get_allSlices()")() == -1,
          "Texture2DArray created with Tex2DArray dimension and allSlices == -1");
    check(icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, intptr_t)>(
              "UnityEngine.Cubemap::Internal_CreateImpl(UnityEngine.Cubemap,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags,System.IntPtr)")(
              o_cube, 16, 1, fmt::R8G8B8A8_UNorm, 0, 0) &&
              get_dim(o_cube) == 4,
          "Cubemap created with Cube dimension");
    check(icall<bool (*)(Il2CppObject*, int32_t, int32_t, int32_t, int32_t, int32_t)>(
              "UnityEngine.CubemapArray::Internal_CreateImpl(UnityEngine.CubemapArray,System.Int32,System.Int32,System.Int32,UnityEngine.Experimental.Rendering.GraphicsFormat,UnityEngine.Experimental.Rendering.TextureCreationFlags)")(
              o_ca, 16, 2, 1, fmt::R8G8B8A8_UNorm, 0) &&
              get_dim(o_ca) == 6,
          "CubemapArray created with CubeArray dimension");
    delete object_from_ptr(p_t3d);
    delete object_from_ptr(p_t2a);
    delete object_from_ptr(p_cube);
    delete object_from_ptr(p_ca);
}
}  // namespace

int main(int argc, char**) {
    modern = argc > 1;
    install_runtime();
    formats();
    anisotropy();
    sampling_state_generation();
    pixels();
    set_pixel_blocks();
    pixel_fast_paths();
    targets();
    render_buffers();
    u2020_texture_and_image_conversion();
    volume_pixels();
    volume_unsupported_device();
    return failures ? 1 : 0;
}
