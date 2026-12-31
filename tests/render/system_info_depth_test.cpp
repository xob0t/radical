// Headless tests for SystemInfo graphics capability icalls, Camera.depthTextureMode, and RAII-scoped
// _CameraDepthTexture binding (render_frame, render_camera_scene, early exits, script preservation, failure retry,
// and destruction safety via forget_texture_in_renderer).
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/caps.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) {
        std::fprintf(stderr, "FAIL: missing icall %s\n", name);
        g_failures++;
    }
    return reinterpret_cast<F>(fn);
}

struct DummyTex : gfx::Texture {};
struct DummyBuf : gfx::Buffer {};
struct DummyProg : gfx::Program {};

class FakeDevice final : public gfx::Device {
public:
    bool fail_create = false;
    int create_attempts = 0;
    int textures_created = 0;
    int render_target_binds = 0;
    int clears = 0;
    std::array<uint8_t, 4> last_pixel{0xAA, 0xAA, 0xAA, 0xAA};
    gfx::TextureDesc last_desc{};

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        create_attempts++;
        if (fail_create) return nullptr;
        textures_created++;
        last_desc = desc;
        auto t = std::make_unique<DummyTex>();
        t->desc = desc;
        return t;
    }
    void update_texture(gfx::Texture*, int level, const void* data, size_t) override {
        if (level == 0 && data) std::memcpy(last_pixel.data(), data, 4);
    }
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void*, gfx::BufferUsage u) override {
        auto b = std::make_unique<DummyBuf>();
        b->kind = k;
        b->size = sz;
        b->usage = u;
        return b;
    }
    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t, const gfx::ProgramLayout*) override {
        return std::make_unique<DummyProg>();
    }
    void set_render_target(gfx::Texture* color, gfx::Texture*) override {
        if (color) render_target_binds++;
    }
    void target_size(int& w, int& h) const override {
        w = 320;
        h = 180;
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override { clears++; }
    void draw(const gfx::DrawCall&) override {}
    void backbuffer_size(int& w, int& h) const override {
        w = 320;
        h = 180;
    }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Camera* make_camera(const char* name, float depth, int32_t depth_mode) {
    auto* go = new GameObject();
    go->name = name;
    go->add_component(new Transform());
    go->set_active_self(true);
    auto* c = new Camera();
    go->add_component(c);
    c->depth = depth;
    c->clear_flags = 4;  // Nothing (keeps clear count clean)
    c->depth_texture_mode = depth_mode;
    return c;
}

void test_system_info_icalls() {
    auto device_type = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetGraphicsDeviceType()");
    auto shader_level = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetGraphicsShaderLevel()");
    auto uv_top = icall<bool (*)()>("UnityEngine.SystemInfo::GetGraphicsUVStartsAtTop()");
    auto reversed_z = icall<bool (*)()>("UnityEngine.SystemInfo::UsesReversedZBuffer()");
    auto supports_rendering = icall<bool (*)()>("UnityEngine.SystemInfo::SupportsRendering()");
    auto npot = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetNPOTSupport()");
    auto max_tex = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetMaxTextureSize()");
    auto max_cube = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetMaxCubemapSize()");
    auto max_rt = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetMaxRenderTextureSize()");
    auto mirror_once = icall<int32_t (*)()>("UnityEngine.SystemInfo::SupportsTextureWrapMirrorOnce()");
    auto hsr = icall<bool (*)()>("UnityEngine.SystemInfo::HasHiddenSurfaceRemovalOnGPU()");
    auto tiled = icall<bool (*)()>("UnityEngine.SystemInfo::HasTiledGPU()");
    auto idx32 = icall<bool (*)()>("UnityEngine.SystemInfo::Supports32bitsIndexBuffer()");
    auto load_store = icall<bool (*)()>("UnityEngine.SystemInfo::UsesLoadStoreActions()");
    auto rt_count = icall<int32_t (*)()>("UnityEngine.SystemInfo::SupportedRenderTargetCount()");
    auto has_rt = icall<bool (*)(int32_t)>("UnityEngine.SystemInfo::HasRenderTextureNative(UnityEngine.RenderTextureFormat)");
    auto blend_rt = icall<bool (*)(int32_t)>(
        "UnityEngine.SystemInfo::SupportsBlendingOnRenderTextureFormatNative(UnityEngine.RenderTextureFormat)");
    auto compute = icall<bool (*)()>("UnityEngine.SystemInfo::SupportsComputeShaders()");
    auto tex3d = icall<bool (*)()>("UnityEngine.SystemInfo::Supports3DTextures()");
    auto copy_tex = icall<int32_t (*)()>("UnityEngine.SystemInfo::GetCopyTextureSupport()");

    if (!device_type || !shader_level || !uv_top || !reversed_z || !supports_rendering || !npot || !max_tex ||
        !max_cube || !max_rt || !mirror_once || !hsr || !tiled || !idx32 || !load_store || !rt_count || !has_rt ||
        !blend_rt || !compute || !tex3d || !copy_tex)
        return;

    const gfx::Caps& c = gfx::caps();
    expect(device_type() == c.device_type && c.device_type == 2, "PC graphicsDeviceType is Direct3D11 (2)");
    expect(shader_level() == c.shader_level && c.shader_level == 50, "PC graphicsShaderLevel is 50");
    expect(uv_top(), "graphicsUVStartsAtTop is true");
    expect(reversed_z() == c.reversed_z && c.reversed_z, "usesReversedZBuffer is true");
    expect(supports_rendering(), "supportsRendering is true");
    expect(npot() == c.npot && c.npot == 2, "PC npotSupport is Full (2)");
    expect(max_tex() == 16384 && max_cube() == 16384 && max_rt() == 16384, "PC max sizes are 16384");
    expect(mirror_once() == 1, "supportsTextureWrapMirrorOnce is 1");
    expect(!hsr() && !tiled(), "PC is not HSR/tiled");
    expect(idx32(), "supports32bitsIndexBuffer is true");
    expect(!load_store(), "usesLoadStoreActions icall is registered and returns false");
    expect(rt_count() == 1, "supportedRenderTargetCount is 1");
    expect(has_rt(0) && blend_rt(0), "ARGB32 RT supported and blendable");
    expect(has_rt(1) && !blend_rt(1), "Depth RT supported and not blendable");
    expect(has_rt(2) && blend_rt(2), "PC ARGBHalf RT supported and blendable");
    expect(!has_rt(3) && !blend_rt(3), "Shadowmap RT reported unsupported");
    expect(!has_rt(17) && !has_rt(28), "integer and R16 RT formats reported unsupported");
    expect(!compute() && !tex3d() && copy_tex() == 0, "unimplemented features report 0/false");

    // PC format support agrees with D3D11 caps (RGBA32F and RG11B10F supported on PC).
    expect(fmt::supports_texture_format(fmt::tex::RGBAFloat), "PC SupportsTextureFormat(RGBAFloat) is true");
    expect(fmt::supported(fmt::R32G32B32A32_SFloat, 0x1), "PC IsFormatSupported(R32G32B32A32_SFloat, Sample) is true");
    expect(fmt::supported(fmt::B10G11R11_UFloatPack32, 0x1), "PC IsFormatSupported(B10G11R11_UFloatPack32, Sample) is true");
}

void test_camera_depth_texture_mode_icalls() {
    auto get_mode = icall<int32_t (*)(intptr_t)>("UnityEngine.Camera::get_depthTextureMode_Injected(System.IntPtr)");
    auto set_mode = icall<void (*)(intptr_t, int32_t)>(
        "UnityEngine.Camera::set_depthTextureMode_Injected(System.IntPtr,UnityEngine.DepthTextureMode)");
    if (!get_mode || !set_mode) return;
    auto* cam = new Camera();
    expect(get_mode(intptr_t(cam)) == 0, "new Camera depthTextureMode defaults to None (0)");
    set_mode(intptr_t(cam), 1);
    expect(cam->depth_texture_mode == 1 && get_mode(intptr_t(cam)) == 1, "Camera.depthTextureMode = Depth (1)");
    set_mode(intptr_t(cam), 3);
    expect(get_mode(intptr_t(cam)) == 3, "Camera.depthTextureMode stores bitmask (3)");
    set_mode(intptr_t(cam), 0);
    expect(get_mode(intptr_t(cam)) == 0, "Camera.depthTextureMode = None (0)");
    delete cam;
}

void test_camera_depth_texture_scoping() {
    FakeDevice dev;
    set_device_for_test(&dev);

    const int32_t depth_id = property_id("_CameraDepthTexture");
    auto get_global_tex =
        icall<intptr_t (*)(int32_t)>("UnityEngine.Shader::GetGlobalTextureImpl_Injected(System.Int32)");
    auto is_unbound_depth = [&]() {
        if (get_global_tex && get_global_tex(depth_id) != 0) return false;
        const PropValue* v = global_properties().find(depth_id);
        if (!v) return true;
        float st[4] = {0, 0, 0, 0};
        v->copy_st(st);
        const float def_st[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        return v->type() == PropValue::Type::Texture && v->texture() == nullptr &&
               std::memcmp(st, def_st, sizeof def_st) == 0;
    };
    global_properties().erase(depth_id);

    Camera* depth_cam = make_camera("DepthCam", 0, 1);
    Camera* plain_cam = make_camera("PlainCam", 1, 0);

    // 1. Failed GPU texture creation: leaves global unbound and does NOT stick in a failed state.
    dev.fail_create = true;
    Texture* seen_on_fail = reinterpret_cast<Texture*>(1);
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera*) {
            const PropValue* v = global_properties().find(depth_id);
            seen_on_fail = v ? v->texture() : nullptr;
        };
        render_frame({depth_cam}, hooks, "fail_create");
    }
    expect(dev.create_attempts > 0 && dev.textures_created == 0, "failed create_texture attempted and created 0 textures");
    expect(seen_on_fail == nullptr && global_properties().find(depth_id) == nullptr,
           "failed creation leaves _CameraDepthTexture unbound");

    // 2. Retry after failure succeeds: creates a 1x1 Texture2D (no RT bind, no clear) holding far plane (0 for reversed Z),
    //    visible in render_object, post_render, and image_effect, and erased before the next DepthTextureMode.None camera.
    dev.fail_create = false;
    Texture* seen_ro = nullptr;
    Texture* seen_pr = nullptr;
    Texture* seen_fx = nullptr;
    bool plain_cam_saw_tex = true;
    {
        CameraHooks hooks;
        hooks.render_object = [&](Camera* c) {
            if (c == depth_cam) {
                const PropValue* v = global_properties().find(depth_id);
                seen_ro = v ? v->texture() : nullptr;
            } else if (c == plain_cam) {
                plain_cam_saw_tex = !is_unbound_depth();
            }
        };
        hooks.post_render = [&](Camera* c) {
            if (c == depth_cam) {
                const PropValue* v = global_properties().find(depth_id);
                seen_pr = v ? v->texture() : nullptr;
            }
        };
        hooks.image_effect_count = [&](Camera* c) { return c == depth_cam ? 1 : 0; };
        hooks.image_effect = [&](Camera* c, int, RenderTexture*, RenderTexture*) {
            if (c == depth_cam) {
                const PropValue* v = global_properties().find(depth_id);
                seen_fx = v ? v->texture() : nullptr;
            }
        };
        render_frame({depth_cam, plain_cam}, hooks, "scope_basic");
    }
    expect(seen_ro != nullptr && seen_ro == seen_pr && seen_ro == seen_fx,
           "retry succeeds and binds _CameraDepthTexture across render_object, post_render, and OnRenderImage");
    expect(seen_ro && seen_ro->class_id == ClassID::Texture2D,
           "_CameraDepthTexture is a 1x1 Texture2D (not a RenderTexture)");
    expect(dev.last_desc.width == 1 && dev.last_desc.height == 1 && !dev.last_desc.render_target,
           "_CameraDepthTexture uploaded as 1x1 non-RT texture");
    expect(dev.last_pixel == std::array<uint8_t, 4>{0, 0, 0, 0},
           "reversed-Z far-plane depth texel is 0 (black)");
    expect(!plain_cam_saw_tex && is_unbound_depth(),
           "_CameraDepthTexture is cleared after depth camera finishes and does not leak to DepthTextureMode.None camera");

    // 3. Script-set global _CameraDepthTexture (with ST) is saved during depth camera and restored afterwards.
    auto* script_tex = new Texture2D();
    script_tex->name = "ScriptDepth";
    const float custom_st[4] = {2.0f, 3.0f, 0.25f, 0.5f};
    global_properties().set_texture(depth_id, script_tex);
    global_properties().set_texture_st(depth_id, custom_st);
    Texture* during_cam = nullptr;
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera*) {
            const PropValue* v = global_properties().find(depth_id);
            during_cam = v ? v->texture() : nullptr;
        };
        render_frame({depth_cam}, hooks, "restore_prev");
    }
    const PropValue* after_prev = global_properties().find(depth_id);
    float restored_st[4] = {0, 0, 0, 0};
    if (after_prev) after_prev->copy_st(restored_st);
    expect(during_cam == seen_ro && during_cam != script_tex, "depth camera temporarily overrides prior global texture");
    expect(after_prev && after_prev->texture() == script_tex &&
               std::memcmp(restored_st, custom_st, sizeof custom_st) == 0,
           "prior script-set _CameraDepthTexture and its ST are restored after depth camera");

    // 4. Script overwriting _CameraDepthTexture mid-pass (OnPostRender / OnRenderImage) is NOT clobbered on scope exit.
    auto* override_tex = new Texture2D();
    override_tex->name = "OverrideDepth";
    global_properties().erase(depth_id);
    {
        CameraHooks hooks;
        hooks.image_effect_count = [&](Camera*) { return 1; };
        hooks.image_effect = [&](Camera*, int, RenderTexture*, RenderTexture*) {
            global_properties().set_texture(depth_id, override_tex);
        };
        render_frame({depth_cam}, hooks, "script_overwrite");
    }
    const PropValue* after_overwrite = global_properties().find(depth_id);
    expect(after_overwrite && after_overwrite->texture() == override_tex,
           "script overwrite of _CameraDepthTexture during OnRenderImage is preserved on scope exit");
    global_properties().erase(depth_id);

    // 5. Early exit when camera is destroyed in OnPostRender still restores prior global value.
    Camera* dying_cam = make_camera("DyingCam", 0, 1);
    GameObject* dying_go = dying_cam->game_object;
    global_properties().set_texture(depth_id, script_tex);
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera* c) { retire_object(c); };
        render_frame({dying_cam}, hooks, "early_exit");
    }
    const PropValue* after_early = global_properties().find(depth_id);
    expect(after_early && after_early->texture() == script_tex,
           "early exit after camera destruction in OnPostRender restores prior _CameraDepthTexture");
    retire_object(dying_go);
    flush_graveyard();
    global_properties().erase(depth_id);

    // 6. Camera.Render() (render_camera_scene) scopes _CameraDepthTexture cleanly (binds and restores).
    global_properties().set_texture(depth_id, script_tex);
    render_camera_scene(depth_cam);
    const PropValue* after_manual = global_properties().find(depth_id);
    expect(after_manual && after_manual->texture() == script_tex,
           "render_camera_scene (Camera.Render) restores prior _CameraDepthTexture");
    global_properties().erase(depth_id);
    render_camera_scene(depth_cam);
    expect(is_unbound_depth(),
           "render_camera_scene (Camera.Render) clears _CameraDepthTexture when none existed prior");

    // 7. Destroying g_camera_depth_texture clears the cached pointer (no UAF) and recreates cleanly on next draw.
    Texture* first_far = seen_ro;
    delete first_far;  // triggers ~Texture2D -> forget_texture -> forget_texture_in_renderer
    Texture* second_far = nullptr;
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera*) {
            const PropValue* v = global_properties().find(depth_id);
            second_far = v ? v->texture() : nullptr;
        };
        render_frame({depth_cam}, hooks, "recreate_after_destroy");
    }
    expect(second_far != nullptr && second_far->class_id == ClassID::Texture2D && !second_far->is_destroyed(),
           "destroying _CameraDepthTexture clears cache and next draw recreates it safely");
    expect(is_unbound_depth(),
           "recreated _CameraDepthTexture is still cleared on scope exit");

    // 8. Destroying g_camera_depth_texture mid-scope (while bound) restores prior value without UAF.
    global_properties().set_texture(depth_id, script_tex);
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera*) {
            const PropValue* v = global_properties().find(depth_id);
            Texture* cur = v ? v->texture() : nullptr;
            if (cur && cur != script_tex) delete cur;
        };
        render_frame({depth_cam}, hooks, "destroy_mid_scope");
    }
    const PropValue* after_mid_destroy = global_properties().find(depth_id);
    expect(after_mid_destroy && after_mid_destroy->texture() == script_tex,
           "destroying _CameraDepthTexture mid-scope safely restores prior global texture");

    // 9. Batch-forget (RenderForgetBatch) clears both displaced prev_ texture and g_camera_depth_texture mid-scope.
    Texture2D* prev_batched = new Texture2D();
    prev_batched->name = "PrevBatchedDepth";
    global_properties().set_texture(depth_id, prev_batched);
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera*) {
            const PropValue* v = global_properties().find(depth_id);
            Texture* cur = v ? v->texture() : nullptr;
            {
                RenderForgetBatch batch(true);
                if (cur && cur != prev_batched) retire_object(cur);
                retire_object(prev_batched);
            }
            flush_graveyard();
        };
        render_frame({depth_cam}, hooks, "batch_forget_mid_scope");
    }
    const PropValue* after_batch_destroy = global_properties().find(depth_id);
    expect(after_batch_destroy && after_batch_destroy->texture() == nullptr,
           "batch-forgetting displaced prev_ and _CameraDepthTexture mid-scope leaves no dangling pointer");
    Texture* third_far = nullptr;
    {
        CameraHooks hooks;
        hooks.post_render = [&](Camera*) {
            const PropValue* v = global_properties().find(depth_id);
            third_far = v ? v->texture() : nullptr;
        };
        render_frame({depth_cam}, hooks, "recreate_after_batch_forget");
    }
    expect(third_far != nullptr && third_far->class_id == ClassID::Texture2D && !third_far->is_destroyed(),
           "batch-forgetting g_camera_depth_texture clears cache and next draw recreates it safely");

    // 10. Repeated frames and multiple cameras must NOT bump global_properties().layout_version() after the first
    //     frame establishes the _CameraDepthTexture slot.
    Camera* depth_cam2 = make_camera("DepthCam2", 2, 1);
    global_properties().erase(depth_id);
    render_frame({depth_cam, plain_cam, depth_cam2}, CameraHooks{}, "layout_ver_warmup");
    expect(is_unbound_depth(), "layout_ver_warmup leaves _CameraDepthTexture unbound after frame");
    const uint64_t lv_after_first = global_properties().layout_version();
    bool saw_depth1 = false, saw_depth2 = false, saw_plain_unbound = true;
    for (int f = 0; f < 4; ++f) {
        CameraHooks hooks;
        hooks.render_object = [&](Camera* c) {
            if (c == depth_cam) {
                const PropValue* v = global_properties().find(depth_id);
                saw_depth1 = (v && v->texture() != nullptr);
            } else if (c == depth_cam2) {
                const PropValue* v = global_properties().find(depth_id);
                saw_depth2 = (v && v->texture() != nullptr);
            } else if (c == plain_cam) {
                saw_plain_unbound = saw_plain_unbound && is_unbound_depth();
            }
        };
        render_frame({depth_cam, plain_cam, depth_cam2}, hooks, "layout_ver_steady");
        render_camera_scene(depth_cam);
    }
    expect(global_properties().layout_version() == lv_after_first,
           "repeated frames and cameras do not bump global_properties().layout_version() after first depth camera");
    expect(saw_depth1 && saw_depth2 && saw_plain_unbound && is_unbound_depth(),
           "steady-state _CameraDepthTexture scoping preserves per-camera visibility and Shader.GetGlobalTexture");

    delete depth_cam2->game_object;
    delete depth_cam2;
    global_properties().erase(depth_id);
    delete script_tex;
    delete override_tex;
    delete depth_cam->game_object;
    delete depth_cam;
    delete plain_cam->game_object;
    delete plain_cam;
    set_device_for_test(nullptr);
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_system_info_icalls();
    test_camera_depth_texture_mode_icalls();
    test_camera_depth_texture_scoping();
    if (g_failures) {
        std::fprintf(stderr, "system_info_depth_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("system_info_depth_test: all passed\n");
    return 0;
}
