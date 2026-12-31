// GPU pixel tests for opaque depth-pass rendering into _CameraDepthTexture when a camera requests
// DepthTextureMode.Depth: verifies reversed-Z depth + Linear01Depth, color/depth Y alignment,
// ShadowCastingMode (Off included, ShadowsOnly excluded), SkinnedMeshRenderer skinning, _ALPHATEST_ON
// cutout clipping, Camera.Render() (render_camera_scene), and RADICAL_CAMERA_DEPTH_OPAQUES=0 fallback.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "render/camera.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "test_env.h"
#include "gfx/d3d11/hlsl.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

constexpr char kOpaqueVs[] = R"(
cbuffer Camera : register(b0) { float4x4 mvp; };
float4 main(float3 pos : POSITION) : SV_Position {
    return mul(mvp, float4(pos, 1));
}
)";

constexpr char kOpaquePs[] = R"(
float4 main() : SV_Target {
    return float4(1, 0, 0, 1);
}
)";

constexpr char kDepthBlitVs[] = R"(
cbuffer Camera : register(b0) { float4x4 mvp; };
float4 main(float3 pos : POSITION, float2 uv : TEXCOORD0, out float2 o_uv : TEXCOORD0) : SV_Position {
    o_uv = uv;
    return mul(mvp, float4(pos, 1));
}
)";

constexpr char kDepthBlitPs[] = R"(
Texture2D mainTex : register(t0);
SamplerState mainSamp : register(s0);
Texture2D depthTex : register(t1);
SamplerState depthSamp : register(s1);
cbuffer Params : register(b0) {
    float4 zbufferParams;
    float4 depthTexelSize;
};
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 col = mainTex.Sample(mainSamp, uv);
    float raw = depthTex.Sample(depthSamp, uv).r;
    float lin01 = saturate(1.0 / (zbufferParams.x * raw + zbufferParams.y));
    return float4(col.r, lin01, saturate(depthTexelSize.z / 64.0), 1.0);
}
)";

bool build_opaque_caster_shader(gfx::Device* dev, Shader& shader) {
    shader.data = std::make_shared<ShaderData>();
    auto& sd = *shader.data;
    sd.ok = true;
    sd.render_queue = 2000;
    auto& sub = sd.subshaders.emplace_back();

    // Pass 0: ForwardBase opaque color pass.
    auto& fwd = sub.passes.emplace_back();
    fwd.tags["LightMode"] = "ForwardBase";
    fwd.state.cull.value = 0;
    {
        auto& v = fwd.vs.variants.emplace_back();
        v.program = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kOpaqueVs);
        if (!v.program) return false;
        v.cbs.push_back({-1, "", 0, 64, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true}}});
    }
    {
        auto& p = fwd.ps.variants.emplace_back();
        p.program = gfx::compile_hlsl(dev, gfx::Stage::Fragment, kOpaquePs);
        if (!p.program) return false;
    }

    // Pass 1: ShadowCaster tag (triggers camera opaque depth pass).
    auto& sc = sub.passes.emplace_back();
    sc.tags["LightMode"] = "ShadowCaster";
    sc.state.cull.value = 0;  // Cull Off so quad winding stays orientation-agnostic
    return true;
}

bool build_depth_blit_shader(gfx::Device* dev, Shader& shader) {
    shader.data = std::make_shared<ShaderData>();
    auto& sd = *shader.data;
    sd.ok = true;
    auto& pass = sd.subshaders.emplace_back().passes.emplace_back();
    pass.state.cull.value = 0;
    pass.state.zwrite.value = 0;
    pass.state.ztest.value = 8;  // Always
    {
        auto& v = pass.vs.variants.emplace_back();
        v.program = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kDepthBlitVs);
        if (!v.program) return false;
        v.cbs.push_back({-1, "", 0, 64, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true}}});
    }
    {
        auto& p = pass.ps.variants.emplace_back();
        p.program = gfx::compile_hlsl(dev, gfx::Stage::Fragment, kDepthBlitPs);
        if (!p.program) return false;
        p.textures.push_back({property_id("_MainTex"), "_MainTex", 0, 0});
        p.textures.push_back({property_id("_CameraDepthTexture"), "_CameraDepthTexture", 1, 1});
        p.cbs.push_back({-1, "", 0, 32,
                         {{property_id("_ZBufferParams"), "_ZBufferParams", 0, 0, 4},
                          {property_id("_CameraDepthTexture_TexelSize"), "_CameraDepthTexture_TexelSize", 16, 0, 4}}});
    }
    return true;
}

Mesh* make_quad_mesh(float x0, float x1, float y0, float y1, float z) {
    auto* m = new Mesh();
    const Vector3 pos[4] = {{x0, y0, z}, {x0, y1, z}, {x1, y1, z}, {x1, y0, z}};
    const Vector3 norm[4] = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
    const Vector2 uv[4] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
    const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, true);
    m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(norm), 4, true);
    m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4, true);
    m->set_indices(-1, 0, idx, 6, true, 0);
    m->center = {(x0 + x1) * 0.5f, (y0 + y1) * 0.5f, z};
    m->extents = {std::fabs(x1 - x0) * 0.5f, std::fabs(y1 - y0) * 0.5f, 0.1f};
    return m;
}

MeshRenderer* add_mesh_object(const char* name, Mesh* mesh, Material* mat, int shadow_mode = 1) {
    auto* go = new GameObject();
    go->name = name;
    go->add_component(new Transform());
    go->set_active_self(true);
    auto* mf = new MeshFilter();
    mf->shared_mesh = mesh;
    go->add_component(mf);
    auto* mr = new MeshRenderer();
    mr->set_shared_material(0, mat);
    mr->shadow_casting_mode = shadow_mode;
    go->add_component(mr);
    return mr;
}

void check_pixel(gfx::Device* dev, RenderTexture& rt, int x, int y, int exp_r, int exp_g, int exp_b, int tol,
                 const char* label) {
    std::vector<uint8_t> px;
    const bool read_ok = dev->read_pixels(rt.color.get(), x, y, 1, 1, px);
    const bool ok = read_ok && px.size() == 4 && std::abs(int(px[0]) - exp_r) <= tol &&
                    std::abs(int(px[1]) - exp_g) <= tol && std::abs(int(px[2]) - exp_b) <= tol;
    if (!ok && px.size() == 4) {
        std::printf("  pixel(%d,%d) got (%u,%u,%u) expected (%d,%d,%d) +/- %d\n", x, y, px[0], px[1], px[2], exp_r,
                    exp_g, exp_b, tol);
    }
    expect(ok, label);
}

int run_far_fallback_test() {
    test::set_env("RADICAL_WINDOW", "hidden");
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_CAMERA_DEPTH_OPAQUES", "0");
    gfx::Device* dev = device();
    if (!dev) return 77;

    Shader opaque_sh, blit_sh;
    if (!build_opaque_caster_shader(dev, opaque_sh) || !build_depth_blit_shader(dev, blit_sh)) return 1;
    Material opaque_mat, blit_mat;
    opaque_mat.name = "FallbackOpaqueMat";
    opaque_mat.shader = &opaque_sh;
    blit_mat.shader = &blit_sh;

    RenderTexture target, post_out;
    target.width = target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    post_out.width = post_out.height = 64;
    post_out.color_format = fmt::R8G8B8A8_UNorm;
    if (!target.create() || !post_out.create()) return 1;

    auto* cam_go = new GameObject();
    cam_go->name = "FallbackCam";
    cam_go->add_component(new Transform());
    cam_go->set_active_self(true);
    auto* cam = new Camera();
    cam_go->add_component(cam);
    cam->target_texture = &target;
    cam->near_clip = 1.0f;
    cam->far_clip = 20.0f;
    cam->field_of_view = 60.0f;
    cam->clear_flags = 2;
    cam->background = {0, 0, 0, 1};
    cam->allow_hdr = false;
    cam->depth_texture_mode = 1;

    Mesh* q = make_quad_mesh(-2.0f, 2.0f, -2.0f, 2.0f, 4.0f);
    add_mesh_object("FullQuad", q, &opaque_mat);

    const int32_t depth_id = property_id("_CameraDepthTexture");
    Texture* bound_tex = nullptr;
    CameraHooks hooks;
    hooks.image_effect_count = [](Camera*) { return 1; };
    hooks.image_effect = [&](Camera*, int, RenderTexture* src, RenderTexture*) {
        if (const PropValue* pv = global_properties().find(depth_id)) bound_tex = pv->texture();
        blit(src, &post_out, &blit_mat, 0);
    };
    render_frame({cam}, hooks, "far_fallback");

    expect(bound_tex && bound_tex->class_id == ClassID::Texture2D && bound_tex->width == 1 && bound_tex->height == 1,
           "RADICAL_CAMERA_DEPTH_OPAQUES=0 keeps 1x1 far-plane Texture2D");
    // Color is red (255), depth stays far plane (Linear01Depth == 1.0 -> 255), texelSize.z == 1 -> ~4.
    check_pixel(dev, post_out, 32, 32, 255, 255, 4, 4, "RADICAL_CAMERA_DEPTH_OPAQUES=0 leaves far-plane depth");
    return g_failures ? 1 : 0;
}

int run_main_tests() {
    test::set_env("RADICAL_WINDOW", "hidden");
    test::set_env("RADICAL_AUDIO", "null");
    gfx::Device* dev = device();
    if (!dev) return 77;

    Shader opaque_sh, blit_sh;
    if (!build_opaque_caster_shader(dev, opaque_sh) || !build_depth_blit_shader(dev, blit_sh)) return 1;
    Material opaque_mat, blit_mat;
    opaque_mat.name = "OpaqueWallMat";
    opaque_mat.shader = &opaque_sh;
    blit_mat.shader = &blit_sh;

    RenderTexture target, post_out;
    target.width = target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    post_out.width = post_out.height = 64;
    post_out.color_format = fmt::R8G8B8A8_UNorm;
    if (!target.create() || !post_out.create()) return 1;

    auto* cam_go = new GameObject();
    cam_go->name = "Main Camera";
    cam_go->add_component(new Transform());
    cam_go->set_active_self(true);
    auto* cam = new Camera();
    cam_go->add_component(cam);
    cam->target_texture = &target;
    cam->near_clip = 1.0f;
    cam->far_clip = 20.0f;
    cam->field_of_view = 60.0f;
    cam->clear_flags = 2;
    cam->background = {0, 0, 0, 1};
    cam->allow_hdr = false;
    cam->depth_texture_mode = 1;  // DepthTextureMode.Depth

    // 1. Left-side opaque quad at z = 4.0 (Linear01Depth = 4 / 20 = 0.20 -> G ~ 51)
    //    and top-right opaque quad at z = 10.0 (Linear01Depth = 10 / 20 = 0.50 -> G ~ 128).
    //    (At fov 60, half-extent at z=4 is ~2.31, at z=10 is ~5.77.)
    Mesh* left_mesh = make_quad_mesh(-2.2f, -0.3f, -2.0f, 2.0f, 4.0f);
    add_mesh_object("LeftWall", left_mesh, &opaque_mat, 1);
    Mesh* top_right_mesh = make_quad_mesh(0.8f, 5.2f, 0.8f, 5.2f, 10.0f);
    MeshRenderer* top_right_mr = add_mesh_object("TopRightWall", top_right_mesh, &opaque_mat, 1);

    const int32_t depth_id = property_id("_CameraDepthTexture");
    Texture* bound_tex = nullptr;
    auto render_with_depth_blit = [&](const char* label, bool hide_before_draw = false) {
        bound_tex = nullptr;
        CameraHooks hooks;
        if (hide_before_draw)
            hooks.pre_render = [&](Camera*) { set_renderer_shadow_casting_mode(top_right_mr, 3); };
        hooks.image_effect_count = [](Camera*) { return 1; };
        hooks.image_effect = [&](Camera*, int, RenderTexture* src, RenderTexture*) {
            if (const PropValue* pv = global_properties().find(depth_id)) bound_tex = pv->texture();
            blit(src, &post_out, &blit_mat, 0);
        };
        render_frame({cam}, hooks, label);
    };

    render_with_depth_blit("opaque_basic");
    expect(bound_tex && bound_tex->class_id == ClassID::RenderTexture && bound_tex->width == 64 &&
               bound_tex->height == 64,
           "_CameraDepthTexture is a 64x64 RenderTexture when opaque shadow casters are visible");
    // Left half (x=16, y=32): color red=255, Linear01Depth=0.20 (51), texelSize.z=64 (255).
    check_pixel(dev, post_out, 16, 32, 255, 51, 255, 4, "left opaque mesh writes real depth (z=4 -> Linear01Depth 0.20)");
    // Top-right quadrant (y=48 in D3D11 RT row order = v=0.75 = top of view): color red=255, Linear01Depth=0.50 (128).
    check_pixel(dev, post_out, 48, 48, 255, 128, 255, 4,
                "top-right opaque mesh writes real depth (z=10 -> Linear01Depth 0.50, Y aligned with color)");
    // Bottom-right quadrant (y=16 = v=0.25 = bottom of view): background -> color=0, far plane=255.
    check_pixel(dev, post_out, 48, 16, 0, 255, 255, 2, "empty bottom-right holds far plane (Linear01Depth 1.0)");

    // 2. Check the scene renderer and a queued copy in the bottom-right quadrant independently.
    Matrix4 bottom_right = Matrix4::identity();
    bottom_right.at(1, 3) = -6.0f;
    top_right_mr->shadow_casting_mode = 0;
    queue_mesh(top_right_mesh, 0, bottom_right, &opaque_mat, 0, cam, nullptr, 0);
    render_with_depth_blit("shadow_mode_off");
    check_pixel(dev, post_out, 48, 48, 255, 128, 255, 4, "ShadowCastingMode.Off still writes into _CameraDepthTexture");
    check_pixel(dev, post_out, 48, 16, 255, 128, 255, 4, "queued mesh with shadows off writes color and depth");

    render_with_depth_blit("shadow_mode_in_pre_render", true);
    check_pixel(dev, post_out, 48, 48, 0, 255, 255, 2, "ShadowsOnly in OnPreRender hides the culled mesh");
    queue_mesh(top_right_mesh, 0, bottom_right, &opaque_mat, 0, cam, nullptr, 3);
    render_with_depth_blit("shadow_mode_shadows_only");
    check_pixel(dev, post_out, 48, 48, 0, 255, 255, 2, "ShadowsOnly renderer leaves camera color and depth clear");
    check_pixel(dev, post_out, 48, 16, 0, 255, 255, 2, "queued ShadowsOnly mesh leaves camera color and depth clear");
    top_right_mr->enabled = false;

    // 3. SkinnedMeshRenderer writes depth at its bone-deformed world position (bottom-right at z = 5 -> 0.25 -> 64).
    //    Use 2 bones with 0.5/0.5 weights so the full CPU skinning path is exercised.
    Mesh* skin_mesh = make_quad_mesh(-1.2f, 1.2f, -1.2f, 1.2f, 0.0f);
    const float weights[4][4] = {{0.5f, 0.5f, 0, 0}, {0.5f, 0.5f, 0, 0}, {0.5f, 0.5f, 0, 0}, {0.5f, 0.5f, 0, 0}};
    const uint32_t bidx[4][4] = {{0, 1, 0, 0}, {0, 1, 0, 0}, {0, 1, 0, 0}, {0, 1, 0, 0}};
    skin_mesh->set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(weights), 4);
    skin_mesh->set_channel(13, gfx::AttribFormat::UInt32, 4, reinterpret_cast<const uint8_t*>(bidx), 4);
    skin_mesh->set_bind_poses({Matrix4::identity(), Matrix4::identity()});

    auto* bone0_go = new GameObject();
    bone0_go->name = "SkinBone0";
    auto* bone0_tf = new Transform();
    bone0_tf->local_position = {1.5f, -1.5f, 4.0f};
    bone0_go->add_component(bone0_tf);
    bone0_go->set_active_self(true);

    auto* bone1_go = new GameObject();
    bone1_go->name = "SkinBone1";
    auto* bone1_tf = new Transform();
    bone1_tf->local_position = {1.5f, -1.5f, 6.0f};  // 50/50 blend with bone0 -> z = 5.0
    bone1_go->add_component(bone1_tf);
    bone1_go->set_active_self(true);

    auto* skin_go = new GameObject();
    skin_go->name = "SkinnedChar";
    skin_go->add_component(new Transform());
    skin_go->set_active_self(true);
    auto* smr = new SkinnedMeshRenderer();
    smr->mesh_id = skin_mesh->instance_id;
    smr->set_shared_material(0, &opaque_mat);
    smr->bone_ids = {bone0_tf->instance_id, bone1_tf->instance_id};
    smr->root_bone_id = bone0_tf->instance_id;
    smr->set_custom_bounds({0, 0, 0}, {10, 10, 10});
    skin_go->add_component(smr);

    render_with_depth_blit("skinned_mesh");
    check_pixel(dev, post_out, 48, 16, 255, 64, 255, 5,
                "SkinnedMeshRenderer writes depth at bone-transformed pose (z=5 -> Linear01Depth 0.25)");
    smr->enabled = false;

    // 4. Cutout material (_ALPHATEST_ON): opaque left texel writes depth, transparent right texel stays far plane.
    auto* cutout_tex = new Texture2D();
    cutout_tex->name = "CutoutMask";
    cutout_tex->filter = 0;  // Point
    cutout_tex->wrap_u = cutout_tex->wrap_v = 1;
    cutout_tex->width = 2;
    cutout_tex->height = 1;
    cutout_tex->pixels = {255, 255, 255, 255, 255, 255, 255, 0};  // u < 0.5 opaque, u >= 0.5 transparent
    cutout_tex->dirty = true;

    Material cutout_mat;
    cutout_mat.name = "CutoutFenceMat";
    cutout_mat.shader = &opaque_sh;
    cutout_mat.render_queue = 2450;
    cutout_mat.keywords = {"_ALPHATEST_ON"};
    cutout_mat.props.set_texture(property_id("_MainTex"), cutout_tex);
    cutout_mat.props.set_float(property_id("_Cutoff"), 0.5f);

    // Covers right half x in [0.2, 2.6], y in [-1.5, 1.5] at z = 5.0 (Linear01Depth = 0.25 -> 64).
    // u = 0..0.5 maps to x in [0.2, 1.4] (opaque), u = 0.5..1.0 maps to x in [1.4, 2.6] (clipped).
    Mesh* cutout_mesh = make_quad_mesh(0.2f, 2.6f, -1.5f, 1.5f, 5.0f);
    MeshRenderer* cutout_mr = add_mesh_object("CutoutFence", cutout_mesh, &cutout_mat, 1);

    render_with_depth_blit("cutout_alpha_test");
    check_pixel(dev, post_out, 40, 32, 255, 64, 255, 5, "cutout opaque half writes real depth (z=5 -> 0.25)");
    check_pixel(dev, post_out, 56, 32, 255, 255, 255, 4, "cutout clipped alpha half leaves far plane in depth");
    cutout_mr->enabled = false;

    // 5. Camera.Render() (render_camera_scene) also populates _CameraDepthTexture cleanly and restores global state.
    RenderTexture manual_out;
    manual_out.width = manual_out.height = 64;
    manual_out.color_format = fmt::R8G8B8A8_UNorm;
    if (!manual_out.create()) return 1;
    auto depth_is_unbound = [&]() {
        const PropValue* pv = global_properties().find(depth_id);
        return !pv || (pv->type() == PropValue::Type::Texture && pv->texture() == nullptr);
    };
    render_camera_scene(cam);
    expect(depth_is_unbound(),
           "render_camera_scene restores _CameraDepthTexture to unbound after Camera.Render()");

    // Verify depth is also populated when sampled during render_object (in-scene pass before OnRenderImage),
    // and that repeated frames with an opaque depth RT do not bump global_properties().layout_version().
    bool saw_rt_in_render_object = false;
    const uint64_t lv_before_steady = global_properties().layout_version();
    for (int f = 0; f < 3; ++f) {
        CameraHooks hooks;
        hooks.render_object = [&](Camera*) {
            if (const PropValue* pv = global_properties().find(depth_id)) {
                Texture* t = pv->texture();
                saw_rt_in_render_object = t && t->class_id == ClassID::RenderTexture && t->gpu() != nullptr;
            }
        };
        render_frame({cam}, hooks, "render_object_check");
    }
    expect(saw_rt_in_render_object, "_CameraDepthTexture RenderTexture is bound and GPU-ready during render_object");
    expect(depth_is_unbound(), "_CameraDepthTexture is cleared after render_frame");
    expect(global_properties().layout_version() == lv_before_steady,
           "repeated opaque depth camera frames do not bump global_properties().layout_version()");

    return g_failures ? 1 : 0;
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "far-fallback") == 0) {
        return run_far_fallback_test();
    }
    return run_main_tests();
}
