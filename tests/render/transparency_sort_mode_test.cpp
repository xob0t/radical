// Unit tests for Unity's Camera.transparencySortMode, Camera.transparencySortAxis,
// Camera.ResetTransparencySortSettings, and GraphicsSettings.transparencySortMode /
// transparencySortAxis across scene rendering (SceneCull) and Graphics.DrawMesh (batching).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

bool near_f(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }

struct SpyBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct SpyProgram final : gfx::Program {
    int tag = 0;
};

struct SpyDevice final : gfx::Device {
    std::vector<int> drawn_tags;
    std::vector<float> drawn_z;
    std::vector<uint8_t> cur_vs_cb0;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<SpyBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<SpyBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<SpyBuffer*>(buf)->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout* = nullptr) override {
        auto p = std::make_unique<SpyProgram>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 128; h = 128; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (stage == gfx::Stage::Vertex && slot == 0 && data && size) {
            const auto* b = static_cast<const uint8_t*>(data);
            cur_vs_cb0.assign(b, b + size);
        }
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t) override {
        set_constants(stage, slot, data, size);
    }
    void set_constants_borrowed(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t) override {
        set_constants(stage, slot, data, size);
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        const auto* sp = static_cast<const SpyProgram*>(c.ps);
        drawn_tags.push_back(sp ? sp->tag : -1);
        float tz = 0.0f;
        if (cur_vs_cb0.size() >= 64) std::memcpy(&tz, cur_vs_cb0.data() + 56, 4);
        drawn_z.push_back(tz);
        gfx::counters().draws++;
    }
    void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Shader* make_spy_shader(SpyDevice& dev, const char* name, int tag, std::shared_ptr<gfx::Program>& out_ps) {
    auto vs = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0));
    auto ps = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0));
    static_cast<SpyProgram*>(ps.get())->tag = tag;
    out_ps = ps;

    auto* sh = new Shader();
    sh->name = name;
    auto sd = std::make_shared<ShaderData>();
    sd->name = name;
    sd->ok = true;
    SubShader sub;
    ShaderPass pass;
    pass.state.ztest = {4.0f, -1};
    pass.state.zwrite = {1.0f, -1};

    ProgramVariant vv;
    vv.program = vs;
    CBLayout cb;
    cb.name = "UnityPerDraw";
    cb.slot = 0;
    cb.size = 64;
    CBParam o2w;
    o2w.name = "unity_ObjectToWorld";
    o2w.prop = property_id("unity_ObjectToWorld");
    o2w.offset = 0;
    o2w.rows = 4;
    o2w.columns = 4;
    o2w.matrix = true;
    cb.params.push_back(o2w);
    vv.cbs.push_back(cb);
    pass.vs.variants.push_back(std::move(vv));

    ProgramVariant pv;
    pv.program = ps;
    pass.ps.variants.push_back(std::move(pv));

    sub.passes.push_back(std::move(pass));
    sd->subshaders.push_back(std::move(sub));
    sh->data = std::move(sd);
    return sh;
}

Mesh* make_unit_quad_mesh() {
    auto* m = new Mesh();
    const Vector3 pos[4] = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}, {-0.5f, 0.5f, 0}};
    const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, true);
    m->set_indices(0, 0, idx, 6, true, 0);
    return m;
}

Sprite* make_unit_sprite(Texture2D* tex) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->rect = {0, 0, 32, 32};
    sp->pivot_norm = {0.5f, 0.5f};
    sp->pixels_per_unit = 32.0f;
    sp->positions = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}, {-0.5f, 0.5f, 0}};
    sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    sp->recompute_bounds();
    return sp;
}

struct SettingsGuard {
    int32_t saved_mode;
    Vector3 saved_axis;
    SettingsGuard()
        : saved_mode(assets::settings().transparency_sort_mode),
          saved_axis(assets::settings().transparency_sort_axis) {
        assets::set_transparency_sort_mode(Camera::TransparencySortDefault);
        assets::set_transparency_sort_axis({0.0f, 0.0f, 1.0f});
    }
    ~SettingsGuard() {
        assets::set_transparency_sort_mode(saved_mode);
        assets::set_transparency_sort_axis(saved_axis);
    }
};

// =========================================================================
// 1. Direct resolution logic (resolve_transparency_sort)
// =========================================================================
void test_resolve_transparency_sort() {
    auto* cam = new Camera();
    cam->orthographic = false;

    // Default cam + Default global on Perspective camera -> Perspective
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortDefault, {0, 0, 1});
        expect(!r.use_axis && !r.z_fwd, "Default/Default on Perspective resolves to Perspective");
    }

    // Default cam + Default global on Orthographic camera -> Orthographic (+Z fast path)
    cam->orthographic = true;
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortDefault, {0, 0, 1});
        expect(r.use_axis && r.z_fwd && near_f(r.axis.z, 1.0f),
               "Default/Default on Orthographic (+Z) resolves to Orthographic z_fwd");
    }
    // Rotated ortho camera -> Orthographic without z_fwd
    {
        auto r = resolve_transparency_sort(cam, {1, 0, 0}, Camera::TransparencySortDefault, {0, 0, 1});
        expect(r.use_axis && !r.z_fwd && near_f(r.axis.x, 1.0f),
               "Default/Default on rotated Orthographic resolves to camera forward");
    }

    // Unoverridden cam + Global CustomAxis uses global axis (and normalizes non-unit axis)
    cam->orthographic = false;
    cam->reset_transparency_sort_settings();
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortCustomAxis, {0, 3, 0});
        expect(r.use_axis && !r.z_fwd && near_f(r.axis.x, 0.0f) && near_f(r.axis.y, 1.0f) && near_f(r.axis.z, 0.0f),
               "Unoverridden cam + Global CustomAxis uses normalized global axis");
    }

    // Setting Camera.transparencySortAxis alone while Global is CustomAxis overrides axis without setting mode
    cam->reset_transparency_sort_settings();
    cam->set_transparency_sort_axis({0, 0, 4});
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortCustomAxis, {0, 1, 0});
        expect(r.use_axis && r.z_fwd && near_f(r.axis.z, 1.0f),
               "Camera axis-only override + Global CustomAxis uses normalized camera axis");
    }

    // Setting Camera.transparencySortMode = CustomAxis alone inherits Global axis
    cam->reset_transparency_sort_settings();
    cam->set_transparency_sort_mode(Camera::TransparencySortCustomAxis);
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortDefault, {0, 5, 0});
        expect(r.use_axis && !r.z_fwd && near_f(r.axis.x, 0.0f) && near_f(r.axis.y, 1.0f) && near_f(r.axis.z, 0.0f),
               "Camera mode=CustomAxis alone inherits normalized global axis");
    }

    // Explicitly setting Camera.transparencySortMode = Default overrides non-Default Global mode
    cam->reset_transparency_sort_settings();
    cam->orthographic = false;
    cam->set_transparency_sort_mode(Camera::TransparencySortDefault);
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortCustomAxis, {0, 1, 0});
        expect(!r.use_axis && !r.z_fwd,
               "Explicit Camera mode=Default overrides Global CustomAxis back to Perspective on persp cam");
    }
    cam->orthographic = true;
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortPerspective, {0, 1, 0});
        expect(r.use_axis && r.z_fwd && near_f(r.axis.z, 1.0f),
               "Explicit Camera mode=Default overrides Global Perspective back to Orthographic on ortho cam");
    }

    // Camera CustomAxis + axis overrides Global CustomAxis and uses camera's axis
    cam->orthographic = false;
    cam->set_transparency_sort_mode(Camera::TransparencySortCustomAxis);
    cam->set_transparency_sort_axis({0, 0, 4});
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortCustomAxis, {0, 1, 0});
        expect(r.use_axis && r.z_fwd && near_f(r.axis.z, 1.0f),
               "Camera CustomAxis (0,0,4) normalizes to (0,0,1) with z_fwd fast path");
    }

    // Degenerate zero custom axis resolves cleanly to {0,0,0} without NaN
    cam->set_transparency_sort_axis({0, 0, 0});
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortDefault, {0, 0, 1});
        expect(r.use_axis && !r.z_fwd && r.axis.x == 0.0f && r.axis.y == 0.0f && r.axis.z == 0.0f,
               "Degenerate zero CustomAxis resolves cleanly without NaN");
    }

    // ResetTransparencySortSettings clears both override flags and reverts to global mode + axis
    cam->reset_transparency_sort_settings();
    expect(!cam->has_custom_transparency_sort_mode && !cam->has_custom_transparency_sort_axis,
           "reset_transparency_sort_settings clears custom override flags");
    {
        auto r = resolve_transparency_sort(cam, {0, 0, 1}, Camera::TransparencySortCustomAxis, {0, 2, 0});
        expect(r.use_axis && !r.z_fwd && near_f(r.axis.x, 0.0f) && near_f(r.axis.y, 1.0f) && near_f(r.axis.z, 0.0f),
               "After reset_transparency_sort_settings, resolve_transparency_sort reverts to global settings");
    }

    player::destroy_immediate(cam);
    flush_graveyard();
}

// =========================================================================
// 2. Icalls, Camera.CopyFrom, ResetTransparencySortSettings, Instantiate
// =========================================================================
void test_icalls_copy_and_instantiate() {
    SettingsGuard guard;

    auto gs_get_mode = reinterpret_cast<int32_t (*)()>(
        icalls::registered_for_test("UnityEngine.Rendering.GraphicsSettings::get_transparencySortMode()"));
    auto gs_set_mode = reinterpret_cast<void (*)(int32_t)>(
        icalls::registered_for_test(
            "UnityEngine.Rendering.GraphicsSettings::set_transparencySortMode(UnityEngine.TransparencySortMode)"));
    auto gs_get_axis = reinterpret_cast<void (*)(Vector3*)>(
        icalls::registered_for_test(
            "UnityEngine.Rendering.GraphicsSettings::get_transparencySortAxis_Injected(UnityEngine.Vector3&)"));
    auto gs_set_axis = reinterpret_cast<void (*)(const Vector3*)>(
        icalls::registered_for_test(
            "UnityEngine.Rendering.GraphicsSettings::set_transparencySortAxis_Injected(UnityEngine.Vector3&)"));
    expect(gs_get_mode && gs_set_mode && gs_get_axis && gs_set_axis,
           "GraphicsSettings transparencySortMode/Axis icalls are registered");

    auto cam_get_mode = reinterpret_cast<int32_t (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.Camera::get_transparencySortMode_Injected(System.IntPtr)"));
    auto cam_set_mode = reinterpret_cast<void (*)(intptr_t, int32_t)>(
        icalls::registered_for_test(
            "UnityEngine.Camera::set_transparencySortMode_Injected(System.IntPtr,UnityEngine.TransparencySortMode)"));
    auto cam_get_axis = reinterpret_cast<void (*)(intptr_t, Vector3*)>(
        icalls::registered_for_test(
            "UnityEngine.Camera::get_transparencySortAxis_Injected(System.IntPtr,UnityEngine.Vector3&)"));
    auto cam_set_axis = reinterpret_cast<void (*)(intptr_t, const Vector3*)>(
        icalls::registered_for_test(
            "UnityEngine.Camera::set_transparencySortAxis_Injected(System.IntPtr,UnityEngine.Vector3&)"));
    auto cam_reset_sort = reinterpret_cast<void (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.Camera::ResetTransparencySortSettings_Injected(System.IntPtr)"));
    auto cam_copy_from = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
        icalls::registered_for_test("UnityEngine.Camera::CopyFrom_Injected(System.IntPtr,System.IntPtr)"));
    expect(cam_get_mode && cam_set_mode && cam_get_axis && cam_set_axis && cam_reset_sort && cam_copy_from,
           "Camera transparencySortMode/Axis/Reset/CopyFrom Unity 6 icalls are registered");

    // Verify Unity 2019/2020 direct icalls are also registered.
    expect(icalls::registered_for_test("UnityEngine.Camera::get_transparencySortMode()") != nullptr &&
               icalls::registered_for_test(
                   "UnityEngine.Camera::set_transparencySortMode(UnityEngine.TransparencySortMode)") != nullptr &&
               icalls::registered_for_test(
                   "UnityEngine.Camera::get_transparencySortAxis_Injected(UnityEngine.Vector3&)") != nullptr &&
               icalls::registered_for_test(
                   "UnityEngine.Camera::set_transparencySortAxis_Injected(UnityEngine.Vector3&)") != nullptr &&
               icalls::registered_for_test("UnityEngine.Camera::ResetTransparencySortSettings()") != nullptr,
           "Camera transparencySortMode/Axis/Reset direct icalls are registered");

    // Round-trip GraphicsSettings icalls.
    gs_set_mode(Camera::TransparencySortCustomAxis);
    const Vector3 y_axis{0.0f, 1.0f, -0.25f};
    gs_set_axis(&y_axis);
    expect_eq(gs_get_mode(), Camera::TransparencySortCustomAxis, "GraphicsSettings.transparencySortMode round-trip");
    Vector3 got_gs_axis{};
    gs_get_axis(&got_gs_axis);
    expect(near_f(got_gs_axis.x, 0.0f) && near_f(got_gs_axis.y, 1.0f) && near_f(got_gs_axis.z, -0.25f),
           "GraphicsSettings.transparencySortAxis round-trip preserves raw Vector3");

    // Round-trip Camera icalls, GraphicsSettings inheritance, CopyFrom, Instantiate, ResetTransparencySortSettings.
    auto* src_go = new GameObject();
    src_go->add_component(new Transform());
    auto* src_cam = new Camera();
    src_go->add_component(src_cam);
    src_go->set_active_self(true);

    const intptr_t src_ptr = reinterpret_cast<intptr_t>(src_cam);
    // Unoverridden camera inherits GraphicsSettings.transparencySortMode and transparencySortAxis!
    Vector3 inherited_axis{};
    cam_get_axis(src_ptr, &inherited_axis);
    expect(cam_get_mode(src_ptr) == Camera::TransparencySortCustomAxis &&
               near_f(inherited_axis.x, 0.0f) && near_f(inherited_axis.y, 1.0f) && near_f(inherited_axis.z, -0.25f),
           "Unoverridden Camera inherits GraphicsSettings.transparencySortMode and transparencySortAxis");
    expect(!src_cam->has_custom_transparency_sort_mode && !src_cam->has_custom_transparency_sort_axis,
           "Fresh Camera starts with both custom transparency sort flags false");

    // Setting Camera.transparencySortAxis alone overrides axis while mode still inherits GraphicsSettings.
    const Vector3 custom_axis{0.2f, 1.0f, -0.5f};
    cam_set_axis(src_ptr, &custom_axis);
    expect(!src_cam->has_custom_transparency_sort_mode && src_cam->has_custom_transparency_sort_axis,
           "set_transparencySortAxis sets only has_custom_transparency_sort_axis");
    expect_eq(cam_get_mode(src_ptr), Camera::TransparencySortCustomAxis,
              "Camera.transparencySortMode still inherits GraphicsSettings after setting axis alone");
    Vector3 got_axis{};
    cam_get_axis(src_ptr, &got_axis);
    expect(near_f(got_axis.x, 0.2f) && near_f(got_axis.y, 1.0f) && near_f(got_axis.z, -0.5f),
           "Camera.transparencySortAxis round-trip preserves raw Vector3");

    // Explicitly setting Camera.transparencySortMode = Default overrides non-Default GraphicsSettings.
    cam_set_mode(src_ptr, Camera::TransparencySortDefault);
    expect(src_cam->has_custom_transparency_sort_mode,
           "set_transparencySortMode(Default) sets has_custom_transparency_sort_mode");
    expect_eq(cam_get_mode(src_ptr), Camera::TransparencySortDefault,
              "Explicit Camera.transparencySortMode=Default overrides GraphicsSettings=CustomAxis");

    // Set both mode and axis to custom overrides for CopyFrom / Instantiate checks.
    cam_set_mode(src_ptr, Camera::TransparencySortCustomAxis);
    expect_eq(cam_get_mode(src_ptr), Camera::TransparencySortCustomAxis, "Camera.transparencySortMode round-trip");

    // CopyFrom preserves mode, axis, and both custom override flags.
    auto* dst_go = new GameObject();
    dst_go->add_component(new Transform());
    auto* dst_cam = new Camera();
    dst_go->add_component(dst_cam);
    dst_go->set_active_self(true);
    cam_copy_from(reinterpret_cast<intptr_t>(dst_cam), src_ptr);
    expect(dst_cam->has_custom_transparency_sort_mode && dst_cam->has_custom_transparency_sort_axis,
           "Camera.CopyFrom copies has_custom_transparency_sort_mode/axis");
    expect_eq(dst_cam->transparency_sort_mode, Camera::TransparencySortCustomAxis,
              "Camera.CopyFrom copies transparency_sort_mode");
    expect(near_f(dst_cam->transparency_sort_axis.x, 0.2f) &&
               near_f(dst_cam->transparency_sort_axis.y, 1.0f) &&
               near_f(dst_cam->transparency_sort_axis.z, -0.5f),
           "Camera.CopyFrom copies transparency_sort_axis");

    // Instantiate preserves mode, axis, and both custom override flags.
    Object* cloned_obj = player::instantiate(src_go);
    auto* cloned_go = fast_object_cast<GameObject>(cloned_obj);
    Camera* cloned_cam = nullptr;
    if (cloned_go) {
        for (Component* c : cloned_go->components) {
            if (auto* cc = fast_object_cast<Camera>(c)) {
                cloned_cam = cc;
                break;
            }
        }
    }
    expect(cloned_cam != nullptr, "player::instantiate clones GameObject with Camera");
    if (cloned_cam) {
        expect(cloned_cam->has_custom_transparency_sort_mode && cloned_cam->has_custom_transparency_sort_axis,
               "Instantiate preserves has_custom_transparency_sort_mode/axis");
        expect_eq(cloned_cam->transparency_sort_mode, Camera::TransparencySortCustomAxis,
                  "Instantiate preserves Camera.transparency_sort_mode");
        expect(near_f(cloned_cam->transparency_sort_axis.x, 0.2f) &&
                   near_f(cloned_cam->transparency_sort_axis.y, 1.0f) &&
                   near_f(cloned_cam->transparency_sort_axis.z, -0.5f),
               "Instantiate preserves Camera.transparency_sort_axis");
    }

    // ResetTransparencySortSettings clears override flags and reverts getters back to GraphicsSettings.
    cam_reset_sort(src_ptr);
    expect(!src_cam->has_custom_transparency_sort_mode && !src_cam->has_custom_transparency_sort_axis,
           "ResetTransparencySortSettings clears custom override flags");
    expect_eq(src_cam->transparency_sort_mode, Camera::TransparencySortDefault,
              "ResetTransparencySortSettings resets stored mode to Default");
    expect(near_f(src_cam->transparency_sort_axis.x, 0.0f) &&
               near_f(src_cam->transparency_sort_axis.y, 0.0f) &&
               near_f(src_cam->transparency_sort_axis.z, 1.0f),
           "ResetTransparencySortSettings resets stored axis to (0,0,1)");
    Vector3 reset_got_axis{};
    cam_get_axis(src_ptr, &reset_got_axis);
    expect_eq(cam_get_mode(src_ptr), Camera::TransparencySortCustomAxis,
              "After ResetTransparencySortSettings, get_transparencySortMode inherits GraphicsSettings");
    expect(near_f(reset_got_axis.x, 0.0f) && near_f(reset_got_axis.y, 1.0f) && near_f(reset_got_axis.z, -0.25f),
           "After ResetTransparencySortSettings, get_transparencySortAxis inherits GraphicsSettings");

    // CopyFrom an unoverridden camera clears override flags on destination camera.
    cam_copy_from(reinterpret_cast<intptr_t>(dst_cam), src_ptr);
    expect(!dst_cam->has_custom_transparency_sort_mode && !dst_cam->has_custom_transparency_sort_axis,
           "Camera.CopyFrom from unoverridden camera clears override flags on destination");

    if (cloned_go) player::destroy_immediate(cloned_go);
    player::destroy_immediate(dst_go);
    player::destroy_immediate(src_go);
    flush_graveyard();
}

// =========================================================================
// 3. End-to-end SceneCull sorting: Perspective vs Orthographic vs CustomAxis
//    vs GraphicsSettings fallback, plus opaque invariance
// =========================================================================
void test_scene_cull_transparency_sorting() {
    SettingsGuard guard;
    detail::set_tbdr_opaque_sort_for_test(0);
    detail::set_dynamic_batching_3d_for_test(0);

    SpyDevice dev;
    set_device_for_test(&dev);

    struct Cleanup {
        std::vector<GameObject*> gos;
        ~Cleanup() {
            detail::set_tbdr_opaque_sort_for_test(-1);
            detail::set_dynamic_batching_3d_for_test(-1);
            for (GameObject* go : gos) {
                if (go && !go->is_destroyed()) player::destroy_immediate(go);
            }
            flush_graveyard();
            set_device_for_test(nullptr);
        }
    } cleanup;

    auto* cam_go = new GameObject();
    cleanup.gos.push_back(cam_go);
    auto* cam_tf = new Transform();
    cam_tf->local_position = {0.0f, 0.0f, -10.0f};
    cam_go->add_component(cam_tf);
    auto* cam = new Camera();
    cam->orthographic = false;
    cam->field_of_view = 60.0f;
    cam->orthographic_size = 10.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam_go->add_component(cam);
    cam_go->set_active_self(true);

    std::shared_ptr<gfx::Program> ps_bg, ps_fg, ps_op_center, ps_op_off;
    constexpr int kTagBgMesh = 10;
    constexpr int kTagFgSprite = 20;
    constexpr int kTagOpCenter = 30;
    constexpr int kTagOpOffAxis = 40;
    Shader* sh_bg = make_spy_shader(dev, "Test/TransBg", kTagBgMesh, ps_bg);
    Shader* sh_fg = make_spy_shader(dev, "Test/TransFg", kTagFgSprite, ps_fg);
    Shader* sh_op_c = make_spy_shader(dev, "Test/OpCenter", kTagOpCenter, ps_op_center);
    Shader* sh_op_o = make_spy_shader(dev, "Test/OpOff", kTagOpOffAxis, ps_op_off);

    auto make_mat = [](Shader* sh, int q) {
        auto* m = new Material();
        m->shader = sh;
        m->render_queue = q;
        return m;
    };
    Material* mat_bg = make_mat(sh_bg, 3000);
    Material* mat_fg = make_mat(sh_fg, 3000);
    Material* mat_op_c = make_mat(sh_op_c, 2000);
    Material* mat_op_o = make_mat(sh_op_o, 2000);

    Mesh* quad = make_unit_quad_mesh();
    auto* tex = new Texture2D();
    tex->width = 32;
    tex->height = 32;
    Sprite* sprite = make_unit_sprite(tex);

    // Background transparent mesh centered on camera axis at (0, 0, 0.0):
    //   Euclidean distance from (0,0,-10) = 10.0, Z-projection = 10.0, Y = 0.0.
    auto* bg_go = new GameObject();
    cleanup.gos.push_back(bg_go);
    auto* bg_tf = new Transform();
    bg_tf->local_position = {0.0f, 0.0f, 0.0f};
    bg_go->add_component(bg_tf);
    auto* bg_mf = new MeshFilter();
    bg_mf->shared_mesh = quad;
    bg_go->add_component(bg_mf);
    auto* bg_mr = new MeshRenderer();
    bg_mr->set_shared_material(0, mat_bg);
    bg_go->add_component(bg_mr);
    bg_go->set_active_self(true);

    // Foreground transparent sprite off-axis at (4, 3, -0.48):
    //   Euclidean distance from (0,0,-10) = sqrt(16 + 9 + 9.52^2) ~= 10.75 (> 10.0!),
    //   Z-projection = 9.52 (< 10.0!), Y = +3.0 (> 0.0!).
    //   Inside 60 deg FOV at distance 9.52 (half-height ~= 5.5).
    auto* fg_go = new GameObject();
    cleanup.gos.push_back(fg_go);
    auto* fg_tf = new Transform();
    fg_tf->local_position = {4.0f, 3.0f, -0.48f};
    fg_go->add_component(fg_tf);
    auto* fg_sr = new SpriteRenderer();
    fg_sr->sprite = sprite;
    fg_sr->set_shared_material(0, mat_fg);
    fg_go->add_component(fg_sr);
    fg_go->set_active_self(true);

    // Two opaque meshes at the exact same two positions to verify opaque sorting stays tied to camera projection!
    auto spawn_opaque = [&](Material* mat, Vector3 pos) {
        auto* go = new GameObject();
        cleanup.gos.push_back(go);
        auto* tf = new Transform();
        tf->local_position = pos;
        go->add_component(tf);
        auto* mf = new MeshFilter();
        mf->shared_mesh = quad;
        go->add_component(mf);
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat);
        go->add_component(mr);
        go->set_active_self(true);
    };
    spawn_opaque(mat_op_c, {0.0f, 0.0f, 0.0f});
    spawn_opaque(mat_op_o, {4.0f, 3.0f, -0.48f});

    auto render_tags = [&]() {
        dev.drawn_tags.clear();
        dev.drawn_z.clear();
        render_camera_scene_components(cam);
        return dev.drawn_tags;
    };

    auto cam_get_mode = reinterpret_cast<int32_t (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.Camera::get_transparencySortMode_Injected(System.IntPtr)"));
    auto cam_get_axis = reinterpret_cast<void (*)(intptr_t, Vector3*)>(
        icalls::registered_for_test(
            "UnityEngine.Camera::get_transparencySortAxis_Injected(System.IntPtr,UnityEngine.Vector3&)"));
    auto cam_reset_sort = reinterpret_cast<void (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.Camera::ResetTransparencySortSettings_Injected(System.IntPtr)"));
    const intptr_t cam_ptr = reinterpret_cast<intptr_t>(cam);

    // Case A: Perspective camera + Default/Default -> transparent sorts by Perspective Euclidean distance:
    //   Opaque front-to-back (Perspective): OpCenter (10.0) before OpOffAxis (10.75)
    //   Transparent back-to-front (Perspective): FgSprite (10.75) before BgMesh (10.0) -> BgMesh drawn in front!
    cam->orthographic = false;
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortDefault);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case A: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOpCenter && tags[1] == kTagOpOffAxis,
                   "Case A: Perspective opaque front-to-back (center before off-axis)");
            expect(tags[2] == kTagFgSprite && tags[3] == kTagBgMesh,
                   "Case A: Perspective transparent back-to-front (off-axis before centered)");
        }
    }

    // Case B: Perspective camera + Camera.transparencySortMode = Orthographic:
    //   Opaque STILL front-to-back by Perspective: OpCenter (10.0) before OpOffAxis (10.75)!
    //   Transparent back-to-front by Z-projection: BgMesh (z=0.0, d=10.0) BEFORE FgSprite (z=-0.48, d=9.52)!
    cam->set_transparency_sort_mode(Camera::TransparencySortOrthographic);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case B: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOpCenter && tags[1] == kTagOpOffAxis,
                   "Case B: Opaque unaffected by Camera.transparencySortMode=Orthographic");
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case B: Perspective cam + Orthographic sort puts off-axis sprite (z=-0.48) IN FRONT of centered mesh (z=0)");
        }
    }

    // Case C: Perspective camera + unoverridden Camera, GraphicsSettings=Orthographic -> falls back to Orthographic!
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortOrthographic);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case C: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOpCenter && tags[1] == kTagOpOffAxis,
                   "Case C: Opaque unaffected by GraphicsSettings=Orthographic");
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case C: Unoverridden cam falls back to GraphicsSettings.transparencySortMode=Orthographic");
        }
    }

    // Case C2: Explicitly setting Camera.transparencySortMode = Default overrides GraphicsSettings=Orthographic,
    //   opting back into projection-based sorting (Perspective on this perspective camera)!
    cam->set_transparency_sort_mode(Camera::TransparencySortDefault);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case C2: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[2] == kTagFgSprite && tags[3] == kTagBgMesh,
                   "Case C2: Explicit Camera.transparencySortMode=Default overrides GraphicsSettings=Orthographic back to Perspective");
        }
    }

    // Case D: Orthographic camera + unoverridden Camera, GraphicsSettings=Perspective ->
    //   Opaque STILL front-to-back by Orthographic Z: OpOffAxis (9.52) before OpCenter (10.0)!
    //   Transparent back-to-front by Perspective Euclidean: FgSprite (10.75) before BgMesh (10.0)!
    cam->orthographic = true;
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortPerspective);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case D: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOpOffAxis && tags[1] == kTagOpCenter,
                   "Case D: Orthographic cam opaque stays Z front-to-back even when transparent is Perspective");
            expect(tags[2] == kTagFgSprite && tags[3] == kTagBgMesh,
                   "Case D: Unoverridden ortho cam falls back to GraphicsSettings.transparencySortMode=Perspective");
        }
    }

    // Case D2: Explicitly setting Camera.transparencySortMode = Default on Orthographic camera overrides
    //   GraphicsSettings=Perspective, opting back into Orthographic sorting!
    cam->set_transparency_sort_mode(Camera::TransparencySortDefault);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case D2: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case D2: Explicit Camera.transparencySortMode=Default on ortho cam overrides GraphicsSettings=Perspective");
        }
    }

    // Case E: Orthographic camera + Default/Default -> falls back to cam->orthographic (Orthographic)!
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortDefault);
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case E: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOpOffAxis && tags[1] == kTagOpCenter,
                   "Case E: Orthographic opaque front-to-back");
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case E: Default/Default on Orthographic cam sorts transparent by Z-projection");
        }
    }

    // Case F: Top-down 2D Y-sorting via GraphicsSettings CustomAxis (0, 1, 0) with unoverridden Camera:
    //   FgSprite has y=+3.0 (higher on screen = farther -> draws FIRST / behind)
    //   BgMesh has y=0.0 (lower on screen = closer -> draws SECOND / in front)
    cam->orthographic = false;
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortCustomAxis);
    assets::set_transparency_sort_axis({0.0f, 1.0f, 0.0f});
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case F: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOpCenter && tags[1] == kTagOpOffAxis,
                   "Case F: Opaque unaffected by GraphicsSettings CustomAxis (0,1,0)");
            expect(tags[2] == kTagFgSprite && tags[3] == kTagBgMesh,
                   "Case F: GraphicsSettings CustomAxis (0,1,0) draws higher Y (+3) behind lower Y (0)");
        }
    }

    // Case F2: Setting Camera.transparencySortAxis alone while GraphicsSettings.transparencySortMode == CustomAxis
    //   overrides the axis without touching Camera.transparencySortMode!
    cam->set_transparency_sort_axis({0.0f, -1.0f, 0.0f});
    expect(!cam->has_custom_transparency_sort_mode && cam->has_custom_transparency_sort_axis,
           "Case F2: only custom axis flag is set");
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case F2: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case F2: Camera.transparencySortAxis alone overrides GraphicsSettings CustomAxis (0,1,0) to (0,-1,0)");
        }
    }

    // Case G: Camera CustomAxis (0, 0, 1) overrides GraphicsSettings CustomAxis (0, 1, 0):
    //   BgMesh has z=0.0 (farther along +Z -> draws FIRST), FgSprite has z=-0.48 (closer -> draws SECOND).
    cam->set_transparency_sort_mode(Camera::TransparencySortCustomAxis);
    cam->set_transparency_sort_axis({0.0f, 0.0f, 1.0f});
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case G: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case G: Camera CustomAxis (0,0,1) overrides GraphicsSettings and draws larger Z first");
        }
    }

    // Case H: Camera CustomAxis (0, -1, 0) flips Y order so lower Y (0) draws FIRST and higher Y (+3) draws SECOND.
    cam->set_transparency_sort_axis({0.0f, -1.0f, 0.0f});
    {
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case H: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[2] == kTagBgMesh && tags[3] == kTagFgSprite,
                   "Case H: Camera CustomAxis (0,-1,0) reverses Y order");
        }
    }

    // Case H2: ResetTransparencySortSettings reverts BOTH getters AND rendering back to GraphicsSettings
    //   (GraphicsSettings is still CustomAxis with axis (0, 1, 0) -> FgSprite draws before BgMesh).
    cam_reset_sort(cam_ptr);
    {
        Vector3 got_axis{};
        cam_get_axis(cam_ptr, &got_axis);
        expect_eq(cam_get_mode(cam_ptr), Camera::TransparencySortCustomAxis,
                  "Case H2: ResetTransparencySortSettings reverts mode getter to GraphicsSettings");
        expect(near_f(got_axis.x, 0.0f) && near_f(got_axis.y, 1.0f) && near_f(got_axis.z, 0.0f),
               "Case H2: ResetTransparencySortSettings reverts axis getter to GraphicsSettings");
        auto tags = render_tags();
        expect_eq(tags.size(), size_t(4), "Case H2: 4 draws submitted");
        if (tags.size() == 4) {
            expect(tags[2] == kTagFgSprite && tags[3] == kTagBgMesh,
                   "Case H2: ResetTransparencySortSettings reverts rendering back to GraphicsSettings CustomAxis (0,1,0)");
        }
    }

    // Case I: Rotated Perspective camera (looking along +X: yaw +90 deg) + Orthographic sort mode:
    //   Tests the non-z_fwd dot(wp - cam_pos, fwd) path!
    //   Camera at (-10, 0, 0) looking along +X (0, sin(45), 0, cos(45)).
    //   Move BgMesh to (0, 0, 0) (dist_x = 10.0, euclid = 10.0)
    //   Move FgSprite to (-0.48, 3, 4) (dist_x = 9.52, euclid = 10.75).
    const float s45 = std::sin(3.14159265f * 0.25f);
    const float c45 = std::cos(3.14159265f * 0.25f);
    cam_tf->set_local_position({-10.0f, 0.0f, 0.0f});
    cam_tf->set_local_rotation({0.0f, s45, 0.0f, c45});
    bg_tf->set_local_position({0.0f, 0.0f, 0.0f});
    fg_tf->set_local_position({-0.48f, 3.0f, 4.0f});

    assets::set_transparency_sort_mode(Camera::TransparencySortDefault);
    cam->set_transparency_sort_mode(Camera::TransparencySortPerspective);
    {
        auto tags = render_tags();
        // Opaque meshes are now behind the camera (at z=0 / x=4 vs x=-10 looking +X; wait: (0,0,0) and (4,3,-0.48)
        // are still in front of x=-10, so filter for kTagBgMesh & kTagFgSprite order).
        int bg_idx = -1, fg_idx = -1;
        for (int i = 0; i < int(tags.size()); ++i) {
            if (tags[size_t(i)] == kTagBgMesh) bg_idx = i;
            if (tags[size_t(i)] == kTagFgSprite) fg_idx = i;
        }
        expect(bg_idx >= 0 && fg_idx >= 0 && fg_idx < bg_idx,
               "Case I (Perspective rotated cam): off-axis sprite draws behind centered mesh");
    }
    cam->set_transparency_sort_mode(Camera::TransparencySortOrthographic);
    {
        auto tags = render_tags();
        int bg_idx = -1, fg_idx = -1;
        for (int i = 0; i < int(tags.size()); ++i) {
            if (tags[size_t(i)] == kTagBgMesh) bg_idx = i;
            if (tags[size_t(i)] == kTagFgSprite) fg_idx = i;
        }
        expect(bg_idx >= 0 && fg_idx >= 0 && bg_idx < fg_idx,
               "Case I (Orthographic rotated cam): dot(wp - cam_pos, fwd) puts sprite (x=-0.48) IN FRONT of mesh (x=0)");
    }
}

// =========================================================================
// 4. Graphics.DrawMesh (queue_mesh + detail::draw_items) transparent sorting
// =========================================================================
void test_draw_mesh_transparency_sorting() {
    SettingsGuard guard;
    detail::set_tbdr_opaque_sort_for_test(0);

    SpyDevice dev;
    set_device_for_test(&dev);

    struct Cleanup {
        std::vector<GameObject*> gos;
        ~Cleanup() {
            discard_frame_queue();
            detail::set_tbdr_opaque_sort_for_test(-1);
            for (GameObject* go : gos) {
                if (go && !go->is_destroyed()) player::destroy_immediate(go);
            }
            flush_graveyard();
            set_device_for_test(nullptr);
        }
    } cleanup;

    auto* cam_go = new GameObject();
    cleanup.gos.push_back(cam_go);
    auto* cam_tf = new Transform();
    cam_tf->local_position = {0.0f, 0.0f, -10.0f};
    cam_go->add_component(cam_tf);
    auto* cam = new Camera();
    cam->orthographic = false;
    cam->field_of_view = 60.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam_go->add_component(cam);
    cam_go->set_active_self(true);

    std::shared_ptr<gfx::Program> ps_a, ps_b, ps_op1, ps_op2;
    constexpr int kTagA = 101;
    constexpr int kTagB = 102;
    constexpr int kTagOp1 = 103;
    constexpr int kTagOp2 = 104;
    Shader* sh_a = make_spy_shader(dev, "Test/DrawMeshA", kTagA, ps_a);
    Shader* sh_b = make_spy_shader(dev, "Test/DrawMeshB", kTagB, ps_b);
    Shader* sh_op1 = make_spy_shader(dev, "Test/DrawMeshOp1", kTagOp1, ps_op1);
    Shader* sh_op2 = make_spy_shader(dev, "Test/DrawMeshOp2", kTagOp2, ps_op2);

    auto make_mat = [](Shader* sh, int q) {
        auto* m = new Material();
        m->shader = sh;
        m->render_queue = q;
        return m;
    };
    Material* mat_a = make_mat(sh_a, 3000);
    Material* mat_b = make_mat(sh_b, 3000);
    Material* mat_op1 = make_mat(sh_op1, 2000);
    Material* mat_op2 = make_mat(sh_op2, 2000);

    Mesh* quad = make_unit_quad_mesh();
    const Matrix4 m_center = Matrix4::trs({0.0f, 0.0f, 0.0f}, {0, 0, 0, 1}, {1, 1, 1});
    const Matrix4 m_off_axis = Matrix4::trs({4.0f, 3.0f, -0.48f}, {0, 0, 0, 1}, {1, 1, 1});

    auto run_draw_mesh = [&]() {
        dev.drawn_tags.clear();
        discard_frame_queue();
        // Submit opaque first (off-axis then centered) and transparent (centered then off-axis).
        queue_mesh(quad, 0, m_off_axis, mat_op1, 0, cam, nullptr);
        queue_mesh(quad, 0, m_center, mat_op2, 0, cam, nullptr);
        queue_mesh(quad, 0, m_center, mat_a, 0, cam, nullptr);
        queue_mesh(quad, 0, m_off_axis, mat_b, 0, cam, nullptr);
        render_camera_scene(cam);
        discard_frame_queue();
        return dev.drawn_tags;
    };

    // 1. Perspective mode: B (off-axis, d=10.75) draws before A (centered, d=10.0).
    cam->set_transparency_sort_mode(Camera::TransparencySortPerspective);
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh Perspective: 4 draws");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOp1 && tags[1] == kTagOp2, "DrawMesh Perspective: opaque preserves submission order");
            expect(tags[2] == kTagB && tags[3] == kTagA, "DrawMesh Perspective: off-axis draws behind centered");
        }
    }

    // 2. Orthographic mode on Perspective camera: A (z=0.0) draws before B (z=-0.48).
    cam->set_transparency_sort_mode(Camera::TransparencySortOrthographic);
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh Orthographic: 4 draws");
        if (tags.size() == 4) {
            expect(tags[0] == kTagOp1 && tags[1] == kTagOp2, "DrawMesh Orthographic: opaque preserves submission order");
            expect(tags[2] == kTagA && tags[3] == kTagB,
                   "DrawMesh Orthographic: centered (z=0) draws behind off-axis (z=-0.48)");
        }
    }

    // 3. CustomAxis (0, 1, 0): B (y=+3) draws before A (y=0).
    cam->set_transparency_sort_mode(Camera::TransparencySortCustomAxis);
    cam->set_transparency_sort_axis({0.0f, 1.0f, 0.0f});
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh CustomAxis (0,1,0): 4 draws");
        if (tags.size() == 4) {
            expect(tags[2] == kTagB && tags[3] == kTagA,
                   "DrawMesh CustomAxis (0,1,0): higher Y (+3) draws behind lower Y (0)");
        }
    }

    // 4. Unoverridden camera falls back to GraphicsSettings.transparencySortMode = Orthographic.
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortOrthographic);
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh Unoverridden->GraphicsSettings=Orthographic: 4 draws");
        if (tags.size() == 4) {
            expect(tags[2] == kTagA && tags[3] == kTagB,
                   "DrawMesh Unoverridden->GraphicsSettings=Orthographic: centered (z=0) draws behind off-axis (z=-0.48)");
        }
    }

    // 5. Explicit Camera.transparencySortMode = Default overrides GraphicsSettings = Orthographic back to Perspective.
    cam->set_transparency_sort_mode(Camera::TransparencySortDefault);
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh explicit Default overrides GraphicsSettings=Orthographic: 4 draws");
        if (tags.size() == 4) {
            expect(tags[2] == kTagB && tags[3] == kTagA,
                   "DrawMesh explicit Default reverts to Perspective (off-axis behind centered)");
        }
    }

    // 6. Axis-only override on Camera while GraphicsSettings = CustomAxis (0, 1, 0) flips order to (0, -1, 0),
    //    and ResetTransparencySortSettings reverts back to GraphicsSettings (0, 1, 0).
    cam->reset_transparency_sort_settings();
    assets::set_transparency_sort_mode(Camera::TransparencySortCustomAxis);
    assets::set_transparency_sort_axis({0.0f, 1.0f, 0.0f});
    cam->set_transparency_sort_axis({0.0f, -1.0f, 0.0f});
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh axis-only override: 4 draws");
        if (tags.size() == 4) {
            expect(tags[2] == kTagA && tags[3] == kTagB,
                   "DrawMesh axis-only override (0,-1,0) reverses GraphicsSettings CustomAxis (0,1,0)");
        }
    }
    cam->reset_transparency_sort_settings();
    {
        auto tags = run_draw_mesh();
        expect_eq(tags.size(), size_t(4), "DrawMesh after ResetTransparencySortSettings: 4 draws");
        if (tags.size() == 4) {
            expect(tags[2] == kTagB && tags[3] == kTagA,
                   "DrawMesh after ResetTransparencySortSettings reverts to GraphicsSettings CustomAxis (0,1,0)");
        }
    }
}

// =========================================================================
// 5. Orthographic camera + TransparencySortMode.Perspective + transparent
//    particle with non-zero sortingFudge drops from d^2 to linear sqrt(d^2)
// =========================================================================
void test_ortho_perspective_particle_sorting_fudge() {
    SettingsGuard guard;
    detail::set_tbdr_opaque_sort_for_test(0);
    detail::set_dynamic_batching_3d_for_test(0);

    SpyDevice dev;
    set_device_for_test(&dev);

    struct Cleanup {
        std::vector<GameObject*> gos;
        ~Cleanup() {
            detail::set_tbdr_opaque_sort_for_test(-1);
            detail::set_dynamic_batching_3d_for_test(-1);
            for (GameObject* go : gos) {
                if (go && !go->is_destroyed()) player::destroy_immediate(go);
            }
            flush_graveyard();
            set_device_for_test(nullptr);
        }
    } cleanup;

    auto* cam_go = new GameObject();
    cleanup.gos.push_back(cam_go);
    auto* cam_tf = new Transform();
    cam_tf->local_position = {0.0f, 0.0f, -10.0f};
    cam_go->add_component(cam_tf);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 10.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam->set_transparency_sort_mode(Camera::TransparencySortPerspective);
    cam_go->add_component(cam);
    cam_go->set_active_self(true);

    std::shared_ptr<gfx::Program> ps_mesh, ps_part;
    constexpr int kTagMesh = 201;
    constexpr int kTagParticle = 202;
    Shader* sh_mesh = make_spy_shader(dev, "Test/FudgeMesh", kTagMesh, ps_mesh);
    Shader* sh_part = make_spy_shader(dev, "Test/FudgeParticle", kTagParticle, ps_part);

    auto* mat_mesh = new Material();
    mat_mesh->shader = sh_mesh;
    mat_mesh->render_queue = 3000;
    auto* mat_part = new Material();
    mat_part->shader = sh_part;
    mat_part->render_queue = 3000;

    // Transparent mesh at (0, 0, 0): Euclidean d = 10.0 (d^2 = 100.0).
    auto* mesh_go = new GameObject();
    cleanup.gos.push_back(mesh_go);
    auto* mesh_tf = new Transform();
    mesh_tf->local_position = {0.0f, 0.0f, 0.0f};
    mesh_go->add_component(mesh_tf);
    auto* mesh_mf = new MeshFilter();
    mesh_mf->shared_mesh = make_unit_quad_mesh();
    mesh_go->add_component(mesh_mf);
    auto* mesh_mr = new MeshRenderer();
    mesh_mr->set_shared_material(0, mat_mesh);
    mesh_go->add_component(mesh_mr);
    mesh_go->set_active_self(true);

    // Transparent particle system at (0, 0, 2): Euclidean d = 12.0 (d^2 = 144.0).
    auto* ps_go = new GameObject();
    cleanup.gos.push_back(ps_go);
    auto* ps_tf = new Transform();
    ps_tf->local_position = {0.0f, 0.0f, 2.0f};
    ps_go->add_component(ps_tf);
    auto* ps_sys = new particles::ParticleSystem();
    auto* ps_ren = new particles::ParticleSystemRenderer();
    ps_go->add_component(ps_sys);
    ps_go->add_component(ps_ren);
    ps_sys->edit().main.simulation_space = 1;
    ps_ren->set_shared_material(0, mat_part);
    ps_ren->sorting_order = 0;
    {
        particles::Particle p{};
        p.position = {0.0f, 0.0f, 2.0f};
        p.start_size = {1.0f, 1.0f, 1.0f};
        p.start_color = 0xffffffffu;
        p.start_lifetime = 5.0f;
        p.lifetime = 4.0f;
        ps_sys->particles.push_back(p);
        particles::sync_nonempty(ps_sys);
    }
    ps_go->set_active_self(true);

    // Baseline (sorting_fudge = 0): particle at d=12 draws behind mesh at d=10.
    ps_ren->sorting_fudge = 0.0f;
    dev.drawn_tags.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.drawn_tags.size(), size_t(2), "Ortho+Perspective particle fudge=0: 2 draws");
    if (dev.drawn_tags.size() == 2) {
        expect(dev.drawn_tags[0] == kTagParticle && dev.drawn_tags[1] == kTagMesh,
               "Ortho+Perspective particle fudge=0: particle (d=12) draws behind mesh (d=10)");
    }

    // With sorting_fudge = -5.0f:
    //   Linear sqrt(d^2): 12.0 - 5.0 = 7.0 < 10.0 -> particle draws AFTER (in front of) mesh!
    //   (If squared distance d^2 had stayed enabled: 144.0 - 5.0 = 139.0 > 100.0 -> wrong order!)
    ps_ren->sorting_fudge = -5.0f;
    dev.drawn_tags.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.drawn_tags.size(), size_t(2), "Ortho+Perspective particle fudge=-5: 2 draws");
    if (dev.drawn_tags.size() == 2) {
        expect(dev.drawn_tags[0] == kTagMesh && dev.drawn_tags[1] == kTagParticle,
               "Ortho+Perspective particle fudge=-5 drops from d^2 to linear sqrt(d^2) so particle draws in front");
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_resolve_transparency_sort();
    test_icalls_copy_and_instantiate();
    test_scene_cull_transparency_sorting();
    test_draw_mesh_transparency_sorting();
    test_ortho_perspective_particle_sorting_fudge();
    if (radical::test::g_failures == 0) {
        std::printf("PASS: transparency_sort_mode_test\n");
        return 0;
    }
    return 1;
}
