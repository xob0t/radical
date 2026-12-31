// RenderTexture.graphicsFormat (GetColorFormat) of pooled temporaries, the kind camera targets are, and
// SystemInfo.graphicsUVStartsAtTop, linked against the whole runtime with no device.
#include <cstdint>
#include <cstdio>

#include "render/formats.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

}  // namespace

RADICAL_TEST_MAIN() {
    auto color_format = icall<int32_t (*)(intptr_t, bool)>(
        "UnityEngine.RenderTexture::GetColorFormat_Injected(System.IntPtr,System.Boolean)");
    auto uv_top = icall<bool (*)()>("UnityEngine.SystemInfo::GetGraphicsUVStartsAtTop()");
    if (!color_format || !uv_top) return 1;
    // As the renderer makes a camera's target: a pooled colour + depth temporary.
    render::RenderTexture* rt =
        render::get_temporary(64, 32, render::fmt::R8G8B8A8_UNorm, render::fmt::D24_UNorm_S8_UInt, 1, 1, 0, 2, 1);
    expect(rt && color_format(intptr_t(rt), true) == render::fmt::R8G8B8A8_UNorm,
           "a pooled target's GetColorFormat is its colour format (not None, which reads as Depth)");
    render::RenderTexture* hdr =
        render::get_temporary(16, 16, render::fmt::R16G16B16A16_SFloat, 0, 1, 1, 0, 2, 1);
    expect(hdr && color_format(intptr_t(hdr), true) == render::fmt::R16G16B16A16_SFloat, "an HDR temporary's format");
    // Texture.texelSize: (1 / width, 1 / height), which uGUI's RawImage multiplies its UVs by.
    auto texel_size = icall<void (*)(intptr_t, Vector2*)>(
        "UnityEngine.Texture::get_texelSize_Injected(System.IntPtr,UnityEngine.Vector2&)");
    if (texel_size && rt) {
        Vector2 ts{0, 0};
        texel_size(intptr_t(rt), &ts);
        expect(ts.x == 1.0f / 64.0f && ts.y == 1.0f / 32.0f, "Texture.texelSize of a 64x32 target is (1/64, 1/32)");
    }
    // RenderTexture.IsCreated / Release / Create.
    auto is_created = icall<bool (*)(intptr_t)>("UnityEngine.RenderTexture::IsCreated_Injected(System.IntPtr)");
    auto release = icall<void (*)(intptr_t)>("UnityEngine.RenderTexture::Release_Injected(System.IntPtr)");
    auto create = icall<bool (*)(intptr_t)>("UnityEngine.RenderTexture::Create_Injected(System.IntPtr)");
    if (is_created && release && create) {
        auto* own = new render::RenderTexture();
        own->width = 8;
        own->height = 8;
        expect(!is_created(intptr_t(own)), "a new RenderTexture isn't created");
        expect(create(intptr_t(own)) && is_created(intptr_t(own)), "Create makes it created");
        release(intptr_t(own));
        expect(!is_created(intptr_t(own)), "Release: not created any more");
        expect(create(intptr_t(own)) && is_created(intptr_t(own)), "and Create brings it back");
    }
    render::release_temporary(rt);
    render::release_temporary(hdr);
    expect(uv_top(), "SystemInfo.graphicsUVStartsAtTop: true (the Direct3D convention every backend draws in)");
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
