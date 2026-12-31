// Pixel tests for players that retain RenderingPath.DeferredLighting. No Unity shaders or data.
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "assets/settings.h"
#include "particles/particles.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/shader.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "test_env.h"
#include "gfx/d3d11/hlsl.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::render;

namespace radical::render::detail {
LightScissorResult prepass_light_scissor(const PrepassLight& light, const Matrix4& cam_view,
                                         const Matrix4& cam_proj_gpu, bool flip, const gfx::Viewport& buf_vp,
                                         int buf_w, int buf_h);
}  // namespace radical::render::detail

namespace {

int failures = 0;
void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}

constexpr char vertex[] = R"(
cbuffer Camera : register(b0) { float4x4 mvp; float4 proj; };
float4 main(float3 pos : POSITION, out float2 uv : TEXCOORD0) : SV_Position {
    float4 p = mul(mvp, float4(pos, 1));
    uv = p.xy / p.w * float2(0.5, proj.x * 0.5) + 0.5;
    return p;
}
)";

constexpr char base[] = R"(
cbuffer Surface : register(b0) { float4 testNormal; };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    clip(uv.x - 0.125);
    if (any(testNormal)) return float4(testNormal.xyz * 0.5 + 0.5, testNormal.w);
    return float4(0.5, 0.5, uv.y > 0.65, 0.25);
}
)";

constexpr char final_source[] = R"(
Texture2D bufferTex : register(t0);
SamplerState samp : register(s0);
Texture2D atlas : register(t1);
Texture2D cameraNormals : register(t2);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 light = bufferTex.Sample(samp, uv);
#ifndef HDR
    light = -log2(max(light, 0.001));
#endif
#ifdef BAKED
    float4 ns = cameraNormals.Sample(samp, uv);
    return float4(light.r, ns.a, atlas.Load(int3(0, 0, 0)).r * (1 - ns.b), 1);
#else
    return float4(light.r, light.a, 0.25, 1);
#endif
}
)";

constexpr char particle_vertex[] = R"(
cbuffer Camera : register(b0) { float4x4 mvp; float4 proj; };
float4 main(float3 pos : POSITION, float3 normal : NORMAL, float4 color : COLOR,
            out float4 encoded : TEXCOORD0) : SV_Position {
    encoded = float4(normal * 0.5 + 0.5, color.a);
    return mul(mvp, float4(pos, 1));
}
)";
constexpr char particle_base[] = R"(
float4 main(float4 pos : SV_Position, float4 encoded : TEXCOORD0) : SV_Target { return encoded; }
)";
constexpr char particle_final[] = R"(
Texture2D cameraNormals : register(t0);
cbuffer Parameters : register(b0) { float offset; };
float4 main(float4 pos : SV_Position, float4 encoded : TEXCOORD0) : SV_Target {
    float4 n = cameraNormals.Load(int3(pos.xy, 0));
    return float4(n.r, n.g, n.b + offset, 1);
}
)";

bool make_shader(gfx::Device* dev, Shader& shader, bool particles = false) {
    shader.data = std::make_shared<ShaderData>();
    auto& sd = *shader.data;
    sd.ok = true;
    sd.keyword_names = {"UNITY_HDR_ON", "LIGHTMAP_ON"};
    auto& passes = sd.subshaders.emplace_back().passes;
    std::shared_ptr<gfx::Program> vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, particles ? particle_vertex : vertex);
    if (!vs) return false;
    for (const char* mode : {"PrePassBase", "PrePassFinal"}) {
        auto& pass = passes.emplace_back();
        pass.tags["LIGHTMODE"] = mode;
        pass.state.cull.value = 0;
        auto& v = pass.vs.variants.emplace_back();
        v.program = vs;
        v.cbs.push_back({-1, "", 0, 80, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                        {property_id("_ProjectionParams"), "_ProjectionParams", 64, 0, 4}}});
    }
    auto& normal = passes.front().ps.variants.emplace_back();
    normal.program = gfx::compile_hlsl(dev, gfx::Stage::Fragment, particles ? particle_base : base);
    if (!normal.program) return false;
    if (!particles)
        normal.cbs.push_back({-1, "", 0, 16, {{property_id("_TestNormal"), "_TestNormal", 0, 0, 4}}});
    auto& final = passes.back();
    final.state.ztest.value = 3;
    final.state.zwrite.value = 0;
    if (particles) {
        auto& v = final.ps.variants.emplace_back();
        v.program = gfx::compile_hlsl(dev, gfx::Stage::Fragment, particle_final);
        v.textures.push_back({property_id("_CameraNormalsTexture"), "_CameraNormalsTexture", 0, -1});
        v.cbs.push_back({-1, "", 0, 16, {{property_id("_Offset"), "_Offset", 0, 0, 1}}});
        return v.program != nullptr;
    }
    for (int i = 0; i < 4; ++i) {
        auto& v = final.ps.variants.emplace_back();
        std::string source;
        v.textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
        if (i & 1) {
            v.keywords.push_back(0);
            source += "#define HDR\n";
        }
        if (i & 2) {
            v.keywords.push_back(1);
            source += "#define BAKED\n";
            v.textures.push_back({property_id("unity_Lightmap"), "unity_Lightmap", 1, -1});
            v.textures.push_back({property_id("_CameraNormalsTexture"), "_CameraNormalsTexture", 2, -1});
        }
        source += final_source;
        v.program = gfx::compile_hlsl(dev, gfx::Stage::Fragment, source.c_str());
        if (!v.program) return false;
    }
    return true;
}

}  // namespace

RADICAL_TEST_MAIN() {
    test::set_env("RADICAL_WINDOW", "hidden");
    test::set_env("RADICAL_AUDIO", "null");
    auto* dev = device();
    if (!dev) return 77;
    Shader shader;
    if (!make_shader(dev, shader)) return 1;
    auto& settings = const_cast<assets::Settings&>(assets::settings());
    settings.tier_use_hdr = true;
    settings.active_color_space = 0;
    RenderTexture target;
    target.width = target.height = 64;
    target.color_format = fmt::R8G8B8A8_UNorm;
    target.depth_format = fmt::D24_UNorm_S8_UInt;
    if (!target.create()) return 1;
    GameObject camera_object;
    Transform camera_pose;
    Camera camera;
    camera_object.add_component(&camera_pose);
    camera_object.add_component(&camera);
    camera.target_texture = &target;
    camera.orthographic = false;
    camera.allow_hdr = false;
    camera.rendering_path = Camera::DeferredLighting;
    camera.background = {1, 0, 0, 1};
    Mesh mesh;
    const Vector3 quad[] = {{-3, -3, 2}, {-3, 3, 2}, {3, 3, 2}, {3, -3, 2}};
    const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
    mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(quad), 4);
    mesh.set_indices(-1, 0, indices, 6, true, 0);
    Material mat;
    mat.shader = &shader;
    GameObject sun;
    Transform transform;
    Light light;
    sun.add_component(&transform);
    sun.add_component(&light);
    light.type = Light::Directional;
    light.intensity = 0.5f;
    light.culling_mask = 1;
    auto queue = [&](int layer = 0, float z = 0) {
        Matrix4 world = Matrix4::identity();
        world.m[14] = z;
        queue_mesh(&mesh, 0, world, &mat, layer, &camera, nullptr);
    };
    auto pixel = [&](int x, int y, int r, int g, int b, const char* label) {
        std::vector<uint8_t> px;
        auto* rt = static_cast<RenderTexture*>(camera.target_texture);
        bool ok = dev->read_pixels(rt ? rt->color.get() : nullptr, x, y, 1, 1, px);
        ok = ok && px.size() == 4 && std::abs(int(px[0]) - r) <= 3 && std::abs(int(px[1]) - g) <= 3 &&
             std::abs(int(px[2]) - b) <= 3;
        if (!ok && px.size() == 4) std::printf("got %u %u %u, expected %d %d %d\n", px[0], px[1], px[2], r, g, b);
        expect(ok, label);
    };
    queue();
    queue(0, 1);
    const auto start = gfx::counters().draws;
    render_camera_scene(&camera);
    expect(gfx::counters().draws == start + 5, "two bases share one resolve before their two finals");
    pixel(32, 32, 128, 127, 64, "LDR decoded diffuse and specular");
    pixel(32, 56, 0, 0, 64, "authored back-facing normal");
    pixel(2, 32, 255, 0, 0, "base clip leaves camera clear");
    // Cross the shader's fixed-size group boundary. Extra groups multiply logarithmic
    // values, including alpha, but add linear values.
    {
        Light extra[32];
        for (Light& l : extra) {
            l.type = Light::Directional;
            l.intensity = 1.0f / 128;
            sun.add_component(&l);
        }
        for (bool hdr : {false, true}) {
            camera.allow_hdr = hdr;
            queue();
            render_camera_scene(&camera);
            pixel(32, 32, 191, 190, 64, hdr ? "additive HDR groups" : "multiplicative LDR groups");
        }
    }
    camera.allow_hdr = true;
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 128, 127, 64, "linear HDR illumination");
    queue(0, 1);
    queue(1);
    render_camera_scene(&camera);
    pixel(32, 32, 0, 0, 64, "near excluded layer occludes lit background");
    light.type = Light::Point;
    light.range = 10;
    light.intensity = 1;
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 128, 127, 64, "point attenuation at reconstructed depth two");
    queue(0, 2);
    render_camera_scene(&camera);
    pixel(32, 32, 51, 51, 64, "point attenuation at reconstructed depth four");
    // Unity 2020.3.49f1, 60-degree camera, 64-square HDR target, quad at Z=2.
    // Compare the two light-buffer channels before material tint or albedo.
    light.type = Light::Spot;
    light.spot_angle = 40;
    light.inner_spot_angle = 5;
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 128, 128, 64, "spot centre matches point falloff");
    pixel(48, 32, 62, 17, 64, "spot cone attenuates diffuse and specular");
    pixel(50, 32, 14, 3, 64, "spot penumbra near rim");
    pixel(52, 32, 0, 0, 64, "outside spot cone");
    light.spot_angle = 60;
    camera.allow_hdr = false;
    queue();
    render_camera_scene(&camera);
    pixel(58, 32, 50, 2, 64, "spot angle controls projected falloff in LDR");
    camera.allow_hdr = true;
    light.spot_angle = 150;
    light.range = 4;
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 35, 35, 64, "wide spot uses squared world distance");
    pixel(32, 56, 0, 0, 64, "spot respects authored back-facing normal");
    light.range = 1.99f;
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 0, 0, 64, "spot range cutoff");
    light.range = 10;
    transform.set_local_rotation({0, 1, 0, 0});
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 0, 0, 64, "behind spot apex");
    transform.set_local_rotation({0, 0, 0, 1});
    queue(1);
    render_camera_scene(&camera);
    pixel(32, 32, 0, 0, 64, "spot excludes masked layer");
    {
        Texture2D cookie;
        auto& scene = active_render_settings();
        scene.spot_cookie_id = scene.default_spot_cookie_id = cookie.instance_id;
        scene.changed();
        queue();
        render_camera_scene(&camera);
        pixel(32, 32, 128, 128, 64, "built-in spot cookie uses the measured cone");
        scene.default_spot_cookie_id = 0;
        scene.changed();
        queue();
        render_camera_scene(&camera);
        pixel(32, 32, 0, 0, 64, "custom cookie cannot leak unmasked spot light");
        scene.spot_cookie_id = 0;
        scene.changed();
    }
    light.type = Light::Directional;
    light.intensity = 0.5f;
    int w, h;
    dev->backbuffer_size(w, h);
    {
        GameObject go;
        Transform tr;
        MeshFilter filter;
        MeshRenderer renderer;
        filter.shared_mesh = &mesh;
        renderer.set_shared_material(0, &mat);
        go.add_component(&tr);
        go.add_component(&filter);
        go.add_component(&renderer);
        Texture2D atlas;
        atlas.width = atlas.height = 1;
        atlas.texture_format = fmt::tex::RGBA32;
        atlas.pixels.assign(4, 190);
        set_lightmaps({{atlas.instance_id}});
        renderer.set_lightmap({0, {1, 1, 0, 0}});
        render_camera_scene(&camera);
        pixel(32, 32, 128, 64, 190, "lightmapped mesh gets atlas, shininess and direct light");
        renderer.rendering_layer_mask = 2;
        render_camera_scene(&camera);
        pixel(32, 32, 0, 64, 190, "renderer light mask excludes direct light only");
        pixel(32, 56, 0, 64, 0, "authored normals available with no matching realtime light");
        camera.target_texture = nullptr;
        camera.rect = {0.25f, 0.25f, 0.5f, 0.5f};
        render_camera_scene(&camera);
        pixel(w / 2, h / 3, 0, 64, 0, "projected normals for back buffer subviewport");
        pixel(w / 2, 2 * h / 3, 0, 64, 190, "projected normals preserve orientation without lights");
        reset_lightmaps();
    }
    queue();
    render_camera_scene(&camera);
    pixel(w / 2, h / 2, 128, 127, 64, "back buffer depth and subviewport");
    pixel(w / 2, h / 3, 0, 0, 64, "back buffer screen UV orientation");
    camera.target_texture = &target;
    camera.rect = {0, 0, 1, 1};
    gfx::inject_texture_failures(1);
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 0, 0, 64, "failed scratch allocation uses zero light and authored final");
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 128, 127, 64, "next draw recovers and restores camera target");
    {
        light.shadows = 1;
        // A small quad one unit in front of the receiver, hidden from the camera.
        Matrix4 blocker = Matrix4::scale(0.08f, 0.08f, 1);
        blocker.m[14] = -1;
        auto shadow_scene = [&](bool receive = true, int layer = 0) {
            queue_mesh(&mesh, 0, blocker, &mat, layer, &camera, nullptr, 3, true);
            queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, nullptr, 1, receive);
            render_camera_scene(&camera);
        };
        gfx::inject_texture_failures(1);
        shadow_scene();
        pixel(32, 32, 128, 127, 64, "shadow allocation failure keeps direct light and hides ShadowsOnly");
        shadow_scene();
        pixel(32, 32, 0, 0, 64, "directional shadow suppresses diffuse and specular");
        pixel(48, 32, 128, 92, 64, "no self-shadow outside blocker");
        {
            // Unity 2020.3 D3D11, 512-square target, 60 degree perspective, shadow distance 100.
            // Read back unity_ShadowSplitSpheres, _LightSplitsFar and the depth atlas dimensions
            // in a LightEvent.BeforeScreenspaceMask command buffer.
            auto& quality = settings.cascades;
            assets::set_shadow_distance(100);
            quality = {4, 1, 2, 0.25f, {0.1f, 0.3f, 0.6f}};
            RenderTexture large;
            large.width = large.height = 512;
            camera.target_texture = &large;
            render::detail::Queued q{};
            q.mesh = &mesh;
            q.material = &mat;
            q.matrix = Matrix4::identity();
            std::vector<render::detail::Item> items(1);
            items[0].q = &q;
            const auto& sun_map = render::detail::g_legacy_shadow;
            auto inspect = [&](int count, int width, int height) {
                render::detail::render_legacy_shadow(&camera, items);
                return sun_map.count == count && sun_map.map && sun_map.map->desc.width == width &&
                       sun_map.map->desc.height == height;
            };
            expect(inspect(4, 1024, 1024), "four square tiles on High");
            const auto* tiles = sun_map.tiles;
            expect(sun_map.stable && std::abs(tiles[0].split.z - 6.42231f) < 0.001f &&
                       std::abs(tiles[0].split.w - 37.54269f) < 0.01f &&
                       std::abs(tiles[1].split.z - 21.62032f) < 0.001f &&
                       std::abs(tiles[2].split.z - 42.94064f) < 0.001f &&
                       std::abs(tiles[3].split.z - 71.36773f) < 0.001f &&
                       std::abs(tiles[3].split.w - 3395.569f) < 0.1f &&
                       std::abs(tiles[0].world_to_clip.m[0] * 0.25f - 0.04002f) < 0.00002f,
                   "stable sphere centres, squared radii and padded atlas transform match Unity");
            quality.count = 2;
            expect(inspect(2, 1024, 512) && std::abs(tiles[0].split.z - 15.30578f) < 0.001f &&
                       std::abs(tiles[0].split.w - 225.2334f) < 0.01f, "two stable tiles share a single atlas row");
            camera.aspect = 16.0f / 9;
            expect(inspect(2, 1024, 512) && std::abs(tiles[1].split.z - 56.90936f) < 0.001f &&
                       std::abs(tiles[1].split.w - 4491.495f) < 0.1f, "widescreen StableFit uses the frustum diagonal");
            camera.aspect = 0;
            quality.projection = 0;
            expect(inspect(2, 1024, 512) && !sun_map.stable && std::abs(tiles[0].split.w - 25.225f) < 0.001f,
                   "CloseFit splits from camera near to shadow distance");
            camera_pose.set_local_position({-3, 2, 2});
            camera_pose.set_local_rotation({0, 0.70710678f, 0, 0.70710678f});
            expect(inspect(2, 1024, 512) && std::abs(tiles[0].split.x - 1) < 0.001f &&
                       std::abs(tiles[0].split.w - 22.225f) < 0.001f, "CloseFit depth follows the camera pose");
            camera_pose.set_local_rotation({0, 0, 0, 1});
            camera_pose.set_local_position({});
            quality.count = 4;
            quality.resolution = 1;
            expect(inspect(4, 512, 512) && std::abs(tiles[0].split.w - 10.27f) < 0.001f &&
                       std::abs(tiles[1].split.w - 30.21f) < 0.001f && std::abs(tiles[2].split.w - 60.12f) < 0.001f &&
                       tiles[3].split.w == 100, "four CloseFit planes on Medium");
            quality.split4.y = 0;
            expect(inspect(1, 2048, 2048), "unordered splits fall back to a single map");
            {
                // Per-light shadowResolution and shadowCustomResolution overrides across
                // cascaded directional, single-map directional, spot, and point lights.
                const int max_side = dev->max_texture_side();
                const int dir_cap = std::min(4096, max_side);
                quality = {4, 1, 2, 0.25f, {0.1f, 0.3f, 0.6f}};
                light.shadow_resolution = -1;
                light.shadow_custom_resolution = -1;
                expect(inspect(4, 1024, 1024), "cascaded directional follows QualitySettings when FromQualitySettings");
                light.shadow_resolution = 3;  // VeryHigh overrides High QualitySettings
                expect(inspect(4, 2048, 2048), "cascaded directional VeryHigh override doubles atlas size");
                light.shadow_resolution = 0;  // Low overrides High QualitySettings
                expect(inspect(4, 256, 256), "cascaded directional Low override shrinks atlas size");
                light.shadow_custom_resolution = 300;
                expect(inspect(4, 512, 512), "cascaded directional custom resolution rounds up to next power of two");
                light.shadow_custom_resolution = 64;
                expect(inspect(4, 128, 128), "cascaded directional custom resolution clamps to 128 minimum");
                light.shadow_custom_resolution = 10000;
                expect(inspect(4, dir_cap, dir_cap), "cascaded directional custom resolution respects upper cap");
                light.shadow_custom_resolution = 0;
                expect(inspect(4, 256, 256), "non-positive custom resolution falls back to light shadowResolution");

                quality.count = 1;
                light.shadow_custom_resolution = -1;
                light.shadow_resolution = 0;
                expect(inspect(1, 512, 512), "single-map directional honors Low shadowResolution");
                light.shadow_resolution = 3;
                expect(inspect(1, dir_cap, dir_cap), "single-map directional honors VeryHigh shadowResolution");
                light.shadow_custom_resolution = 300;
                expect(inspect(1, 512, 512), "single-map directional honors custom resolution");
                light.shadow_resolution = -1;
                light.shadow_custom_resolution = -1;
                expect(inspect(1, 2048, 2048), "single-map directional default stays 2048");

                const auto& spot_map = render::detail::g_legacy_spot_shadow;
                auto inspect_spot = [&](int side) {
                    render::detail::render_legacy_shadow(&camera, items);
                    return spot_map.map && spot_map.map->desc.width == side && spot_map.map->desc.height == side;
                };
                const float saved_spot_angle = light.spot_angle;
                light.type = Light::Spot;
                light.range = 10;
                light.spot_angle = 90;
                note_light_changed();
                quality.resolution = 2;
                light.shadow_resolution = -1;
                light.shadow_custom_resolution = -1;
                expect(inspect_spot(2048), "spot shadow follows High QualitySettings");
                light.shadow_resolution = 0;
                expect(inspect_spot(512), "spot shadow Low override shrinks map to 512");
                light.shadow_resolution = 3;
                expect(inspect_spot(dir_cap), "spot shadow VeryHigh override grows map to 4096");
                light.shadow_custom_resolution = 300;
                expect(inspect_spot(512), "spot shadow custom resolution rounds to next power of two");
                light.shadow_custom_resolution = 10000;
                expect(inspect_spot(dir_cap), "spot shadow custom resolution respects cap");

                const auto& point_maps = render::detail::g_legacy_point_shadows;
                auto capped_point_face = [&](int target) {
                    int f = target;
                    while (f > 64 && 6 * f > max_side) f /= 2;
                    return f;
                };
                auto inspect_point = [&](int target_face) {
                    const int f = capped_point_face(target_face);
                    render::detail::render_legacy_shadow(&camera, items);
                    return point_maps.count == 1 && point_maps.face_size == f && point_maps.map &&
                           point_maps.map->desc.width == 6 * f && point_maps.map->desc.height == f;
                };
                light.type = Light::Point;
                note_light_changed();
                light.shadow_resolution = -1;
                light.shadow_custom_resolution = -1;
                expect(inspect_point(512), "point shadow follows High QualitySettings (512 face)");
                light.shadow_resolution = 0;
                expect(inspect_point(128), "point shadow Low override shrinks face to 128");
                light.shadow_resolution = 3;
                expect(inspect_point(1024), "point shadow VeryHigh override grows face to 1024");
                light.shadow_custom_resolution = 250;
                expect(inspect_point(256), "point shadow custom resolution rounds to next power of two");
                light.shadow_custom_resolution = 10000;
                expect(inspect_point(2048), "point shadow custom resolution respects 2048 and max_side caps");

                light.type = Light::Directional;
                light.spot_angle = saved_spot_angle;
                light.shadow_resolution = -1;
                light.shadow_custom_resolution = -1;
                note_light_changed();
            }
            camera.target_texture = &target;
            quality = {4, 0, 3, 0.25f, {0.1f, 0.3f, 0.6f}};
            auto at_depth = [&](float z) {
                Matrix4 occluder = Matrix4::scale(0.04f * z, 0.04f * z, 1);
                occluder.m[14] = -1;
                Matrix4 receiver = Matrix4::scale(z, z, 1);
                receiver.m[14] = z - 2;
                queue_mesh(&mesh, 0, occluder, &mat, 0, &camera, nullptr, 3, true);
                queue_mesh(&mesh, 0, receiver, &mat, 0, &camera, nullptr, 0, true);
                render_camera_scene(&camera);
            };
            // Only the selected CloseFit tile has a receiver. The upstream blocker at z=1
            // must still draw in that tile, even when the first three are empty.
            for (float z : {2.f, 18.f, 46.f, 80.f}) {
                at_depth(z);
                pixel(32, 32, 0, 0, 64, "CloseFit receiver samples its own tile");
                pixel(48, 32, 128, 92, 64, "outside the blocker in each tile");
            }
            at_depth(90);
            pixel(32, 32, 64, 64, 64, "CloseFit shadow fades at axial distance 90 of 100");
            quality.projection = 1;
            at_depth(90);
            pixel(32, 32, 64, 64, 64, "StableFit shadow fades relative to its offset centre");
            light.shadows = 2;
            at_depth(80);
            pixel(32, 32, 0, 0, 64, "soft fourth stable cascade with off-slice caster");
            quality.count = 2;
            gfx::inject_texture_failures(1);
            at_depth(80);
            pixel(32, 32, 128, 127, 64, "failed atlas resize leaves direct light");
            at_depth(80);
            pixel(32, 32, 0, 0, 64, "second stable cascade recovers on next draw");
            quality = {};
            light.shadows = 1;
            assets::set_shadow_distance(150);
            shadow_scene();
            pixel(32, 32, 0, 0, 64, "single-map rendering resumes after cascades");
        }
        const auto before = gfx::counters().draws;
        assets::set_shadow_distance(-2);
        shadow_scene();
        expect(settings.shadow_distance == 0 && gfx::counters().draws == before + 3,
               "nonpositive shadow distance skips the map draws");
        pixel(32, 32, 128, 127, 64, "zero distance restores direct light");
        assets::set_shadow_distance(1.5f);
        shadow_scene();
        pixel(32, 32, 128, 127, 64, "only the blocker is within shadow distance");
        camera_pose.set_local_position({0, 0, 0.75f});
        blocker.m[14] = -4;
        shadow_scene();
        pixel(32, 32, 0, 0, 64, "moving the camera into range keeps a distant upstream caster");
        camera_pose.set_local_position({0, 0, 0});
        blocker.m[14] = -1;
        // The entire plane is at depth two. Its centre and outer edge straddle the distance sphere.
        blocker.m[0] = 0.5f;
        assets::set_shadow_distance(2.24f);
        shadow_scene();
        pixel(32, 32, 0, 0, 64, "near part of a large receiver stays shadowed");
        pixel(62, 32, 128, 44, 64, "far part of the same receiver gets direct light");
        assets::set_shadow_distance(2.0f / 0.95f);
        shadow_scene();
        pixel(32, 32, 64, 64, 64, "shadow fades near the distance limit");
        assets::set_shadow_distance(150);
        camera.far_clip = 2.24f;
        shadow_scene();
        pixel(62, 32, 128, 44, 64, "camera far clip limits the shadow distance");
        camera.far_clip = 1000;
        blocker.m[0] = 0.08f;
        // Shift by half a pixel to centre pixel 31 on the blocker's right edge, between two shadow texels.
        camera.use_physical_properties = true;
        camera.lens_shift = {0.5f / target.width, 0};
        blocker.m[12] = -0.24f;
        shadow_scene();
        pixel(31, 31, 128, 127, 64, "hard shadow uses one comparison at the edge");
        light.shadows = 2;
        shadow_scene();
        pixel(31, 31, 64, 64, 64, "soft edge interpolates coverage across the blocker");
        pixel(30, 31, 0, 0, 64, "soft shadow interior stays dark");
        pixel(32, 31, 128, 127, 64, "soft shadow exterior stays lit");
        camera.allow_hdr = false;
        light.shadow_strength = 0.5f;
        shadow_scene();
        pixel(31, 31, 96, 96, 64, "soft coverage scales strength before LDR encoding");
        light.shadow_strength = 1;
        camera.allow_hdr = true;
        light.shadows = 1;
        blocker.m[12] = 0;
        camera.use_physical_properties = false;
        camera.lens_shift = {};
        shadow_scene(false);
        pixel(32, 32, 128, 127, 64, "queued mesh opts out of receiving");
        shadow_scene(true, 1);
        pixel(32, 32, 128, 127, 64, "excluded caster layer");
        light.shadow_strength = 0.5f;
        camera.allow_hdr = false;
        shadow_scene();
        pixel(32, 32, 64, 64, 64, "authored shadow strength before LDR encoding");
        {
            Light fill;
            fill.type = Light::Directional;
            fill.intensity = 0.25f;
            sun.add_component(&fill);
            shadow_scene();
            pixel(32, 32, 128, 127, 64, "unshadowed fill survives the primary light shadow");
        }
        light.shadow_strength = 1;
        camera.allow_hdr = true;
        blocker.m[14] = -0.002f;
        light.shadow_bias = 0;
        shadow_scene();
        pixel(32, 32, 0, 0, 64, "near-contact blocker casts with zero bias");
        light.shadow_bias = 2;
        shadow_scene();
        pixel(32, 32, 128, 127, 64, "depth bias offsets the comparison toward the light");
        light.shadow_bias = 0.05f;
        blocker.m[14] = 1;
        shadow_scene();
        pixel(32, 32, 128, 127, 64, "blocker behind receiver does not shadow");
        light.type = Light::Spot;
        light.spot_angle = 90;
        light.intensity = 1;
        blocker.m[14] = -1;
        gfx::inject_texture_failures(1);
        shadow_scene();
        pixel(32, 32, 128, 128, 64, "spot shadow allocation failure preserves illumination");
        shadow_scene();
        pixel(32, 32, 0, 0, 64, "spot shadow blocks both channels");
        // The blocker at Z=1 has half-width .24. Its shadow reaches X=.48 at Z=2.
        pixel(43, 32, 0, 0, 64, "perspective shadow expands beyond the caster");
        pixel(48, 32, 118, 32, 64, "spot receiver outside projected blocker");
        shadow_scene(false);
        pixel(32, 32, 128, 128, 64, "spot receiver opts out");
        shadow_scene(true, 1);
        pixel(32, 32, 128, 128, 64, "spot ignores masked caster");
        light.shadow_near_plane = 1.2f;
        shadow_scene();
        pixel(32, 32, 128, 128, 64, "spot near plane excludes blocker");
        light.shadow_near_plane = 0.2f;
        // Rotate a narrow spot from X=-2 toward the receiver. The blocker is
        // halfway along that axis and entirely outside the camera frustum.
        transform.set_local_position({-2, 0, 0});
        transform.set_local_rotation({0, 0.38268343f, 0, 0.92387953f});
        light.spot_angle = 30;
        blocker.m[12] = -1;
        shadow_scene();
        pixel(32, 32, 0, 0, 64, "rotated spot sees off-camera caster");
        shadow_scene(false);
        pixel(32, 32, 60, 5, 64, "rotated spot illuminates the authored normal");
        transform.set_local_position({});
        transform.set_local_rotation({0, 0, 0, 1});
        light.spot_angle = 90;
        blocker.m[12] = 0;
        {
            Light fill;
            fill.type = Light::Directional;
            fill.intensity = 0.25f;
            fill.shadows = 1;
            sun.add_component(&fill);
            shadow_scene();
            pixel(32, 32, 0, 0, 64, "spot and directional shadows overlap");
            pixel(43, 32, 64, 55, 64, "only the spot shadow reaches this receiver");
            light.shadow_strength = 0.5f;
            shadow_scene();
            pixel(32, 32, 64, 64, 64, "spot strength leaves directional map intact");
        }
        light.shadow_strength = 1;
        light.type = Light::Directional;
        light.intensity = 0.5f;
        {
            Shader cutout;
            if (!make_shader(dev, cutout)) return 1;
            cutout.data->subshaders.front().tags["RenderType"] = "TransparentCutout";
            cutout.data->render_queue = 2450;
            Texture2D mask;
            mask.width = 2;
            mask.height = 1;
            mask.filter = 0;
            mask.texture_format = fmt::tex::RGBA32;
            mask.pixels = {255, 255, 255, 0, 0, 0, 0, 192};
            Material fence;
            fence.shader = &cutout;
            fence.props.set_texture(property_id("_MainTex"), &mask);
            fence.props.set_float(property_id("_Cutoff"), 0.5f);
            // Submesh 0 belongs to a different member and would cover the hole. Submesh 1
            // uses a nonzero base vertex, world-space positions and the member's material 0.
            Mesh batch;
            const Vector3 verts[] = {{-1, -1, 1}, {-1, 1, 1}, {1, 1, 1}, {1, -1, 1},
                                     {-1, -1, 1}, {-1, 1, 1}, {1, 1, 1}, {1, -1, 1}};
            const Vector2 uv[] = {{0.75f, 0}, {0.75f, 1}, {0.75f, 1}, {0.75f, 0},
                                  {0, 0}, {0, 1}, {1, 1}, {1, 0}};
            batch.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 8);
            batch.set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 8);
            batch.set_indices(0, 0, indices, 6, true, 0);
            batch.set_indices(1, 0, indices, 6, true, 4);
            auto draw = [&] {
                queue();
                render_camera_scene(&camera);
            };
            {
                GameObject go;
                Transform tr;
                MeshFilter filter;
                MeshRenderer member;
                tr.local_position = {100, 0, 0};
                filter.shared_mesh = &batch;
                member.first_submesh = member.batch_count = 1;
                member.set_shared_material(0, &fence);
                member.shadow_casting_mode = 3;
                go.add_component(&tr);
                go.add_component(&filter);
                go.add_component(&member);
                draw();
                pixel(15, 32, 128, 92, 64, "static batch cutout leaves light through transparent texels");
                pixel(48, 32, 0, 0, 64, "static batch cutout shadows opaque texels in baked world space");
                const float flip[] = {-1, 1, 1, 0};
                fence.props.set_texture_st(property_id("_MainTex"), flip);
                draw();
                pixel(15, 32, 0, 0, 64, "shadow samples transformed UV0");
                pixel(48, 32, 128, 92, 64, "negative texture scale moves the opening");
                const float tint[] = {1, 1, 1, 0.5f};
                member.edit_property_block().set_vector(property_id("_Color"), tint);
                draw();
                pixel(15, 32, 128, 92, 64, "renderer tint alpha multiplies sampled alpha before cutoff");
            }
            light.type = Light::Spot;
            light.spot_angle = 90;
            light.intensity = 1;
            queue_mesh(&batch, 1, Matrix4::identity(), &fence, 0, &camera, nullptr, 3, true);
            draw();
            pixel(15, 32, 0, 0, 64, "spot map clips the same transformed alpha");
            pixel(48, 32, 118, 32, 64, "spot reaches the receiver through the cutout");
            MaterialPropertyBlock block;
            block.props.set_float(property_id("_Cutoff"), 0.8f);
            queue_mesh(&batch, 1, Matrix4::identity(), &fence, 0, &camera, &block, 3, true);
            draw();
            pixel(15, 32, 118, 30, 64, "queued shadow uses the draw's cutoff override");
            fence.shader = &shader;
            fence.keywords = {"_ALPHATEST_ON"};
            const float identity[] = {1, 1, 0, 0};
            MaterialPropertyBlock uv_block;
            uv_block.props.set_vector(property_id("_MainTex_ST"), identity);
            queue_mesh(&batch, 1, Matrix4::identity(), &fence, 0, &camera, &uv_block, 3, true);
            draw();
            pixel(15, 32, 118, 30, 64, "alpha-test keyword and explicit transform override");
            pixel(48, 32, 0, 0, 64, "keyword caster still blocks solid texels");
            fence.keywords.clear();
            queue_mesh(&batch, 1, Matrix4::identity(), &fence, 0, &camera, nullptr, 3, true);
            draw();
            pixel(48, 32, 0, 0, 64, "opaque shader ignores alpha even when the material stores a cutoff");
            light.type = Light::Directional;
            light.intensity = 0.5f;
        }
    }
    {
        GameObject go, occluder;
        Transform tr, ct;
        MeshFilter filter, caster_filter;
        MeshRenderer renderer, caster;
        filter.shared_mesh = caster_filter.shared_mesh = &mesh;
        renderer.set_shared_material(0, &mat);
        caster.set_shared_material(0, &mat);
        caster.shadow_casting_mode = 3;
        renderer.shadow_casting_mode = 0;
        go.add_component(&tr);
        go.add_component(&filter);
        go.add_component(&renderer);
        ct.local_scale = {0.08f, 0.08f, 1};
        ct.local_position = {0, 0, -1};
        occluder.add_component(&ct);
        occluder.add_component(&caster_filter);
        occluder.add_component(&caster);
        render_camera_scene(&camera);
        pixel(32, 32, 0, 0, 64, "scene mesh casts while hidden");
        renderer.receive_shadows = false;
        render_camera_scene(&camera);
        pixel(32, 32, 128, 127, 64, "scene receiver flag");
        renderer.receive_shadows = true;
        caster.rendering_layer_mask = 2;
        render_camera_scene(&camera);
        pixel(32, 32, 128, 127, 64, "caster rendering layer mask");
        caster.rendering_layer_mask = 1;
        set_renderer_enabled(&caster, false);
        render_camera_scene(&camera);
        pixel(32, 32, 128, 127, 64, "disabled caster leaves no stale map");
        set_renderer_enabled(&caster, true);
        // A 45-degree light projects this off-camera quad onto the centre of the receiver.
        transform.local_rotation = {0, 0.38268343f, 0, 0.92387953f};
        transform.mark_transform_changed();
        ct.set_local_position({-1, 0, -1});
        render_camera_scene(&camera);
        pixel(32, 32, 0, 0, 64, "off-camera caster shadows a visible receiver");
        caster.shadow_casting_mode = 0;
        render_camera_scene(&camera);
        pixel(32, 32, 90, 10, 64, "casting Off keeps tilted directional lighting");
        Mesh reversed;
        const uint32_t back[] = {0, 2, 1, 0, 3, 2};
        reversed.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(quad), 4);
        reversed.set_indices(-1, 0, back, 6, true, 0);
        caster_filter.shared_mesh = &reversed;
        caster.shadow_casting_mode = 1;
        render_camera_scene(&camera);
        pixel(32, 32, 90, 10, 64, "single-sided caster culls its back face");
        caster.shadow_casting_mode = 2;
        render_camera_scene(&camera);
        pixel(32, 32, 0, 0, 64, "TwoSided includes back faces");
        // Negative-scale single-sided caster flips winding so its front face still casts,
        // while a back-facing mesh stays culled.
        ct.local_scale = {-0.08f, 0.08f, 1};
        ct.mark_transform_changed();
        caster_filter.shared_mesh = &mesh;
        caster.shadow_casting_mode = 1;
        render_camera_scene(&camera);
        pixel(32, 32, 0, 0, 64, "negative-scale single-sided caster keeps front face");
        caster_filter.shared_mesh = &reversed;
        render_camera_scene(&camera);
        pixel(32, 32, 90, 10, 64, "negative-scale back-facing caster stays culled");
        ct.local_scale = {0.08f, 0.08f, 1};
        ct.mark_transform_changed();
        transform.local_rotation = {0, 0, 0, 1};
        transform.mark_transform_changed();
        ct.set_local_position({0, 0, -1});
        caster_filter.shared_mesh = &mesh;
        caster.shadow_casting_mode = 3;
        camera.target_texture = nullptr;
        camera.rect = {0.25f, 0.25f, 0.5f, 0.5f};
        render_camera_scene(&camera);
        pixel(w / 2, h / 2, 0, 0, 64, "back buffer subviewport after shadow target switch");
        light.shadows = 0;
        render_camera_scene(&camera);
        pixel(w / 2, h / 2, 128, 127, 64, "same camera without shadows restores direct light");
        camera.target_texture = &target;
        camera.rect = {0, 0, 1, 1};
    }
    {
        // Tilted directional receiver with zero normal bias and 0.01 m depth bias:
        // verify zero self-shadow acne on a diagonal slope (both hard and soft shadows),
        // world-unit depth bias thresholds (directional and spot), and caster-side normalBias.
        light.type = Light::Directional;
        light.intensity = 0.5f;
        light.shadow_strength = 1;
        light.shadow_normal_bias = 0;
        light.shadow_bias = 0.01f;
        MaterialPropertyBlock front_normal;
        const float z_neg[] = {0, 0, -1, 0.25f};
        front_normal.props.set_vector(property_id("_TestNormal"), z_neg);
        // Diagonal light direction (X and Y slopes equal in the shadow map).
        transform.set_local_rotation({0.3f, 0.3f, 0, 0.9055385f});
        for (int mode : {1, 2}) {
            light.shadows = mode;
            Matrix4 wide = Matrix4::scale(5, 5, 1);
            queue_mesh(&mesh, 0, wide, &mat, 0, &camera, &front_normal, 1, true);
            render_camera_scene(&camera);
            std::vector<uint8_t> block;
            bool clean = dev->read_pixels(target.color.get(), 16, 16, 32, 32, block) && block.size() == 32 * 32 * 4;
            for (size_t i = 0; clean && i < block.size(); i += 4)
                clean = std::abs(int(block[i]) - 82) <= 3;
            expect(clean, mode == 1 ? "hard directional shadow has no diagonal self-shadow acne"
                                    : "soft directional shadow has no diagonal self-shadow acne");
        }
        // World-unit depth bias threshold (0.05 m) over a deep shadow frustum (20 m).
        transform.set_local_rotation({0, 0, 0, 1});
        light.shadows = 1;
        light.shadow_bias = 0.05f;
        light.shadow_normal_bias = 0;
        auto check_threshold = [&](float offset, int expected_r, int expected_g, const char* label) {
            Matrix4 far_bg = Matrix4::identity();
            far_bg.m[14] = 18;
            Matrix4 thin = Matrix4::scale(0.08f, 0.08f, 1);
            thin.m[14] = offset;
            queue_mesh(&mesh, 0, thin, &mat, 0, &camera, nullptr, 3, true);
            queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &front_normal, 1, true);
            if (light.type == Light::Directional)
                queue_mesh(&mesh, 0, far_bg, &mat, 0, &camera, &front_normal, 1, true);
            render_camera_scene(&camera);
            pixel(32, 32, expected_r, expected_g, 64, label);
        };
        check_threshold(-0.02f, 128, 127, "directional 0.05 m bias clears 2 cm blocker over deep frustum");
        check_threshold(-0.08f, 0, 0, "directional 0.05 m bias keeps 8 cm blocker over deep frustum");
        light.type = Light::Spot;
        light.intensity = 1;
        light.range = 10;
        light.spot_angle = 90;
        light.shadow_near_plane = 0.2f;
        check_threshold(-0.02f, 128, 128, "spot 0.05 m bias clears 2 cm blocker");
        check_threshold(-0.08f, 0, 0, "spot 0.05 m bias keeps 8 cm blocker");

        // Caster-side normalBias: a vertical box casting onto a plane at 45 degrees shrinks
        // symmetrically around the caster rather than translating sideways along the receiver normal.
        light.type = Light::Directional;
        light.intensity = 0.5f;
        light.shadow_bias = 0;
        transform.set_local_rotation({0, 0.38268343f, 0, 0.92387953f});
        Mesh box;
        const float h = 0.25f;
        const Vector3 bpos[] = {
            {-h, -h, -h}, {-h, h, -h}, {h, h, -h}, {h, -h, -h},  // -Z
            {h, -h, h}, {h, h, h}, {-h, h, h}, {-h, -h, h},      // +Z
            {-h, -h, h}, {-h, h, h}, {-h, h, -h}, {-h, -h, -h},  // -X
            {h, -h, -h}, {h, h, -h}, {h, h, h}, {h, -h, h},      // +X
            {-h, h, -h}, {-h, h, h}, {h, h, h}, {h, h, -h},      // +Y
            {-h, -h, h}, {-h, -h, -h}, {h, -h, -h}, {h, -h, h},  // -Y
        };
        const Vector3 bnorm[] = {
            {0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1},
            {0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1},
            {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0},
            {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0},
            {0, 1, 0}, {0, 1, 0}, {0, 1, 0}, {0, 1, 0},
            {0, -1, 0}, {0, -1, 0}, {0, -1, 0}, {0, -1, 0},
        };
        uint32_t bindices[36];
        for (uint32_t f = 0; f < 6; ++f) {
            bindices[f * 6 + 0] = f * 4 + 0;
            bindices[f * 6 + 1] = f * 4 + 1;
            bindices[f * 6 + 2] = f * 4 + 2;
            bindices[f * 6 + 3] = f * 4 + 0;
            bindices[f * 6 + 4] = f * 4 + 2;
            bindices[f * 6 + 5] = f * 4 + 3;
        }
        box.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(bpos), 24);
        box.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(bnorm), 24);
        box.set_indices(-1, 0, bindices, 36, true, 0);
        auto draw_box = [&](float sx, float normal_bias) {
            light.shadow_normal_bias = normal_bias;
            Matrix4 pose = Matrix4::scale(sx, 1, 1);
            pose.m[12] = -1;
            pose.m[14] = 1;
            queue_mesh(&box, 0, pose, &mat, 0, &camera, nullptr, 3, true);
            queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &front_normal, 0, true);
            render_camera_scene(&camera);
        };
        // At z=2 with 60 deg FOV on 64 px, pixels 19 and 44 sit symmetrically at world x = +-0.451,
        // inside the unshrunk shadow [-0.50, +0.50] and outside the normal-biased shadow [-0.417, +0.417].
        auto diffuse_pixel = [&](int x, int y, int expected_r, const char* label) {
            std::vector<uint8_t> px;
            bool ok = dev->read_pixels(target.color.get(), x, y, 1, 1, px) && px.size() == 4 &&
                      std::abs(int(px[0]) - expected_r) <= 3;
            if (!ok && px.size() == 4) std::printf("got r=%u, expected %d\n", px[0], expected_r);
            expect(ok, label);
        };
        draw_box(1, 0);
        diffuse_pixel(32, 32, 0, "box shadow covers centre at zero normal bias");
        diffuse_pixel(19, 32, 0, "box shadow covers left edge at zero normal bias");
        diffuse_pixel(44, 32, 0, "box shadow covers right edge at zero normal bias");
        draw_box(1, 40);
        diffuse_pixel(32, 32, 0, "caster normal bias keeps shadow interior");
        diffuse_pixel(19, 32, 90, "caster normal bias shrinks left shadow edge inward");
        diffuse_pixel(44, 32, 90, "caster normal bias shrinks right shadow edge inward");
        draw_box(-1, 40);
        diffuse_pixel(32, 32, 0, "negative-scale box with normal bias keeps interior");
        diffuse_pixel(19, 32, 90, "negative-scale box shrinks left edge via inverse-transpose normal");
        diffuse_pixel(44, 32, 90, "negative-scale box shrinks right edge via inverse-transpose normal");
        {
            // Point light shadow cubemap (6-face 2D atlas): all 6 faces, hard & soft,
            // shadow_strength, shadows=None, allocation failure, near plane, and two simultaneous lights.
            light.type = Light::Point;
            light.intensity = 1;
            light.range = 10;
            light.shadow_bias = 0.02f;
            light.shadow_normal_bias = 0.4f;
            light.shadow_near_plane = 0.2f;
            light.shadow_strength = 1;
            transform.set_local_rotation({0, 0, 0, 1});
            struct FaceCase {
                Vector3 dir;
                int lit_x, lit_y;
                const char* shadow_label;
                const char* lit_label;
            };
            const FaceCase faces[6] = {
                {{1, 0, 0}, 32, 8, "point shadow +X face blocks centre", "point shadow +X face leaves exterior lit"},
                {{-1, 0, 0}, 32, 8, "point shadow -X face blocks centre", "point shadow -X face leaves exterior lit"},
                {{0, 1, 0}, 56, 32, "point shadow +Y face blocks centre", "point shadow +Y face leaves exterior lit"},
                {{0, -1, 0}, 56, 32, "point shadow -Y face blocks centre", "point shadow -Y face leaves exterior lit"},
                {{0, 0, 1}, 32, 8, "point shadow +Z face blocks centre", "point shadow +Z face leaves exterior lit"},
                {{0, 0, -1}, 32, 8, "point shadow -Z face blocks centre", "point shadow -Z face leaves exterior lit"},
            };
            auto draw_point_face = [&](const Vector3& dir, int shadows_mode, bool receive = true) {
                light.shadows = shadows_mode;
                transform.set_local_position({-2 * dir.x, -2 * dir.y, 2 - 2 * dir.z});
                Matrix4 occluder = Matrix4::scale(0.5f, 0.5f, 0.5f);
                occluder.m[12] = -dir.x;
                occluder.m[13] = -dir.y;
                occluder.m[14] = 2 - dir.z;
                MaterialPropertyBlock face_normal;
                const float nval[] = {-dir.x, -dir.y, -dir.z, 0.25f};
                face_normal.props.set_vector(property_id("_TestNormal"), nval);
                queue_mesh(&box, 0, occluder, &mat, 0, &camera, nullptr, 3, true);
                queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &face_normal, 0, receive);
                render_camera_scene(&camera);
            };
            // Allocation failure before the atlas exists preserves direct light.
            gfx::inject_texture_failures(1);
            draw_point_face({0, 0, 1}, 1);
            diffuse_pixel(32, 32, 128, "point shadow allocation failure preserves direct light");
            for (const FaceCase& fc : faces) {
                draw_point_face(fc.dir, 1);
                diffuse_pixel(32, 32, 0, fc.shadow_label);
                diffuse_pixel(fc.lit_x, fc.lit_y, 108, fc.lit_label);
            }
            // shadows = None must not cast shadows.
            draw_point_face({0, 0, 1}, 0);
            diffuse_pixel(32, 32, 128, "point light with shadows=None leaves centre lit");
            // receive_shadows = false opts out.
            draw_point_face({0, 0, 1}, 1, false);
            diffuse_pixel(32, 32, 128, "point shadow receiver opts out");
            // shadow_near_plane excludes blocker inside near plane.
            light.shadow_near_plane = 1.5f;
            draw_point_face({0, 0, 1}, 1);
            diffuse_pixel(32, 32, 128, "point shadow near plane excludes closer blocker");
            light.shadow_near_plane = 0.2f;
            // Partial shadow_strength = 0.5 in both HDR and LDR.
            light.shadow_strength = 0.5f;
            draw_point_face({0, 0, 1}, 1);
            diffuse_pixel(32, 32, 64, "point shadow partial strength in HDR");
            camera.allow_hdr = false;
            draw_point_face({0, 0, 1}, 1);
            diffuse_pixel(32, 32, 64, "point shadow partial strength in LDR");
            camera.allow_hdr = true;
            light.shadow_strength = 1;
            // Soft point shadows: interior dark, exterior lit.
            draw_point_face({0, 0, 1}, 2);
            diffuse_pixel(32, 32, 0, "soft point shadow interior stays dark");
            diffuse_pixel(32, 8, 108, "soft point shadow exterior stays lit");
            // Point shadow depth bias threshold (Unity SHADOWS_CUBE_IN_DEPTH_TEX sampling bias).
            {
                light.shadows = 1;
                light.shadow_bias = 0.2f;
                light.shadow_normal_bias = 0;
                transform.set_local_position({0, 0, 0});
                auto check_point_bias = [&](float blocker_dz, int expected_r, const char* label) {
                    Matrix4 thin = Matrix4::scale(0.08f, 0.08f, 1);
                    thin.m[14] = blocker_dz;  // quad sits at z = 2 + blocker_dz
                    queue_mesh(&mesh, 0, thin, &mat, 0, &camera, nullptr, 3, true);
                    queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &front_normal, 0, true);
                    render_camera_scene(&camera);
                    diffuse_pixel(32, 32, expected_r, label);
                };
                check_point_bias(-0.15f, 128, "point 0.2 m bias clears 15 cm blocker");
                check_point_bias(-0.50f, 0, "point 0.2 m bias keeps 50 cm blocker");
                light.shadow_bias = 0.02f;
                light.shadow_normal_bias = 0.4f;
            }
            // Two simultaneous shadow-casting point lights with independent occluders.
            {
                GameObject second_go;
                Transform second_tr;
                Light second;
                second_go.add_component(&second_tr);
                second_go.add_component(&second);
                second.type = Light::Point;
                second.intensity = 1;
                second.range = 10;
                second.shadows = 1;
                second.shadow_bias = 0.02f;
                second.shadow_normal_bias = 0.4f;
                second.culling_mask = 1;
                light.shadows = 1;
                transform.set_local_position({-1, 0, 0});
                second_tr.set_local_position({1, 0, 0});
                auto draw_pair = [&](bool block_a, bool block_b) {
                    if (block_a) {
                        Matrix4 ba = Matrix4::scale(0.5f, 0.5f, 0.5f);
                        ba.m[12] = -0.5f;
                        ba.m[14] = 1;
                        queue_mesh(&box, 0, ba, &mat, 0, &camera, nullptr, 3, true);
                    }
                    if (block_b) {
                        Matrix4 bb = Matrix4::scale(0.5f, 0.5f, 0.5f);
                        bb.m[12] = 0.5f;
                        bb.m[14] = 1;
                        queue_mesh(&box, 0, bb, &mat, 0, &camera, nullptr, 3, true);
                    }
                    queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &front_normal, 0, true);
                    render_camera_scene(&camera);
                };
                draw_pair(false, false);
                diffuse_pixel(32, 32, 203, "two simultaneous point lights sum when unoccluded");
                draw_pair(true, false);
                diffuse_pixel(32, 32, 101, "first point light shadowed while second stays lit");
                draw_pair(false, true);
                diffuse_pixel(32, 32, 101, "second point light shadowed while first stays lit");
                draw_pair(true, true);
                diffuse_pixel(32, 32, 0, "both simultaneous point lights shadowed independently");
            }
            transform.set_local_position({});
            light.type = Light::Directional;
            light.intensity = 0.5f;
        }
        transform.set_local_rotation({0, 0, 0, 1});
        light.shadow_bias = 0.05f;
        light.shadow_normal_bias = 0.4f;
        light.shadows = 0;
    }
    {
        // Unity 2020 D3D11 fixture. The centre ray of an odd-sized target looks along +Z.
        RenderTexture odd;
        odd.width = odd.height = 65;
        odd.color_format = target.color_format;
        odd.depth_format = target.depth_format;
        if (!odd.create()) return 1;
        camera.target_texture = &odd;
        light.intensity = 1;
        light.range = 10;
        light.spot_angle = 90;
        auto highlight = [&](float angle, Vector4 normal, float strength = 0) {
            const float half = angle * 3.14159265f / 360;
            const Quaternion rotation{0, -std::sin(half), 0, std::cos(half)};
            Vector3 origin = rotate(rotation, {0, 0, -2});
            origin.z += 2;
            transform.set_local_rotation(rotation);
            transform.set_local_position(origin);
            light.shadows = strength > 0 ? 1 : 0;
            light.shadow_strength = strength;
            if (strength > 0) {
                Matrix4 block = Matrix4::trs(origin, rotation, {0.04f, 0.04f, 0.5f});
                queue_mesh(&mesh, 0, block, &mat, 0, &camera, nullptr, 3, true);
            }
            MaterialPropertyBlock props;
            const float values[] = {normal.x, normal.y, normal.z, normal.w};
            props.props.set_vector(property_id("_TestNormal"), values);
            queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &props, 0, true);
            render_camera_scene(&camera);
        };
        const Vector4 tilted{0.3f, 0, -0.8f, 0.25f};
        const Vector4 grazing{0.9659258f, 0, -0.258819f, 0.25f};
        const Vector4 away{0.3420201f, 0, -0.9396926f, 0.0625f};
        for (bool hdr : {false, true}) {
            camera.allow_hdr = hdr;
            highlight(60, tilted);
            pixel(32, 32, 197, 164, 64, "tilted normal keeps specular independent of diffuse");
            highlight(150, grazing);
            pixel(32, 32, 65, 254, 64, "grazing half-vector gives a full highlight");
            highlight(120, away);
            pixel(32, 32, 0, 30, 64, "back-facing normal retains specular");
            highlight(120, away, 0.5f);
            pixel(32, 32, 0, 15, 64, "partial shadow attenuates back-facing specular");
            highlight(120, away, 1);
            pixel(32, 32, 0, 0, 64, "full shadow blocks back-facing specular");
        }
        highlight(60, tilted, 0.5f);
        pixel(32, 32, 98, 82, 64, "partial shadow attenuates both channels once");
        light.type = Light::Point;
        highlight(60, tilted);
        pixel(32, 32, 99, 83, 64, "point falloff attenuates both channels once");
        light.type = Light::Spot;
        highlight(120, away, 0.5f);
        pixel(32, 32, 0, 8, 64, "spot shadow attenuates back-facing specular");
        transform.set_local_rotation({0, 0, 0, 1});
        transform.set_local_position({});
        light.type = Light::Directional;
        light.shadows = 0;
        light.shadow_strength = 1;
        light.intensity = 0.5f;
        camera.target_texture = &target;
    }
    {
        Shader particle_shader;
        if (!make_shader(dev, particle_shader, true)) return 1;
        Material particle_mat;
        particle_mat.shader = &particle_shader;
        GameObject go;
        Transform transform;
        particles::ParticleSystem ps;
        particles::ParticleSystemRenderer pr;
        go.add_component(&transform);
        go.add_component(&ps);
        go.add_component(&pr);
        pr.set_shared_material(0, &particle_mat);
        ps.edit().main.simulation_space = 1;
        particles::Particle p{};
        p.position = {0, 0, 2};
        p.start_color = 0xffffffffu;
        p.lifetime = p.start_lifetime = 1;
        p.start_size = {1, 1, 1};
        ps.particles.push_back(p);
        particles::sync_nonempty(&ps);
        camera.rendering_path = 1;
        render_camera_scene(&camera);
        pixel(32, 32, 255, 0, 0, "forward particle pass cache excludes deferred-only shader");
        camera.rendering_path = Camera::DeferredLighting;
        render_camera_scene(&camera);
        pixel(32, 32, 128, 128, 0, "billboard normal faces camera after forward camera");
        particle_mat.render_queue = 3000;
        render_camera_scene(&camera);
        pixel(32, 32, 255, 0, 0, "transparent queue excludes legacy particle pairs");
        particle_mat.render_queue = 2450;
        pr.edit_property_block().set_float(property_id("_Offset"), 0.75f);
        queue(0, 1);
        render_camera_scene(&camera);
        pixel(32, 32, 128, 128, 191, "deferred particle keeps overrides and occludes deeper geometry");
        queue(0, -1);
        render_camera_scene(&camera);
        pixel(32, 32, 128, 127, 64, "nearer mesh occludes particle");
        pr.clear_property_block();
        Mesh fragment;
        const Vector3 positions[] = {{-0.5f, -0.5f, 0}, {-0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}, {0.5f, -0.5f, 0}};
        const Vector3 normals[] = {{1, 0, -1}, {1, 0, -1}, {1, 0, -1}, {1, 0, -1}};
        fragment.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(positions), 4);
        fragment.set_indices(-1, 0, indices, 6, true, 0);
        pr.render_mode = 4;
        pr.mesh_id = fragment.instance_id;
        render_camera_scene(&camera);
        pixel(32, 32, 128, 128, 0, "procedural mesh particles derive normals from triangle winding");
        fragment.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(normals), 4);
        ps.edit().main.size3d = true;
        ps.particles[0].start_size = {2, 1, 1};
        particles::sync_nonempty(&ps);
        render_camera_scene(&camera);
        pixel(32, 32, 185, 128, 13, "mesh particle normal uses inverse transpose for nonuniform size");
        ps.particles[0].rotation = {0.0f, 0.0f, 1.57079633f};
        particles::sync_nonempty(&ps);
        render_camera_scene(&camera);
        pixel(32, 32, 128, 185, 13, "particle rotation rotates the authored mesh normal");
        camera.orthographic = true;
        render_camera_scene(&camera);
        pixel(32, 32, 255, 0, 0, "orthographic camera excludes deferred-only particle pairs");
        camera.orthographic = false;
    }
    {
        // A script can replace the material after culling. Each camera must see the change on its own draw.
        GameObject go;
        Transform tr;
        MeshFilter filter;
        MeshRenderer renderer;
        filter.shared_mesh = &mesh;
        go.add_component(&tr);
        go.add_component(&filter);
        go.add_component(&renderer);
        static Camera* expected;
        static Material* replacement;
        static MeshRenderer* subject;
        static int calls;
        expected = &camera;
        replacement = &mat;
        subject = &renderer;
        visibility_track_will_render();
        set_visibility_message_hook([](GameObject* owner, VisibilityMessage message) {
            if (message != VisibilityMessage::WillRenderObject || owner != subject->game_object) return;
            expect(current_camera() == expected && renderer_is_visible(subject), "will-render sees camera and visibility");
            if (++calls == 1) subject->set_shared_material(0, replacement);
            else set_renderer_enabled(subject, false);
        });
        render_camera_scene(&camera);
        pixel(32, 32, 128, 127, 64, "material replacement in will-render affects this draw");
        render_camera_scene(&camera);
        pixel(32, 32, 255, 0, 0, "disabling in will-render skips this draw");
        render_camera_scene(&camera);
        expect(calls == 2 && !current_camera(), "manual camera culls repeat and exclude the disabled renderer");
        set_visibility_message_hook(nullptr);
    }
    {
        // A mesh without TANGENT (or NORMAL) drawn through a surface-style PrePassBase shader must receive valid
        // non-zero unit defaults rather than zeros whose normalize() poisons the G-buffer normal with NaN.
        constexpr char tbn_vs[] = R"(
cbuffer Camera : register(b0) { float4x4 mvp; float4 proj; };
struct Out {
    float4 pos : SV_Position;
    float3 t : TEXCOORD0;
    float3 b : TEXCOORD1;
    float3 n : TEXCOORD2;
    float2 uv : TEXCOORD3;
};
Out main(float3 pos : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT) {
    Out o;
    o.pos = mul(mvp, float4(pos, 1));
    o.n = normalize(normal);
    o.t = normalize(tangent.xyz);
    o.b = cross(o.n, o.t) * tangent.w;
    o.uv = o.pos.xy / o.pos.w * float2(0.5, proj.x * 0.5) + 0.5;
    return o;
}
)";
        constexpr char tbn_base_ps[] = R"(
cbuffer Surface : register(b0) { float4 tsNormal; };
float4 main(float4 pos : SV_Position, float3 t : TEXCOORD0, float3 b : TEXCOORD1, float3 n : TEXCOORD2,
            float2 uv : TEXCOORD3) : SV_Target {
    float3 ts = any(tsNormal.xyz) ? tsNormal.xyz : float3(0.0, 0.0, 1.0);
    float3 wn = normalize(t * ts.x + b * ts.y + n * ts.z);
    return float4(wn * 0.5 + 0.5, 0.25);
}
)";
        constexpr char tbn_norm_ps[] = R"(
Texture2D cameraNormals : register(t0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 n = cameraNormals.Load(int3(pos.xy, 0));
    return float4(n.rgb, 1.0);
}
)";
        Shader tbn_shader;
        tbn_shader.data = std::make_shared<ShaderData>();
        auto& sd = *tbn_shader.data;
        sd.ok = true;
        sd.keyword_names = {"UNITY_HDR_ON", "READ_NORMALS"};
        auto& passes = sd.subshaders.emplace_back().passes;
        std::shared_ptr<gfx::Program> vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, tbn_vs);
        std::shared_ptr<gfx::Program> base_ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, tbn_base_ps);
        std::shared_ptr<gfx::Program> final_vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, vertex);
        const std::string hdr_final = std::string("#define HDR\n") + final_source;
        std::shared_ptr<gfx::Program> final_ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, hdr_final.c_str());
        std::shared_ptr<gfx::Program> norm_ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, tbn_norm_ps);
        if (!vs || !base_ps || !final_vs || !final_ps || !norm_ps) return 1;
        {
            auto& p = passes.emplace_back();
            p.tags["LIGHTMODE"] = "PrePassBase";
            p.state.cull.value = 0;
            auto& vv = p.vs.variants.emplace_back();
            vv.program = vs;
            vv.cbs.push_back({-1, "", 0, 80, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                              {property_id("_ProjectionParams"), "_ProjectionParams", 64, 0, 4}}});
            auto& pv = p.ps.variants.emplace_back();
            pv.program = base_ps;
            pv.cbs.push_back({-1, "", 0, 16, {{property_id("_TsNormal"), "_TsNormal", 0, 0, 4}}});
        }
        {
            auto& p = passes.emplace_back();
            p.tags["LIGHTMODE"] = "PrePassFinal";
            p.state.cull.value = 0;
            p.state.ztest.value = 3;
            p.state.zwrite.value = 0;
            auto& vv = p.vs.variants.emplace_back();
            vv.program = final_vs;
            vv.cbs.push_back({-1, "", 0, 80, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                              {property_id("_ProjectionParams"), "_ProjectionParams", 64, 0, 4}}});
            {
                auto& pv = p.ps.variants.emplace_back();
                pv.keywords.push_back(0);
                pv.program = final_ps;
                pv.textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
            }
            {
                auto& pv = p.ps.variants.emplace_back();
                pv.keywords = {0, 1};
                pv.program = norm_ps;
                pv.textures.push_back({property_id("_CameraNormalsTexture"), "_CameraNormalsTexture", 0, -1});
            }
        }
        Material tbn_mat;
        tbn_mat.shader = &tbn_shader;
        camera.allow_hdr = true;
        // 1. Mesh with POSITION + NORMAL but no TANGENT.
        Mesh no_tangent;
        const Vector3 normals_z[] = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
        no_tangent.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(quad), 4);
        no_tangent.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(normals_z), 4);
        no_tangent.set_indices(-1, 0, indices, 6, true, 0);
        queue_mesh(&no_tangent, 0, Matrix4::identity(), &tbn_mat, 0, &camera, nullptr);
        render_camera_scene(&camera);
        pixel(32, 32, 128, 127, 64, "PrePassBase mesh without TANGENT gets finite unit tangent");
        // 2. Mesh with NORMAL parallel to default tangent (+X): cross(N, T) is zero, not NaN.
        Mesh parallel_n;
        const Vector3 normals_x[] = {{1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}};
        parallel_n.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(quad), 4);
        parallel_n.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(normals_x), 4);
        parallel_n.set_indices(-1, 0, indices, 6, true, 0);
        transform.set_local_rotation({0, -0.70710678f, 0, 0.70710678f});  // light along -X -> L = (+1, 0, 0)
        queue_mesh(&parallel_n, 0, Matrix4::identity(), &tbn_mat, 0, &camera, nullptr);
        render_camera_scene(&camera);
        pixel(32, 32, 128, 0, 64, "PrePassBase mesh with NORMAL parallel to default TANGENT stays finite");
        transform.set_local_rotation({0, 0, 0, 1});
        // 3. Mesh with POSITION only (no NORMAL and no TANGENT): verify exact default TBN basis
        //    N = (0, 0, 1), T = (1, 0, 0), B = cross(N, T) * tangent.w = (0, 1, 0).
        tbn_mat.keywords = {"READ_NORMALS"};
        ++tbn_mat.keywords_version;
        auto check_axis = [&](const float ts[4], int r, int g, int b, const char* label) {
            MaterialPropertyBlock props;
            props.props.set_vector(property_id("_TsNormal"), ts);
            queue_mesh(&mesh, 0, Matrix4::identity(), &tbn_mat, 0, &camera, &props);
            render_camera_scene(&camera);
            pixel(32, 32, r, g, b, label);
        };
        const float ts_n[4] = {0, 0, 1, 0};
        const float ts_t[4] = {1, 0, 0, 0};
        const float ts_b[4] = {0, 1, 0, 0};
        check_axis(ts_n, 128, 128, 255, "missing NORMAL defaults to (0, 0, 1)");
        check_axis(ts_t, 255, 128, 128, "missing TANGENT defaults to (1, 0, 0, 1)");
        check_axis(ts_b, 128, 255, 128, "missing NORMAL+TANGENT yields bitangent (0, 1, 0)");
    }
    {
        // Legacy Deferred batching regressions: Unity surface shaders use ZTest LEqual (4 -> reversed-Z 7),
        // opaque scenes interleave receiver light layers, emissive deferred meshes, forward-only opaque
        // meshes, and opaque deferred particles.
        Shader lequal_shader;
        if (!make_shader(dev, lequal_shader)) return 1;
        auto& lequal_final = lequal_shader.data->subshaders.front().passes.back();
        lequal_final.state.ztest.value = 4;   // Unity CompareFunction::LessEqual (reversed-Z 7)
        lequal_final.state.zwrite.value = 0;  // Unity surface PrePassFinal default
        Material lequal_mat;
        lequal_mat.shader = &lequal_shader;

        // Emissive deferred shader: PrePassBase + PrePassFinal that reads neither _LightBuffer nor _CameraNormalsTexture.
        Shader emissive_shader;
        emissive_shader.data = std::make_shared<ShaderData>();
        {
            auto& esd = *emissive_shader.data;
            esd.ok = true;
            esd.keyword_names = {"UNITY_HDR_ON"};
            auto& epasses = esd.subshaders.emplace_back().passes;
            std::shared_ptr<gfx::Program> evs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, vertex);
            std::shared_ptr<gfx::Program> eb = gfx::compile_hlsl(dev, gfx::Stage::Fragment, base);
            constexpr char emissive_ps[] = R"(
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(0.125, 0.75, 0.5, 1); }
)";
            std::shared_ptr<gfx::Program> ef = gfx::compile_hlsl(dev, gfx::Stage::Fragment, emissive_ps);
            if (!evs || !eb || !ef) return 1;
            for (const char* mode : {"PrePassBase", "PrePassFinal"}) {
                auto& p = epasses.emplace_back();
                p.tags["LIGHTMODE"] = mode;
                p.state.cull.value = 0;
                p.state.ztest.value = 4;
                auto& vv = p.vs.variants.emplace_back();
                vv.program = evs;
                vv.cbs.push_back({-1, "", 0, 80, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                                  {property_id("_ProjectionParams"), "_ProjectionParams", 64, 0, 4}}});
            }
            epasses.front().ps.variants.emplace_back().program = eb;
            epasses.back().state.zwrite.value = 0;
            epasses.back().ps.variants.emplace_back().program = ef;
        }
        Material emissive_mat;
        emissive_mat.shader = &emissive_shader;

        // Forward-only opaque shader (no PrePassBase/PrePassFinal).
        Shader forward_shader;
        forward_shader.data = std::make_shared<ShaderData>();
        {
            auto& fsd = *forward_shader.data;
            fsd.ok = true;
            auto& p = fsd.subshaders.emplace_back().passes.emplace_back();
            p.state.cull.value = 0;
            std::shared_ptr<gfx::Program> fvs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, vertex);
            constexpr char fwd_ps[] = R"(
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(0.25, 0.5, 0.75, 1); }
)";
            std::shared_ptr<gfx::Program> fps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, fwd_ps);
            if (!fvs || !fps) return 1;
            auto& vv = p.vs.variants.emplace_back();
            vv.program = fvs;
            vv.cbs.push_back({-1, "", 0, 80, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                              {property_id("_ProjectionParams"), "_ProjectionParams", 64, 0, 4}}});
            p.ps.variants.emplace_back().program = fps;
        }
        Material forward_mat;
        forward_mat.shader = &forward_shader;

        camera.allow_hdr = true;
        camera.target_texture = &target;
        camera.rect = {0, 0, 1, 1};
        light.type = Light::Directional;
        light.intensity = 0.5f;
        light.culling_mask = 1;
        light.shadows = 0;

        // 1. ZTest LEqual + ZWrite Off (Unity surface default) shares one resolve.
        {
            Matrix4 far_m = Matrix4::identity();
            far_m.m[14] = 1;
            queue_mesh(&mesh, 0, Matrix4::identity(), &lequal_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, far_m, &lequal_mat, 0, &camera, nullptr);
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            expect(gfx::counters().draws == before + 5, "ZTest LEqual ZWrite Off finals share one resolve");
            pixel(32, 32, 128, 127, 64, "ZTest LEqual batched final matches expected lighting");
        }
        // 2. ZTest LEqual + ZWrite On (matching depth bias) also shares one resolve.
        {
            lequal_final.state.zwrite.value = 1;
            Matrix4 far_m = Matrix4::identity();
            far_m.m[14] = 1;
            queue_mesh(&mesh, 0, Matrix4::identity(), &lequal_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, far_m, &lequal_mat, 0, &camera, nullptr);
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            expect(gfx::counters().draws == before + 5, "ZTest LEqual ZWrite On finals share one resolve");
            lequal_final.state.zwrite.value = 0;
        }
        // 3. Emissive deferred mesh interleaved between two lit meshes joins the open batch without flushing.
        {
            Matrix4 far_m = Matrix4::identity();
            far_m.m[14] = 2;
            Matrix4 mid_m = Matrix4::identity();
            mid_m.m[14] = 1;
            queue_mesh(&mesh, 0, far_m, &lequal_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, mid_m, &emissive_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, Matrix4::identity(), &lequal_mat, 0, &camera, nullptr);
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            expect(gfx::counters().draws == before + 7, "emissive deferred mesh joins open batch with zero extra resolves");
            pixel(32, 32, 128, 127, 64, "nearer lit mesh occludes batched emissive mesh");
            // When emissive is nearest, its unlit color wins while still sharing one resolve.
            queue_mesh(&mesh, 0, far_m, &lequal_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, Matrix4::identity(), &emissive_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, mid_m, &lequal_mat, 0, &camera, nullptr);
            const auto before2 = gfx::counters().draws;
            render_camera_scene(&camera);
            expect(gfx::counters().draws == before2 + 7, "nearest emissive mesh still shares single resolve");
            pixel(32, 32, 32, 191, 128, "nearest emissive mesh occludes deeper lit meshes");
        }
        // 4. Interleaved light masks and forward-only opaque scene meshes are grouped by light signature,
        //    so each distinct light set resolves once and depth occlusion stays exact.
        {
            GameObject light2_go;
            Transform light2_tr;
            Light light2;
            light2_go.add_component(&light2_tr);
            light2_go.add_component(&light2);
            light2.type = Light::Directional;
            light2.intensity = 0.25f;
            light2.culling_mask = 1 << 1;

            struct SceneMesh {
                GameObject go;
                Transform tr;
                MeshFilter mf;
                MeshRenderer mr;
                void init(Mesh* m, Material* mt, int layer, float z) {
                    go.layer = layer;
                    tr.local_position = {0, 0, z};
                    mf.shared_mesh = m;
                    mr.set_shared_material(0, mt);
                    go.add_component(&tr);
                    go.add_component(&mf);
                    go.add_component(&mr);
                }
            };
            SceneMesh a0, b1, a2, fwd, b3, a4;
            a0.init(&mesh, &lequal_mat, 0, 5);
            b1.init(&mesh, &lequal_mat, 1, 4);
            a2.init(&mesh, &lequal_mat, 0, 3);
            fwd.init(&mesh, &forward_mat, 0, 2);
            b3.init(&mesh, &lequal_mat, 1, 1);
            a4.init(&mesh, &lequal_mat, 0, 0);
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            // With 3D dynamic batching: 2 deferred light groups batch to 4 base+final + 2 resolves + 1 forward = 7.
            // Without 3D dynamic batching: 5 deferred meshes (10 base+final) + 2 resolves + 1 forward = 13.
            const uint64_t expected_draws = detail::dynamic_batching_3d_enabled() ? 7u : 13u;
            expect(gfx::counters().draws == before + expected_draws,
                   "interleaved scene light groups and forward opaque resolve once per light group");
            pixel(32, 32, 128, 127, 64, "nearest layer-0 mesh wins after deferred light-group batching");
            // Move the forward-only opaque mesh to the front: forward draws after deferred and wins via depth test.
            fwd.tr.set_local_position({0, 0, -0.5f});
            render_camera_scene(&camera);
            pixel(32, 32, 64, 128, 191, "nearest forward opaque mesh occludes batched deferred meshes");
        }
        // 5. Opaque deferred ParticleSystemRenderer batches with deferred MeshRenderer in the same light group.
        {
            Shader particle_shader;
            if (!make_shader(dev, particle_shader, true)) return 1;
            particle_shader.data->subshaders.front().passes.back().state.ztest.value = 4;
            Material particle_mat;
            particle_mat.shader = &particle_shader;
            GameObject pgo, mgo;
            Transform ptr, mtr;
            particles::ParticleSystem ps;
            particles::ParticleSystemRenderer pr;
            MeshFilter mf;
            MeshRenderer mr;
            pgo.add_component(&ptr);
            pgo.add_component(&ps);
            pgo.add_component(&pr);
            pr.set_shared_material(0, &particle_mat);
            ps.edit().main.simulation_space = 1;
            particles::Particle p{};
            p.position = {0, 0, 2};
            p.start_color = 0xffffffffu;
            p.lifetime = p.start_lifetime = 1;
            p.start_size = {1, 1, 1};
            ps.particles.push_back(p);
            particles::sync_nonempty(&ps);

            mtr.local_position = {0, 0, 1};
            mf.shared_mesh = &mesh;
            mr.set_shared_material(0, &lequal_mat);
            mgo.add_component(&mtr);
            mgo.add_component(&mf);
            mgo.add_component(&mr);

            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            // 1 mesh + 1 particle = 4 base+final draws + 1 shared resolve = 5 draws.
            expect(gfx::counters().draws == before + 5, "opaque deferred particle shares resolve with deferred mesh");
            pixel(32, 32, 128, 128, 0, "batched deferred particle occludes deeper deferred mesh");
        }
        // 6. Mid-batch copy_normals upgrade on a back-buffer subviewport does not split the batch.
        {
            Texture2D atlas;
            atlas.width = atlas.height = 1;
            atlas.texture_format = fmt::tex::RGBA32;
            atlas.pixels.assign(4, 190);
            set_lightmaps({{atlas.instance_id}});
            GameObject go1, go2;
            Transform tr1, tr2;
            MeshFilter mf1, mf2;
            MeshRenderer mr1, mr2;
            tr1.local_position = {0, 0, 1};
            tr2.local_position = {0, 0, 0};
            mf1.shared_mesh = mf2.shared_mesh = &mesh;
            mr1.set_shared_material(0, &lequal_mat);
            mr2.set_shared_material(0, &lequal_mat);
            mr2.set_lightmap({0, {1, 1, 0, 0}});
            go1.add_component(&tr1);
            go1.add_component(&mf1);
            go1.add_component(&mr1);
            go2.add_component(&tr2);
            go2.add_component(&mf2);
            go2.add_component(&mr2);
            camera.target_texture = nullptr;
            camera.rect = {0.25f, 0.25f, 0.5f, 0.5f};
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            // 2 meshes (4 base+final) + 1 copy_normals screen draw + 1 light resolve screen draw = 6 draws.
            expect(gfx::counters().draws == before + 6, "mid-batch copy_normals upgrade keeps a single resolve");
            pixel(w / 2, h / 2, 128, 64, 190, "mid-batch copy_normals upgrade produces expected lightmapped output");
            reset_lightmaps();
            camera.target_texture = &target;
            camera.rect = {0, 0, 1, 1};
        }
        // 7. Exotic final depth test (ZTest Always) still flushes separately.
        {
            lequal_final.state.ztest.value = 8;  // Always
            queue_mesh(&mesh, 0, Matrix4::identity(), &lequal_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, Matrix4::identity(), &lequal_mat, 0, &camera, nullptr);
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            expect(gfx::counters().draws == before + 6, "ZTest Always PrePassFinal stays separate");
            lequal_final.state.ztest.value = 4;
        }
        // 8. Spot shadow cone-frustum culling drops casters outside the narrow cone even inside the far AABB.
        {
            const auto saved_type = light.type;
            const auto saved_shadows = light.shadows;
            const auto saved_angle = light.spot_angle;
            const auto saved_range = light.range;
            const auto saved_pos = transform.local_position;
            const auto saved_rot = transform.local_rotation;
            light.type = Light::Spot;
            light.shadows = 1;
            light.spot_angle = 30.0f;
            light.range = 10.0f;
            transform.local_position = {0, 0, -3};
            transform.local_rotation = {0, 0, 0, 1};

            Mesh small_quad;
            {
                const Vector3 spos[4] = {{-0.15f, -0.15f, 0}, {-0.15f, 0.15f, 0}, {0.15f, 0.15f, 0}, {0.15f, -0.15f, 0}};
                small_quad.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(spos), 4);
                small_quad.set_indices(-1, 0, indices, 6, true, 0);
            }
            // Receiver mesh sits at z=2 (5 units from spot apex at z=-3 -> far cone half-width ~ 1.34).
            GameObject r_go, c_out_go, c_in_go;
            Transform r_tr, c_out_tr, c_in_tr;
            MeshFilter r_mf, c_out_mf, c_in_mf;
            MeshRenderer r_mr, c_out_mr, c_in_mr;
            r_tr.local_position = {0, 0, 0};
            r_mf.shared_mesh = &mesh;
            r_mr.set_shared_material(0, &lequal_mat);
            r_go.add_component(&r_tr);
            r_go.add_component(&r_mf);
            r_go.add_component(&r_mr);

            const auto before_base = gfx::counters().draws;
            render_camera_scene(&camera);
            const uint64_t draws_base = gfx::counters().draws - before_base;

            // Shadow-only caster at z=-1 (2 units from apex: cone radius ~ 0.54),
            // x=1.0 (inside far AABB [-1.34, +1.34], outside cone at z=2).
            c_out_tr.local_position = {1.0f, 0, -1.0f};
            c_out_mf.shared_mesh = &small_quad;
            c_out_mr.set_shared_material(0, &lequal_mat);
            c_out_mr.shadow_casting_mode = 3;
            c_out_go.add_component(&c_out_tr);
            c_out_go.add_component(&c_out_mf);
            c_out_go.add_component(&c_out_mr);
            const auto before_out = gfx::counters().draws;
            render_camera_scene(&camera);
            const uint64_t draws_out = gfx::counters().draws - before_out;
            expect(draws_out == draws_base, "spot shadow cone culling skips caster outside narrow cone");

            // Shadow-only caster on the cone axis at z=-1 (inside cone): must cast (+1 shadow draw).
            c_in_tr.local_position = {0.0f, 0, -1.0f};
            c_in_mf.shared_mesh = &small_quad;
            c_in_mr.set_shared_material(0, &lequal_mat);
            c_in_mr.shadow_casting_mode = 3;
            c_in_go.add_component(&c_in_tr);
            c_in_go.add_component(&c_in_mf);
            c_in_go.add_component(&c_in_mr);
            const auto before_in = gfx::counters().draws;
            render_camera_scene(&camera);
            const uint64_t draws_in = gfx::counters().draws - before_in;
            expect(draws_in == draws_base + 1, "spot shadow cone culling keeps caster inside narrow cone");

            light.type = saved_type;
            light.shadows = saved_shadows;
            light.spot_angle = saved_angle;
            light.range = saved_range;
            transform.local_position = saved_pos;
            transform.local_rotation = saved_rot;
        }
        // 9. Cached deferred PassDrawPlan updates when material props and baked lightmap atlases change.
        {
            Texture2D atlas_a, atlas_b;
            atlas_a.width = atlas_a.height = 1;
            atlas_a.texture_format = fmt::tex::RGBA32;
            atlas_a.pixels.assign(4, 100);
            atlas_b.width = atlas_b.height = 1;
            atlas_b.texture_format = fmt::tex::RGBA32;
            atlas_b.pixels.assign(4, 220);
            set_lightmaps({{atlas_a.instance_id}, {atlas_b.instance_id}});

            GameObject g1, g2;
            Transform t1, t2;
            MeshFilter f1, f2;
            MeshRenderer m1, m2;
            t1.local_position = {-2.0f, 0, 0};
            t1.local_scale = {0.5f, 1, 1};
            t2.local_position = {2.0f, 0, 0};
            t2.local_scale = {0.5f, 1, 1};
            f1.shared_mesh = f2.shared_mesh = &mesh;
            m1.set_shared_material(0, &lequal_mat);
            m2.set_shared_material(0, &lequal_mat);
            m1.set_lightmap({0, {1, 1, 0, 0}});
            m2.set_lightmap({1, {1, 1, 0, 0}});
            g1.add_component(&t1);
            g1.add_component(&f1);
            g1.add_component(&m1);
            g2.add_component(&t2);
            g2.add_component(&f2);
            g2.add_component(&m2);

            render_camera_scene(&camera);
            pixel(16, 32, 128, 64, 100, "cached deferred PassDrawPlan binds first mesh lightmap atlas");
            pixel(48, 32, 128, 64, 220, "cached deferred PassDrawPlan switches second mesh lightmap atlas");

            // Mutate _TestNormal on the shared material (changing ns.a = 0.75 -> 191) and verify plan updates.
            const float nval[4] = {0, 0, -1, 0.75f};
            lequal_mat.props.set_vector(property_id("_TestNormal"), nval);
            render_camera_scene(&camera);
            pixel(16, 32, 128, 191, 100, "cached deferred PassDrawPlan reflects material property mutation");
            const float zero4[4] = {0, 0, 0, 0};
            lequal_mat.props.set_vector(property_id("_TestNormal"), zero4);
            reset_lightmaps();
        }
    }
    camera.rendering_path = 1;
    queue();
    render_camera_scene(&camera);
    pixel(32, 32, 255, 0, 0, "forward camera ignores the pair");

    // 10. Single-pass PrePassFinal bypass on real GPU: when PrePassFinal reads neither _LightBuffer
    // nor _CameraNormalsTexture, PrePassBase and PrePassLight are skipped, PrePassFinal writes depth
    // directly with base's ZTest, and _WorldSpaceLightPos0 / _LightColor0 bind the main directional light.
    {
        constexpr char sp_final_hlsl[] = R"(
cbuffer DirectLit : register(b0) { float4 lightPos0; float4 lightColor0; float4 tint; };
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float ndotl = saturate(dot(float3(0, 0, -1), lightPos0.xyz));
    return float4(tint.rgb * lightColor0.rgb * ndotl, 1);
}
)";
        Shader sp_shader;
        sp_shader.data = std::make_shared<ShaderData>();
        auto& sd = *sp_shader.data;
        sd.ok = true;
        sd.keyword_names = {"UNITY_HDR_ON", "LIGHTMAP_ON"};
        auto& passes = sd.subshaders.emplace_back().passes;
        std::shared_ptr<gfx::Program> sp_vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, vertex);
        std::shared_ptr<gfx::Program> sp_base_ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, base);
        std::shared_ptr<gfx::Program> sp_final_ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, sp_final_hlsl);
        expect(sp_vs && sp_base_ps && sp_final_ps, "single-pass PrePassFinal test shaders compile");
        if (sp_vs && sp_base_ps && sp_final_ps) {
            for (const char* mode : {"PrePassBase", "PrePassFinal"}) {
                auto& pass = passes.emplace_back();
                pass.tags["LIGHTMODE"] = mode;
                pass.state.cull.value = 0;
                auto& v = pass.vs.variants.emplace_back();
                v.program = sp_vs;
                v.cbs.push_back({-1, "", 0, 80, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                                {property_id("_ProjectionParams"), "_ProjectionParams", 64, 0, 4}}});
            }
            passes.front().ps.variants.emplace_back().program = sp_base_ps;
            auto& fpass = passes.back();
            fpass.state.ztest.value = 3;  // Equal in deferred, promoted to base_state.ztest in single-pass
            fpass.state.zwrite.value = 0;
            auto& fv = fpass.ps.variants.emplace_back();
            fv.program = sp_final_ps;
            fv.cbs.push_back({-1, "", 0, 48,
                              {{property_id("_WorldSpaceLightPos0"), "_WorldSpaceLightPos0", 0, 0, 4},
                               {property_id("_LightColor0"), "_LightColor0", 16, 0, 4},
                               {property_id("_Tint"), "_Tint", 32, 0, 4}}});

            Material near_mat, far_mat;
            near_mat.shader = far_mat.shader = &sp_shader;
            const float near_tint[4] = {0.0f, 1.0f, 0.0f, 1.0f};
            const float far_tint[4] = {0.0f, 0.0f, 1.0f, 1.0f};
            near_mat.props.set_vector(property_id("_Tint"), near_tint);
            far_mat.props.set_vector(property_id("_Tint"), far_tint);

            camera.rendering_path = Camera::DeferredLighting;
            camera.allow_hdr = false;
            camera.target_texture = &target;
            light.type = Light::Directional;
            light.shadows = 0;
            light.intensity = 0.5f;
            light.culling_mask = 1;
            transform.set_local_rotation({0, 0, 0, 1});  // forward +Z => to_light (0, 0, -1)

            // Draw near green quad FIRST, then far blue quad SECOND: single-pass zwrite must occlude far blue.
            Matrix4 w_near = Matrix4::identity();
            Matrix4 w_far = Matrix4::identity();
            w_far.m[14] = 1.0f;
            queue_mesh(&mesh, 0, w_near, &near_mat, 0, &camera, nullptr);
            queue_mesh(&mesh, 0, w_far, &far_mat, 0, &camera, nullptr);
            const auto before = gfx::counters().draws;
            render_camera_scene(&camera);
            const uint64_t sp_draws = gfx::counters().draws - before;
            expect(sp_draws == 2, "single-pass PrePassFinal draws 1 call per mesh (skips PrePassBase + PrePassLight)");
            pixel(32, 32, 0, 128, 0, "single-pass PrePassFinal binds directional light and writes depth to occlude far quad");
        }
    }

    // 11. Backend reads_texture_slot() gating + conditional retain_depth(): mirrors Vita GXM where DXBC
    // declares _LightBuffer and _CameraNormalsTexture while GxmProgram::reads_texture_slot() returns false.
    {
        struct SlotProg : gfx::Program {
            bool read_prepass_slots = true;
            bool reads_texture_slot(int slot) const override {
                if (!read_prepass_slots && (slot == 0 || slot == 2)) return false;
                return true;
            }
        };
        struct SpyTex : gfx::Texture {};
        struct SpyBuf : gfx::Buffer {};
        struct SpyDev : gfx::Device {
            SpyTex bb_depth;
            int retain_depth_calls = 0;
            int target_switches_to_scratch = 0;
            std::vector<gfx::DrawCall> draws;
            float last_light_pos[4] = {};
            float last_light_col[4] = {};
            SpyDev() {
                bb_depth.desc = {64, 64, 1, gfx::Format::D24S8, true};
            }
            gfx::Texture* backbuffer_depth() override { return &bb_depth; }
            void retain_depth(gfx::Texture*) override { ++retain_depth_calls; }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<SpyTex>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void*,
                                                       gfx::BufferUsage) override {
                auto b = std::make_unique<SpyBuf>();
                b->kind = k;
                b->size = sz;
                return b;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage st, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                auto p = std::make_unique<SlotProg>();
                p->stage = st;
                return p;
            }
            gfx::Texture* cur_rt = nullptr;
            gfx::Texture* main_rt = nullptr;
            void set_render_target(gfx::Texture* c, gfx::Texture*) override {
                cur_rt = c;
                if (c && c != main_rt) ++target_switches_to_scratch;
            }
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
                if (stage == gfx::Stage::Fragment && slot == 0 && data && size >= 32) {
                    std::memcpy(last_light_pos, data, 16);
                    std::memcpy(last_light_col, static_cast<const uint8_t*>(data) + 16, 16);
                }
                if (stage == gfx::Stage::Vertex && slot == 0 && data && size >= 16) {
                    std::memcpy(last_vs_cb0, data, std::min<size_t>(size, sizeof(last_vs_cb0)));
                }
            }
            void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size,
                                         uint64_t content_version) override {
                if (stage == gfx::Stage::Vertex && slot == 0) vs_cb0_versions.push_back(content_version);
                if (stage == gfx::Stage::Fragment && slot == 0) ps_cb0_versions.push_back(content_version);
                set_constants(stage, slot, data, size);
            }
            void set_texture(gfx::Stage, int, gfx::Texture*) override {}
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& c) override { draws.push_back(c); }
            bool draw_indexed_ranges(const gfx::DrawCall& c, const gfx::DrawIndexRange* ranges,
                                     size_t range_count) override {
                range_calls.push_back(range_count);
                for (size_t i = 0; i < range_count; ++i) range_spans.push_back(ranges[i]);
                return gfx::Device::draw_indexed_ranges(c, ranges, range_count);
            }
            std::vector<size_t> range_calls;
            std::vector<gfx::DrawIndexRange> range_spans;
            std::vector<uint64_t> vs_cb0_versions;
            std::vector<uint64_t> ps_cb0_versions;
            float last_vs_cb0[32]{};
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        SpyDev spy;
        set_device_for_test(&spy);
        {
            RenderTexture spy_target;
            spy_target.width = spy_target.height = 64;
            spy_target.color_format = fmt::R8G8B8A8_UNorm;
            spy_target.depth_format = fmt::D24_UNorm_S8_UInt;
            spy_target.create();
            spy.main_rt = spy_target.color.get();

            auto make_slot_shader = [&](Shader& out_s, bool read_slots,
                                        std::shared_ptr<SlotProg>& out_base_ps,
                                        std::shared_ptr<SlotProg>& out_final_ps) {
                out_s.data = std::make_shared<ShaderData>();
                auto& s = *out_s.data;
                s.ok = true;
                s.keyword_names = {"UNITY_HDR_ON", "LIGHTMAP_ON"};
                auto vs = std::make_shared<SlotProg>();
                vs->stage = gfx::Stage::Vertex;
                out_base_ps = std::make_shared<SlotProg>();
                out_base_ps->stage = gfx::Stage::Fragment;
                out_final_ps = std::make_shared<SlotProg>();
                out_final_ps->stage = gfx::Stage::Fragment;
                out_final_ps->read_prepass_slots = read_slots;
                auto& ps = s.subshaders.emplace_back().passes;
                for (const char* mode : {"PrePassBase", "PrePassFinal"}) {
                    auto& pass = ps.emplace_back();
                    pass.tags["LIGHTMODE"] = mode;
                    pass.state.cull.value = 0;
                    auto& v = pass.vs.variants.emplace_back();
                    v.program = vs;
                }
                ps.front().ps.variants.emplace_back().program = out_base_ps;
                auto& fin = ps.back();
                fin.state.ztest.value = 3;  // Equal
                fin.state.zwrite.value = 0;
                auto& fv = fin.ps.variants.emplace_back();
                fv.program = out_final_ps;
                // Declare both _LightBuffer (slot 0) and _CameraNormalsTexture (slot 2) in DXBC metadata.
                fv.textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
                fv.textures.push_back({property_id("_CameraNormalsTexture"), "_CameraNormalsTexture", 2, -1});
                fv.cbs.push_back({-1, "", 0, 32,
                                  {{property_id("_WorldSpaceLightPos0"), "_WorldSpaceLightPos0", 0, 0, 4},
                                   {property_id("_LightColor0"), "_LightColor0", 16, 0, 4}}});
            };

            Camera spy_cam;
            GameObject spy_cam_go;
            Transform spy_cam_tr;
            spy_cam_go.add_component(&spy_cam_tr);
            spy_cam_go.add_component(&spy_cam);
            spy_cam.target_texture = &spy_target;
            spy_cam.orthographic = false;
            spy_cam.allow_hdr = false;
            spy_cam.rendering_path = Camera::DeferredLighting;

            // Case A: reads_texture_slot() == false for _LightBuffer & _CameraNormalsTexture (single-pass bypass).
            Shader sp_slot_shader;
            std::shared_ptr<SlotProg> base_ps_a, final_ps_a;
            make_slot_shader(sp_slot_shader, false, base_ps_a, final_ps_a);
            Material mat_a;
            mat_a.shader = &sp_slot_shader;

            GameObject go_a;
            Transform tr_a;
            MeshFilter mf_a;
            MeshRenderer mr_a;
            mf_a.shared_mesh = &mesh;
            mr_a.set_shared_material(0, &mat_a);
            go_a.add_component(&tr_a);
            go_a.add_component(&mf_a);
            go_a.add_component(&mr_a);

            spy.draws.clear();
            spy.retain_depth_calls = 0;
            spy.target_switches_to_scratch = 0;
            render_camera_scene(&spy_cam);
            expect(spy.draws.size() == 1, "reads_texture_slot=false skips PrePassBase (draw count drops 2 -> 1)");
            expect(!spy.draws.empty() && spy.draws[0].ps == final_ps_a.get(),
                   "reads_texture_slot=false submits PrePassFinal program directly");
            expect(!spy.draws.empty() && spy.draws[0].state.zwrite && spy.draws[0].state.ztest == 7,
                   "reads_texture_slot=false promotes PrePassFinal to zwrite=true and base ztest");
            expect(spy.retain_depth_calls == 0,
                   "reads_texture_slot=false never calls retain_depth (depth stays on-chip)");
            expect(spy.target_switches_to_scratch == 0,
                   "reads_texture_slot=false never invokes Prepass::resolve or switches to scratch RTs");
            expect(std::fabs(spy.last_light_pos[2] - (-1.0f)) < 1e-4f && spy.last_light_pos[3] == 0.0f &&
                       std::fabs(spy.last_light_col[0] - 0.5f) < 1e-4f,
                   "single-pass PrePassFinal binds main directional _WorldSpaceLightPos0 and _LightColor0");

            // Case B: reads_texture_slot() == true (full deferred PrePassBase -> PrePassLight -> PrePassFinal).
            Shader full_slot_shader;
            std::shared_ptr<SlotProg> base_ps_b, final_ps_b;
            make_slot_shader(full_slot_shader, true, base_ps_b, final_ps_b);
            Material mat_b;
            mat_b.shader = &full_slot_shader;
            mr_a.set_shared_material(0, &mat_b);

            spy.draws.clear();
            spy.retain_depth_calls = 0;
            spy.target_switches_to_scratch = 0;
            render_camera_scene(&spy_cam);
            bool saw_base = false, saw_final_no_zwrite = false;
            for (const auto& d : spy.draws) {
                if (d.ps == base_ps_b.get()) saw_base = true;
                if (d.ps == final_ps_b.get() && !d.state.zwrite && d.state.ztest == 3) saw_final_no_zwrite = true;
            }
            expect(saw_base && saw_final_no_zwrite && spy.draws.size() >= 3,
                   "reads_texture_slot=true runs full PrePassBase -> PrePassLight -> PrePassFinal");
            expect(spy.retain_depth_calls > 0 && spy.target_switches_to_scratch > 0,
                   "reads_texture_slot=true retains depth and resolves deferred scratch targets");

            // Case C: Static-batch contiguous index packing, coalescing, draw_indexed_ranges, and CameraPos CB caching.
            {
                // Disable mr_a so only our static-batch renderers draw.
                set_renderer_enabled(&mr_a, false);
                Mesh combined;
                const Vector3 verts[] = {
                    {-3, -3, 2}, {-3, 3, 2}, {0, 3, 2}, {0, -3, 2},
                    {0, -3, 2},  {0, 3, 2},  {3, 3, 2}, {3, -3, 2},
                    {-2, -2, 3}, {-2, 2, 3}, {2, 2, 3}, {2, -2, 3},
                    {-1, -1, 4}, {-1, 1, 4}, {1, 1, 4}, {1, -1, 4},
                };
                combined.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 16);
                combined.set_submesh_count(4);
                for (int sm = 0; sm < 4; ++sm) {
                    const uint32_t base = uint32_t(sm * 4);
                    const uint32_t idx[6] = {base + 0, base + 1, base + 2, base + 0, base + 2, base + 3};
                    combined.set_indices(sm, 0, idx, 6, true, 0);
                }
                // Verify packed IB puts submeshes 0..3 contiguously in one GPU index buffer.
                gfx::Buffer *ib0 = nullptr, *ib1 = nullptr, *ib3 = nullptr;
                bool i32_0 = false, i32_1 = false, i32_3 = false;
                gfx::Topology t0{}, t1{}, t3{};
                int32_t bv0 = 0, bv1 = 0, bv3 = 0;
                uint32_t fi0 = 0, ic0 = 0, fi1 = 0, ic1 = 0, fi3 = 0, ic3 = 0;
                const bool ok0 = combined.submesh_index_info(0, ib0, i32_0, t0, bv0, fi0, ic0);
                const bool ok1 = combined.submesh_index_info(1, ib1, i32_1, t1, bv1, fi1, ic1);
                const bool ok3 = combined.submesh_index_info(3, ib3, i32_3, t3, bv3, fi3, ic3);
                expect(ok0 && ok1 && ok3 && ib0 == ib1 && ib0 == ib3 && fi0 + ic0 == fi1 && fi1 + ic1 + 6 == fi3,
                       "multi-submesh static mesh packs submeshes contiguously without padding gaps");

                // Add _WorldSpaceCameraPos + unity_MatrixMVP to the single-pass shader to verify CB version stability.
                Shader cam_sp_shader;
                std::shared_ptr<SlotProg> cam_base_ps, cam_final_ps;
                make_slot_shader(cam_sp_shader, false, cam_base_ps, cam_final_ps);
                auto& fin_vs = cam_sp_shader.data->subshaders[0].passes.back().vs.variants[0];
                fin_vs.cbs.push_back({-1, "", 0, 80,
                                      {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true},
                                       {property_id("_WorldSpaceCameraPos"), "_WorldSpaceCameraPos", 64, 0, 4}}});
                Material mat_cam_sp;
                mat_cam_sp.shader = &cam_sp_shader;

                // 3 static-batched MeshRenderers referencing submeshes 3, 0, 1 (unsorted, with submesh 2 culled/absent).
                GameObject go_s0, go_s1, go_s3;
                Transform tr_s0, tr_s1, tr_s3;
                MeshFilter mf_s0, mf_s1, mf_s3;
                MeshRenderer mr_s0, mr_s1, mr_s3;
                auto setup_static = [&](GameObject& g, Transform& t, MeshFilter& mf, MeshRenderer& mr, int sub_idx) {
                    mf.shared_mesh = &combined;
                    mr.set_shared_material(0, &mat_cam_sp);
                    mr.first_submesh = uint16_t(sub_idx);
                    mr.batch_count = 1;
                    g.add_component(&t);
                    g.add_component(&mf);
                    g.add_component(&mr);
                };
                setup_static(go_s3, tr_s3, mf_s3, mr_s3, 3);
                setup_static(go_s0, tr_s0, mf_s0, mr_s0, 0);
                setup_static(go_s1, tr_s1, mf_s1, mr_s1, 1);

                spy.draws.clear();
                spy.range_calls.clear();
                spy.range_spans.clear();
                spy.vs_cb0_versions.clear();
                spy_cam_tr.set_local_position({1.5f, 2.5f, -3.5f});
                render_camera_scene(&spy_cam);
                expect(spy.range_calls.size() == 1 && spy.range_calls[0] == 2,
                       "static-batched submeshes {3,0,1} sort and coalesce into 1 draw_indexed_ranges call with 2 spans");
                expect(spy.range_spans.size() == 2 && spy.range_spans[0].first_index == fi0 &&
                           spy.range_spans[0].index_count == 12 && spy.range_spans[1].first_index == fi3 &&
                           spy.range_spans[1].index_count == 6,
                       "contiguous submeshes 0+1 merge into 12-index span and submesh 3 stays 6-index span");
                expect(std::fabs(spy.last_vs_cb0[16] - 1.5f) < 1e-4f &&
                           std::fabs(spy.last_vs_cb0[17] - 2.5f) < 1e-4f &&
                           std::fabs(spy.last_vs_cb0[18] - (-3.5f)) < 1e-4f,
                       "_WorldSpaceCameraPos reflects camera transform position");

                // Within the same camera pass (g_gl_ver unchanged), consecutive identity draws reading
                // _WorldSpaceCameraPos must reuse the exact same cached VS CB version (no CameraPos bust).
                detail::g_current = &spy_cam;
                spy.vs_cb0_versions.clear();
                submit_mesh_draw(&combined, 0, Matrix4::identity(), &mat_cam_sp, nullptr, nullptr, nullptr);
                submit_mesh_draw(&combined, 1, Matrix4::identity(), &mat_cam_sp, nullptr, nullptr, nullptr);
                expect(spy.vs_cb0_versions.size() == 2 && spy.vs_cb0_versions[0] != 0 &&
                           spy.vs_cb0_versions[0] == spy.vs_cb0_versions[1],
                       "identity draws reading _WorldSpaceCameraPos reuse cached CB version within a camera pass");
                const uint64_t ver_before_move = spy.vs_cb0_versions.back();

                // Moving the camera transform mid-pass (without touching g_gl_ver) must invalidate _WorldSpaceCameraPos.
                spy.vs_cb0_versions.clear();
                spy_cam_tr.set_local_position({7.0f, -4.0f, 9.0f});
                submit_mesh_draw(&combined, 0, Matrix4::identity(), &mat_cam_sp, nullptr, nullptr, nullptr);
                const uint64_t ver_after_move = spy.vs_cb0_versions.empty() ? 0 : spy.vs_cb0_versions.back();
                expect(ver_after_move != ver_before_move && std::fabs(spy.last_vs_cb0[16] - 7.0f) < 1e-4f &&
                           std::fabs(spy.last_vs_cb0[17] - (-4.0f)) < 1e-4f &&
                           std::fabs(spy.last_vs_cb0[18] - 9.0f) < 1e-4f,
                       "moving camera transform mid-pass invalidates _WorldSpaceCameraPos and updates CB");
                detail::g_current = nullptr;
                spy_cam_tr.set_local_position({0, 0, 0});

                // Different lightmap indices must NOT coalesce together.
                Texture2D lm_a, lm_b;
                lm_a.width = lm_a.height = 1;
                lm_a.texture_format = fmt::tex::RGBA32;
                lm_a.pixels.assign(4, 200);
                lm_b.width = lm_b.height = 1;
                lm_b.texture_format = fmt::tex::RGBA32;
                lm_b.pixels.assign(4, 100);
                set_lightmaps({{lm_a.instance_id}, {lm_b.instance_id}});
                mr_s0.set_lightmap({0, {1, 1, 0, 0}});
                mr_s1.set_lightmap({1, {1, 1, 0, 0}});
                mr_s3.set_lightmap({0, {1, 1, 0, 0}});
                spy.range_calls.clear();
                spy.range_spans.clear();
                spy.draws.clear();
                render_camera_scene(&spy_cam);
                // {s0, s3} share lm 0 -> 1 range call with 2 spans (submeshes 0 and 3); s1 has lm 1 -> 1 separate draw.
                expect(spy.range_calls.size() == 1 && spy.range_calls[0] == 2 && spy.draws.size() == 3,
                       "static-batched renderers with different lightmap indices stay in separate buckets");
                set_lightmaps({});
                spy_cam_tr.set_local_position({0, 0, 0});
            }

            // Case D: 1-bone rigid SkinnedMeshRenderer fast path and dim=2 / dim=4 skin_vertices().
            {
                Mesh rigid_skin_mesh;
                const Vector3 rpos[3] = {{0, 0, 2}, {1, 0, 2}, {0, 1, 2}};
                const Vector3 rnrm[3] = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
                const int32_t rbi[3] = {0, 0, 0};
                const uint32_t ridx[3] = {0, 1, 2};
                rigid_skin_mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(rpos), 3);
                rigid_skin_mesh.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(rnrm), 3);
                rigid_skin_mesh.set_channel(13, gfx::AttribFormat::SInt32, 1, reinterpret_cast<const uint8_t*>(rbi), 3);
                rigid_skin_mesh.set_indices(0, 0, ridx, 3, true, 0);
                Matrix4 bind0 = Matrix4::identity();
                bind0.m[12] = -1.0f;
                rigid_skin_mesh.set_bind_poses({bind0});
                expect(rigid_skin_mesh.is_rigid_single_bone(),
                       "1-bone skinned mesh with SInt32 dim=1 indices and implicit weights is rigid single-bone");

                GameObject bone_go, skin_go;
                Transform bone_tr, skin_tr;
                bone_tr.set_local_position({4.0f, 5.0f, 6.0f});
                bone_go.add_component(&bone_tr);
                SkinnedMeshRenderer smr;
                smr.mesh_id = rigid_skin_mesh.instance_id;
                smr.bone_ids = {bone_tr.instance_id};
                skin_go.add_component(&skin_tr);
                skin_go.add_component(&smr);

                Matrix4 out_w = Matrix4::identity();
                const bool rigid_ok =
                    try_rigid_single_bone_world(rigid_skin_mesh, smr, Matrix4::identity(), out_w);
                expect(rigid_ok && std::fabs(out_w.m[12] - 3.0f) < 1e-4f && std::fabs(out_w.m[13] - 5.0f) < 1e-4f &&
                           std::fabs(out_w.m[14] - 6.0f) < 1e-4f,
                       "try_rigid_single_bone_world computes bone0_world * bind_poses[0]");

                // Verify dim=2 and dim=4 fast paths in skin_vertices() produce exact blended positions & unit normals.
                Mesh skin2;
                const Vector3 s2_pos[2] = {{1, 0, 0}, {0, 2, 0}};
                const Vector3 s2_nrm[2] = {{0, 1, 0}, {1, 0, 0}};
                const float s2_wt[4] = {1.0f, 0.0f, 0.25f, 0.75f};
                const int32_t s2_bi[4] = {0, 1, 0, 1};
                skin2.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(s2_pos), 2);
                skin2.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(s2_nrm), 2);
                skin2.set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(s2_wt), 2);
                skin2.set_channel(13, gfx::AttribFormat::SInt32, 2, reinterpret_cast<const uint8_t*>(s2_bi), 2);
                skin2.set_bind_poses({Matrix4::identity(), Matrix4::identity()});
                expect(!skin2.is_rigid_single_bone(), "2-bone mesh is not classified as rigid single-bone");

                GameObject b0_go, b1_go;
                Transform b0_tr, b1_tr;
                b0_tr.set_local_position({2.0f, 0.0f, 0.0f});
                b1_tr.set_local_position({6.0f, 0.0f, 0.0f});
                b0_go.add_component(&b0_tr);
                b1_go.add_component(&b1_tr);
                smr.mesh_id = skin2.instance_id;
                smr.bone_ids = {b0_tr.instance_id, b1_tr.instance_id};
                std::vector<SkinnedVertex> sv;
                const bool s2_ok = skin_vertices(skin2, smr, Matrix4::identity(), sv);
                // v0: 100% b0 -> (1+2, 0, 0) = (3, 0, 0). v1: 25% b0 (2,2,0) + 75% b1 (6,2,0) = (5, 2, 0).
                expect(s2_ok && sv.size() == 2 && std::fabs(sv[0].position.x - 3.0f) < 1e-4f &&
                           std::fabs(sv[1].position.x - 5.0f) < 1e-4f && std::fabs(sv[1].position.y - 2.0f) < 1e-4f &&
                           std::fabs(sv[0].normal.y - 1.0f) < 1e-4f && std::fabs(sv[1].normal.x - 1.0f) < 1e-4f,
                       "skin_vertices dim=2 fast path handles 1-bone shortcut and 2-bone blend accurately");

                // dim=4 test with 1-bone, 2-bone, and 3-bone vertices.
                Mesh skin4;
                const Vector3 s4_pos[3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
                const Vector3 s4_nrm[3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
                const float s4_wt[12] = {1.0f, 0.0f, 0.0f, 0.0f,
                                         0.5f, 0.5f, 0.0f, 0.0f,
                                         0.25f, 0.25f, 0.5f, 0.0f};
                const int32_t s4_bi[12] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 2, 0};
                skin4.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(s4_pos), 3);
                skin4.set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(s4_nrm), 3);
                skin4.set_channel(12, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(s4_wt), 3);
                skin4.set_channel(13, gfx::AttribFormat::SInt32, 4, reinterpret_cast<const uint8_t*>(s4_bi), 3);
                skin4.set_bind_poses({Matrix4::identity(), Matrix4::identity(), Matrix4::identity()});
                GameObject b2_go;
                Transform b2_tr;
                b2_tr.set_local_position({10.0f, 0.0f, 0.0f});
                b2_go.add_component(&b2_tr);
                smr.mesh_id = skin4.instance_id;
                smr.bone_ids = {b0_tr.instance_id, b1_tr.instance_id, b2_tr.instance_id};
                const bool s4_ok = skin_vertices(skin4, smr, Matrix4::identity(), sv);
                // v0: 2.0, v1: 0.5*2 + 0.5*6 = 4.0, v2: 0.25*2 + 0.25*6 + 0.5*10 = 7.0.
                expect(s4_ok && sv.size() == 3 && std::fabs(sv[0].position.x - 2.0f) < 1e-4f &&
                           std::fabs(sv[1].position.x - 4.0f) < 1e-4f && std::fabs(sv[2].position.x - 7.0f) < 1e-4f,
                       "skin_vertices dim=4 fast path handles 1-bone, 2-bone, and multi-bone vertices accurately");
            }
        }
        set_device_for_test(nullptr);
    }

    // 12. RADICAL_RENDER_SCALE parsing, clamping, and alignment helpers.
    {
        using render::detail::parse_render_scale;
        using render::detail::compute_scaled_rt_size;
        expect(parse_render_scale(nullptr) == 1.0f && parse_render_scale("") == 1.0f,
               "render scale defaults to 1.0 when unset or empty");
        expect(parse_render_scale("abc") == 1.0f && parse_render_scale("-0.5") == 1.0f &&
                   parse_render_scale("0") == 1.0f && parse_render_scale("0.75x") == 1.0f,
               "render scale rejects invalid or non-positive values");
        expect(parse_render_scale("0.1") == 0.25f && parse_render_scale("0.25") == 0.25f,
               "render scale clamps low values to 0.25");
        expect(parse_render_scale("1.5") == 1.0f && parse_render_scale("1.0") == 1.0f,
               "render scale clamps high values to 1.0");
        expect(std::fabs(parse_render_scale("0.75") - 0.75f) < 1e-5f &&
                   std::fabs(parse_render_scale("0.667 ") - 0.667f) < 1e-5f,
               "render scale parses valid fractions cleanly");

        int w = 0, h = 0;
        compute_scaled_rt_size(960, 544, 1.0f, 16, w, h);
        expect(w == 960 && h == 544, "render scale 1.0 keeps native 960x544");
        compute_scaled_rt_size(960, 544, 0.75f, 16, w, h);
        expect(w == 720 && h == 416 && (w % 16 == 0) && (h % 16 == 0),
               "render scale 0.75 aligns 960x544 to 720x416");
        compute_scaled_rt_size(960, 544, 0.667f, 16, w, h);
        expect(w == 640 && h == 368 && (w % 16 == 0) && (h % 16 == 0),
               "render scale 0.667 aligns 960x544 to 640x368");
        compute_scaled_rt_size(960, 544, 0.5f, 16, w, h);
        expect(w == 480 && h == 272 && (w % 16 == 0) && (h % 16 == 0),
               "render scale 0.5 aligns 960x544 to 480x272");
        compute_scaled_rt_size(960, 544, 0.25f, 16, w, h);
        expect(w == 240 && h == 144 && (w % 16 == 0) && (h % 16 == 0),
               "render scale 0.25 aligns 960x544 to 240x144");
        compute_scaled_rt_size(8, 8, 0.5f, 16, w, h);
        expect(w == 4 && h == 4, "render scale does not overshoot targets smaller than alignment");
    }

    // 13. Generic draw/cull/prepass CPU caches and invalidation (PassDrawPlan globals, MeshRenderer::CullCache,
    //     Forward/Unlit PassDrawPlan + static-batch coalescing, legacy particle cached path, lightmap cache, Matrix4::inverse).
    {
        // 13a. Matrix4::inverse() 3D affine fast path + singular + projective fallback.
        {
            const float qlen = std::sqrt(0.3f * 0.3f + 0.5f * 0.5f + 0.2f * 0.2f + 0.8f * 0.8f);
            const Quaternion q{0.3f / qlen, -0.5f / qlen, 0.2f / qlen, 0.8f / qlen};
            const Matrix4 m = Matrix4::trs({3.5f, -7.25f, 11.0f}, q, {2.0f, 0.5f, -3.0f});
            const Matrix4 inv = m.inverse_affine();
            const Matrix4 prod = m * inv;
            float max_err = 0.0f;
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    const float want = (r == c) ? 1.0f : 0.0f;
                    max_err = std::max(max_err, std::fabs(prod.at(r, c) - want));
                }
            }
            expect(max_err < 1e-4f, "Matrix4::inverse 3D affine TRS * inverse == identity");

            Matrix4 singular = Matrix4::identity();
            singular.m[0] = 0.0f;
            const Matrix4 sinv = singular.inverse_affine();
            expect(sinv.m[0] == 1.0f && sinv.m[5] == 1.0f && sinv.m[10] == 1.0f && sinv.m[15] == 1.0f,
                   "Matrix4::inverse returns identity for singular affine matrix");

            const Matrix4 persp = Matrix4::perspective(60.0f, 16.0f / 9.0f, 0.3f, 100.0f);
            const Matrix4 pprod = persp * persp.inverse_affine();
            float p_err = 0.0f;
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 4; ++c) {
                    const float want = (r == c) ? 1.0f : 0.0f;
                    p_err = std::max(p_err, std::fabs(pprod.at(r, c) - want));
                }
            }
            expect(p_err < 1e-4f, "Matrix4::inverse preserves exact 4x4 projective inverse");
        }

        // 13b. LightmapData cached Texture2D* invalidation on replace and destroy.
        {
            auto lm_a = std::make_unique<Texture2D>();
            auto lm_b = std::make_unique<Texture2D>();
            GameObject go;
            Transform tr;
            MeshRenderer mr;
            go.add_component(&tr);
            go.add_component(&mr);
            mr.set_lightmap({0, {0.5f, 0.5f, 0.25f, 0.25f}});

            set_lightmaps({LightmapData{lm_a->instance_id, 0, 0}});
            expect(baked_lightmap(&mr).color == lm_a.get(), "baked_lightmap resolves and caches initial Texture2D");
            expect(baked_lightmap(&mr).color == lm_a.get(), "baked_lightmap cache hit returns same Texture2D");

            set_lightmaps({LightmapData{lm_b->instance_id, 0, 0}});
            expect(baked_lightmap(&mr).color == lm_b.get(), "baked_lightmap invalidates cache on set_lightmaps");

            lm_b.reset();
            expect(baked_lightmap(&mr).color == nullptr, "baked_lightmap invalidates cache when Texture2D is destroyed");
            set_lightmaps({});
        }

        // 13c-13g. Spy-device tests for PassDrawPlan in-place globals, Forward/Unlit static-batch coalescing,
        //          MeshRenderer::CullCache invalidation, camera_needs_legacy_prepass_targets, and legacy particle cache.
        struct OptSpyTex : gfx::Texture {};
        struct OptSpyBuf : gfx::Buffer {};
        struct OptSpyProg : gfx::Program {
            bool reads_slots = false;
            bool reads_texture_slot(int) const override { return reads_slots; }
        };
        struct OptSpyDev : gfx::Device {
            OptSpyTex bb_depth;
            std::vector<gfx::DrawCall> draws;
            std::vector<size_t> range_calls;
            std::vector<uint64_t> vs_cb0_vers;
            std::vector<uint64_t> ps_cb0_vers;
            std::vector<gfx::Texture*> ps_tex0_binds;
            float last_ps_cb0[8]{};
            int retain_depth_calls = 0;
            gfx::Texture* main_rt = nullptr;

            OptSpyDev() { bb_depth.desc = {64, 64, 1, gfx::Format::D24S8, true}; }
            gfx::Texture* backbuffer_depth() override { return &bb_depth; }
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t size, const void*,
                                                       gfx::BufferUsage) override {
                auto b = std::make_unique<OptSpyBuf>();
                b->kind = k;
                b->size = size;
                return b;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<OptSpyTex>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Program> create_program(gfx::Stage st, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                auto p = std::make_unique<OptSpyProg>();
                p->stage = st;
                return p;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void retain_depth(gfx::Texture*) override { ++retain_depth_calls; }
            void target_size(int& w, int& h) const override { w = 64; h = 64; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
                if (stage == gfx::Stage::Fragment && slot == 0 && data && size >= 4) {
                    std::memcpy(last_ps_cb0, data, std::min<size_t>(size, sizeof(last_ps_cb0)));
                }
            }
            void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size,
                                         uint64_t ver) override {
                if (stage == gfx::Stage::Vertex && slot == 0) vs_cb0_vers.push_back(ver);
                if (stage == gfx::Stage::Fragment && slot == 0) ps_cb0_vers.push_back(ver);
                set_constants(stage, slot, data, size);
            }
            void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override {
                if (stage == gfx::Stage::Fragment && slot == 0) ps_tex0_binds.push_back(t);
            }
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& c) override { draws.push_back(c); }
            bool draw_indexed_ranges(const gfx::DrawCall& c, const gfx::DrawIndexRange* ranges,
                                     size_t range_count) override {
                range_calls.push_back(range_count);
                return gfx::Device::draw_indexed_ranges(c, ranges, range_count);
            }
            void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        OptSpyDev spy;
        set_device_for_test(&spy);
        {
            RenderTexture rt;
            rt.width = rt.height = 64;
            rt.color_format = fmt::R8G8B8A8_UNorm;
            rt.depth_format = fmt::D24_UNorm_S8_UInt;
            rt.create();
            spy.main_rt = rt.color.get();

            Camera cam;
            GameObject cam_go;
            Transform cam_tr;
            cam_go.add_component(&cam_tr);
            cam_go.add_component(&cam);
            cam.target_texture = &rt;
            cam.orthographic = false;
            cam.allow_hdr = false;
            cam.rendering_path = Camera::DeferredLighting;

            // Simple mesh at z = 2 (inside camera frustum looking along +Z).
            Mesh tri_mesh;
            const Vector3 tpos[3] = {{-0.5f, -0.5f, 2.0f}, {0.0f, 0.5f, 2.0f}, {0.5f, -0.5f, 2.0f}};
            const uint32_t tidx[3] = {0, 1, 2};
            tri_mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(tpos), 3);
            tri_mesh.set_indices(0, 0, tidx, 3, true, 0);

            // 13c. PassDrawPlan in-place global patching (float, texture, state, erase -> 0 plan rebuilds).
            {
                const int32_t p_gval = property_id("_TestGlobalVal");
                const int32_t p_gtex = property_id("_TestGlobalTex");
                const int32_t p_gcull = property_id("_TestGlobalCull");
                const int32_t p_unrelated = property_id("_TestUnrelatedGlobal");

                Shader gsh;
                gsh.data = std::make_shared<ShaderData>();
                gsh.data->ok = true;
                gsh.data->subshaders.resize(1);
                auto& pass = gsh.data->subshaders[0].passes.emplace_back();
                pass.state.cull.prop = p_gcull;
                pass.state.cull.value = 2.0f;
                auto vs_prog = std::make_shared<OptSpyProg>();
                vs_prog->stage = gfx::Stage::Vertex;
                auto ps_prog = std::make_shared<OptSpyProg>();
                ps_prog->stage = gfx::Stage::Fragment;
                ps_prog->reads_slots = true;
                pass.vs.variants.resize(1);
                pass.vs.variants[0].program = vs_prog;
                pass.vs.variants[0].cbs.push_back(
                    {-1, "", 0, 64, {{property_id("unity_MatrixMVP"), "unity_MatrixMVP", 0, 0, 4, 4, true}}});
                pass.ps.variants.resize(1);
                pass.ps.variants[0].program = ps_prog;
                pass.ps.variants[0].cbs.push_back({-1, "", 0, 16, {{p_gval, "_TestGlobalVal", 0, 0, 1}}});
                pass.ps.variants[0].textures.push_back({p_gtex, "_TestGlobalTex", 0, 0});

                Material gmat;
                gmat.shader = &gsh;

                GameObject go;
                Transform tr;
                MeshFilter mf;
                MeshRenderer mr;
                mf.shared_mesh = &tri_mesh;
                mr.set_shared_material(0, &gmat);
                go.add_component(&tr);
                go.add_component(&mf);
                go.add_component(&mr);

                global_properties().set_float(p_gval, 1.5f);
                global_properties().set_float(p_gcull, 2.0f);
                Texture2D gtex1, gtex2;
                gtex1.reinitialize(2, 2, false, 0xffffffffu);
                gtex2.reinitialize(2, 2, false, 0xff00ff00u);
                global_properties().set_texture(p_gtex, &gtex1);

                const uint64_t builds0 = detail::pass_draw_plan_builds_for_test();
                spy.draws.clear();
                spy.ps_cb0_vers.clear();
                spy.ps_tex0_binds.clear();
                render_camera_scene(&cam);
                const uint64_t builds1 = detail::pass_draw_plan_builds_for_test();
                expect(builds1 == builds0 + 1 && spy.draws.size() == 1 && std::fabs(spy.last_ps_cb0[0] - 1.5f) < 1e-4f,
                       "Unlit mesh builds PassDrawPlan once and delivers initial global float");
                const uint64_t cb_ver1 = spy.ps_cb0_vers.empty() ? 0 : spy.ps_cb0_vers.back();

                // Update unrelated global -> 0 rebuilds, CB version unchanged.
                global_properties().set_float(p_unrelated, 42.0f);
                spy.ps_cb0_vers.clear();
                render_camera_scene(&cam);
                expect(detail::pass_draw_plan_builds_for_test() == builds1 && !spy.ps_cb0_vers.empty() &&
                           spy.ps_cb0_vers.back() == cb_ver1,
                       "unrelated global float change triggers 0 plan rebuilds and preserves CB version");

                // Update read global float + texture + state cull -> 0 rebuilds, all three update in-place.
                global_properties().set_float(p_gval, 7.25f);
                global_properties().set_texture(p_gtex, &gtex2);
                global_properties().set_float(p_gcull, 0.0f);
                spy.draws.clear();
                spy.ps_tex0_binds.clear();
                render_camera_scene(&cam);
                expect(detail::pass_draw_plan_builds_for_test() == builds1 &&
                           std::fabs(spy.last_ps_cb0[0] - 7.25f) < 1e-4f && !spy.draws.empty() &&
                           spy.draws.back().state.cull == 0 && !spy.ps_tex0_binds.empty() &&
                           spy.ps_tex0_binds.back() == gtex2.gpu(),
                       "global float, texture, and state updates patch PassDrawPlan in-place with 0 rebuilds");

                // Erase global float & texture -> 0 rebuilds, CB resets to 0 and texture falls back.
                global_properties().erase(p_gval);
                global_properties().erase(p_gtex);
                spy.ps_tex0_binds.clear();
                render_camera_scene(&cam);
                expect(detail::pass_draw_plan_builds_for_test() == builds1 &&
                           std::fabs(spy.last_ps_cb0[0]) < 1e-5f && !spy.ps_tex0_binds.empty() &&
                           spy.ps_tex0_binds.back() != gtex2.gpu(),
                       "erasing global float and texture updates PassDrawPlan in-place with 0 rebuilds");

                global_properties().erase(p_gcull);
                global_properties().erase(p_unrelated);
            }

            // 13d. MeshRenderer::CullCache invalidation (transform move, shared_mesh swap, Mesh::set_bounds, AddComponent<MeshFilter>).
            {
                Shader sh;
                sh.data = std::make_shared<ShaderData>();
                sh.data->ok = true;
                sh.data->subshaders.resize(1);
                auto& pass = sh.data->subshaders[0].passes.emplace_back();
                pass.vs.variants.resize(1);
                auto svs = std::make_shared<OptSpyProg>();
                svs->stage = gfx::Stage::Vertex;
                pass.vs.variants[0].program = svs;
                pass.ps.variants.resize(1);
                auto sps = std::make_shared<OptSpyProg>();
                sps->stage = gfx::Stage::Fragment;
                pass.ps.variants[0].program = sps;
                Material mat;
                mat.shader = &sh;

                Mesh far_mesh;
                const Vector3 fpos[3] = {{0.0f, 0.0f, -50.0f}, {0.5f, 0.0f, -50.0f}, {0.0f, 0.5f, -50.0f}};
                far_mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(fpos), 3);
                far_mesh.set_indices(0, 0, tidx, 3, true, 0);

                GameObject go;
                Transform tr;
                MeshRenderer mr;
                mr.set_shared_material(0, &mat);
                go.add_component(&tr);
                go.add_component(&mr);

                // Initially no MeshFilter -> 0 draws (caches null MeshFilter).
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.draws.empty(), "MeshRenderer without MeshFilter draws nothing");

                // Dynamically add MeshFilter -> null cache invalidates via class_generation / components.size().
                MeshFilter mf;
                mf.shared_mesh = &tri_mesh;
                go.add_component(&mf);
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.draws.size() == 1, "MeshRenderer::CullCache invalidates when MeshFilter is added dynamically");

                // Move transform behind camera -> cached world AABB invalidates and frustum-culls it.
                tr.set_local_position({0.0f, 0.0f, -20.0f});
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.draws.empty(), "MeshRenderer::CullCache invalidates when transform moves outside frustum");

                // Move back in front -> visible again.
                tr.set_local_position({0.0f, 0.0f, 0.0f});
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.draws.size() == 1, "MeshRenderer::CullCache invalidates when transform moves back into frustum");

                // Swap shared_mesh to behind-camera mesh -> culled.
                mf.shared_mesh = &far_mesh;
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.draws.empty(), "MeshRenderer::CullCache invalidates when MeshFilter::shared_mesh changes");

                // Update Mesh::set_bounds to overlap frustum -> mesh revision bump invalidates cache.
                far_mesh.center = {0.0f, 0.0f, 2.0f};
                far_mesh.extents = {1.0f, 1.0f, 1.0f};
                far_mesh.changed();
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.draws.size() == 1, "MeshRenderer::CullCache invalidates when Mesh::set_bounds bumps revision");

                // 13e. Unlit opaque static-batch coalescing through submit_mesh_draw_runs PassDrawPlan fast path.
                set_renderer_enabled(&mr, false);
                Mesh batched;
                const Vector3 bverts[12] = {
                    {-1, -1, 2}, {-1, 1, 2}, {0, 1, 2}, {0, -1, 2},
                    {0, -1, 2},  {0, 1, 2},  {1, 1, 2}, {1, -1, 2},
                    {-1, -1, 3}, {-1, 1, 3}, {1, 1, 3}, {1, -1, 3},
                };
                batched.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(bverts), 12);
                batched.set_submesh_count(3);
                for (int sm = 0; sm < 3; ++sm) {
                    const uint32_t base = uint32_t(sm * 4);
                    const uint32_t idx[6] = {base, base + 1, base + 2, base, base + 2, base + 3};
                    batched.set_indices(sm, 0, idx, 6, true, 0);
                }
                GameObject bg0, bg2;
                Transform bt0, bt2;
                MeshFilter bmf0, bmf2;
                MeshRenderer bmr0, bmr2;
                bmf0.shared_mesh = &batched;
                bmf2.shared_mesh = &batched;
                bmr0.set_shared_material(0, &mat);
                bmr2.set_shared_material(0, &mat);
                bmr0.first_submesh = 0;
                bmr0.batch_count = 1;
                bmr2.first_submesh = 2;
                bmr2.batch_count = 1;
                bg0.add_component(&bt0);
                bg0.add_component(&bmf0);
                bg0.add_component(&bmr0);
                bg2.add_component(&bt2);
                bg2.add_component(&bmf2);
                bg2.add_component(&bmr2);

                spy.range_calls.clear();
                spy.draws.clear();
                render_camera_scene(&cam);
                expect(spy.range_calls.size() == 1 && spy.range_calls[0] == 2 && spy.draws.size() == 2,
                       "Unlit opaque static-batched meshes coalesce via PassDrawPlan draw_indexed_ranges");
            }

            // 13f. submit_legacy_particle_draw cached single-pass bypass + read-override fallback,
            //      and camera_needs_legacy_prepass_targets visible-list cull check in render_frame_cameras.
            {
                const int32_t p_tint = property_id("_TestParticleTint");
                auto make_lp_shader = [&](Shader& out, bool reads_buf) {
                    out.data = std::make_shared<ShaderData>();
                    out.data->ok = true;
                    out.data->subshaders.resize(1);
                    auto& bp = out.data->subshaders[0].passes.emplace_back();
                    bp.tags["LightMode"] = "PrePassBase";
                    bp.state.zwrite.value = 1.0f;
                    bp.state.ztest.value = 7.0f;
                    auto bvs = std::make_shared<OptSpyProg>();
                    bvs->stage = gfx::Stage::Vertex;
                    auto bps = std::make_shared<OptSpyProg>();
                    bps->stage = gfx::Stage::Fragment;
                    bp.vs.variants.resize(1);
                    bp.vs.variants[0].program = bvs;
                    bp.ps.variants.resize(1);
                    bp.ps.variants[0].program = bps;

                    auto& fp = out.data->subshaders[0].passes.emplace_back();
                    fp.tags["LightMode"] = "PrePassFinal";
                    fp.state.zwrite.value = 0.0f;
                    fp.state.ztest.value = 3.0f;
                    fp.vs.variants.resize(1);
                    fp.vs.variants[0].program = bvs;
                    fp.ps.variants.resize(1);
                    auto fps = std::make_shared<OptSpyProg>();
                    fps->stage = gfx::Stage::Fragment;
                    fps->reads_slots = reads_buf;
                    fp.ps.variants[0].program = fps;
                    fp.ps.variants[0].textures.push_back({property_id("_LightBuffer"), "_LightBuffer", 0, 0});
                    fp.ps.variants[0].cbs.push_back({-1, "", 0, 16, {{p_tint, "_TestParticleTint", 0, 0, 1}}});
                };

                Shader lp_sp_sh, lp_full_sh;
                make_lp_shader(lp_sp_sh, false);
                make_lp_shader(lp_full_sh, true);
                Material lp_sp_mat, lp_full_mat;
                lp_sp_mat.shader = &lp_sp_sh;
                lp_sp_mat.props.set_float(p_tint, 1.0f);
                lp_full_mat.shader = &lp_full_sh;

                // Test camera_needs_legacy_prepass_targets visible-list path via render_frame_cameras:
                // offscreen deferred mesh does NOT trigger retain_depth; onscreen one DOES.
                GameObject lgo;
                Transform ltr;
                Light dl;
                dl.type = Light::Directional;
                dl.intensity = 1.0f;
                dl.color = {1, 1, 1, 1};
                lgo.add_component(&ltr);
                lgo.add_component(&dl);
                note_light_changed();

                GameObject dgo;
                Transform dtr;
                MeshFilter dmf;
                MeshRenderer dmr;
                dmf.shared_mesh = &tri_mesh;
                dmr.set_shared_material(0, &lp_full_mat);
                dgo.add_component(&dtr);
                dgo.add_component(&dmf);
                dgo.add_component(&dmr);

                // Place mesh behind camera: frustum-culled -> visible list empty -> retain_depth skipped!
                dtr.set_local_position({0.0f, 0.0f, -30.0f});
                spy.retain_depth_calls = 0;
                render_frame_cameras({&cam}, {}, "test-offscreen");
                expect(spy.retain_depth_calls == 0,
                       "camera_needs_legacy_prepass_targets skips retain_depth when deferred mesh is frustum-culled");

                // Move mesh in front of camera -> visible list includes it -> retain_depth called!
                dtr.set_local_position({0.0f, 0.0f, 0.0f});
                spy.retain_depth_calls = 0;
                render_frame_cameras({&cam}, {}, "test-onscreen");
                expect(spy.retain_depth_calls > 0,
                       "camera_needs_legacy_prepass_targets calls retain_depth when deferred mesh is visible");

                // Test submit_legacy_particle_draw cached single-pass vs read-override fallback.
                set_renderer_enabled(&dmr, false);
                gfx::DrawCall pcall;
                const gfx::VertexAttrib pattr{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
                auto pvb = spy.create_buffer(gfx::BufferKind::Vertex, sizeof(tpos), tpos, gfx::BufferUsage::Static);
                pcall.attribs = &pattr;
                pcall.attrib_count = 1;
                pcall.streams[0] = {pvb.get(), sizeof(Vector3), 0};
                pcall.stream_count = 1;
                pcall.index_count = 3;

                MaterialPropertyBlock unread_block;
                auto& unread_ovr = unread_block.props;
                const float one[4] = {1, 1, 1, 1};
                unread_ovr.set_vector(property_id("_RendererColor"), one);
                unread_ovr.set_vector(property_id("_Flip"), one);

                int unread_draws = 0;
                float read_ovr_val = 0.0f;
                CameraHooks hooks;
                hooks.render_object = [&](Camera*) {
                    spy.draws.clear();
                    spy.last_ps_cb0[0] = 0.0f;
                    const bool ok1 = submit_legacy_particle_draw(&lp_sp_mat, unread_ovr, pcall);
                    unread_draws = ok1 ? int(spy.draws.size()) : -1;

                    MaterialPropertyBlock read_block;
                    read_block.props = unread_ovr;
                    read_block.props.set_float(p_tint, 9.5f);
                    spy.last_ps_cb0[0] = 0.0f;
                    if (submit_legacy_particle_draw(&lp_sp_mat, read_block.props, pcall)) {
                        flush_legacy_prepass();
                        read_ovr_val = spy.last_ps_cb0[0];
                    }
                };
                render_frame_cameras({&cam}, hooks, "test-legacy-particle");
                expect(unread_draws == 1,
                       "submit_legacy_particle_draw with unread overrides uses cached single-pass bypass (1 draw)");
                expect(std::fabs(read_ovr_val - 9.5f) < 1e-4f,
                       "submit_legacy_particle_draw with shader-read override falls back and delivers overridden value");
            }
        }
        set_device_for_test(nullptr);
    }

    // Legacy deferred per-light screen-space scissor projection (point + sphere-cap spot lights, flip, near-plane).
    {
        const int W = 960, H = 544;
        const gfx::Viewport vp{0, 0, W, H};
        const Matrix4 view = Matrix4::identity();
        const Matrix4 proj_gl = Matrix4::perspective(60.0f, float(W) / float(H), 0.5f, 100.0f);
        const Matrix4 proj_rt = gpu_projection(proj_gl, true);    // into_texture = true -> flip = false
        const Matrix4 proj_bb = gpu_projection(proj_gl, false);   // into_texture = false -> flip = true

        auto make_point = [](Vector3 p, float range) {
            PrepassLight l{};
            l.source = {p.x, p.y, p.z, range > 0.0f ? 1.0f / (range * range) : 0.0f};
            l.color = {1, 1, 1, 0};
            return l;
        };
        auto make_spot = [](Vector3 p, Vector3 fwd, float range, float angle_deg) {
            const float fl = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
            const float half = angle_deg * 0.5f * 3.14159265358979323846f / 180.0f;
            PrepassLight l{};
            l.source = {p.x, p.y, p.z, 1.0f / (range * range)};
            l.color = {1, 1, 1, 0};
            l.cone = {fwd.x / fl, fwd.y / fl, fwd.z / fl, 1.0f / std::tan(half)};
            return l;
        };

        // 1. Directional light -> Full.
        {
            PrepassLight dir{};
            dir.source = {0, 1, 0, 0};
            const auto sc = render::detail::prepass_light_scissor(dir, view, proj_rt, false, vp, W, H);
            expect(sc.kind == LightScissorKind::Full, "prepass scissor: directional light is Full");
        }

        // 2. Point light cases: centered Clipped, offscreen Empty, behind Empty, past-far Empty, eye-inside Full, flip Y.
        {
            const auto c = render::detail::prepass_light_scissor(make_point({0, 0, -10}, 1.5f), view, proj_rt, false, vp, W, H);
            expect(c.kind == LightScissorKind::Clipped && c.rect.width > 50 && c.rect.width < W / 2,
                   "prepass scissor: centered point light is Clipped");
            const auto beh = render::detail::prepass_light_scissor(make_point({0, 0, 5}, 2.0f), view, proj_rt, false, vp, W, H);
            expect(beh.kind == LightScissorKind::Empty, "prepass scissor: point light behind camera is Empty");
            const auto far_l = render::detail::prepass_light_scissor(make_point({0, 0, -120}, 5.0f), view, proj_rt, false, vp, W, H);
            expect(far_l.kind == LightScissorKind::Empty, "prepass scissor: point light past far plane is Empty");
            const auto enc = render::detail::prepass_light_scissor(make_point({0, 0, 0}, 5.0f), view, proj_rt, false, vp, W, H);
            expect(enc.kind == LightScissorKind::Full, "prepass scissor: point light enclosing camera eye is Full");
            // Upper-world point (+Y) in backbuffer (flip=true) maps to bottom of light buffer (y >= H/2), matching RT.
            const auto top_rt = render::detail::prepass_light_scissor(make_point({0, 2.5f, -10}, 1.0f), view, proj_rt, false, vp, W, H);
            const auto top_bb = render::detail::prepass_light_scissor(make_point({0, 2.5f, -10}, 1.0f), view, proj_bb, true, vp, W, H);
            expect(top_rt.kind == LightScissorKind::Clipped && top_bb.kind == LightScissorKind::Clipped &&
                       top_rt.rect.x == top_bb.rect.x && top_rt.rect.y == top_bb.rect.y &&
                       top_rt.rect.width == top_bb.rect.width && top_rt.rect.height == top_bb.rect.height &&
                       top_bb.rect.y >= H / 2,
                   "prepass scissor: flip=true matches into_texture=true light buffer Y orientation");
        }

        // 3. Spot light edge cases: behind pointing away, behind pointing across near plane, inside cone, NaN guard.
        {
            const auto away = render::detail::prepass_light_scissor(
                make_spot({0, 0, 2}, {0, 0, 1}, 10.0f, 40.0f), view, proj_rt, false, vp, W, H);
            expect(away.kind == LightScissorKind::Empty, "prepass scissor: spot behind camera pointing away is Empty");
            const auto cross = render::detail::prepass_light_scissor(
                make_spot({0, 0, 1}, {0, 0, -1}, 10.0f, 40.0f), view, proj_rt, false, vp, W, H);
            expect(cross.kind != LightScissorKind::Empty,
                   "prepass scissor: spot behind camera shining across near plane is never Empty");
            const auto inside = render::detail::prepass_light_scissor(
                make_spot({0, 0, 2}, {0, 0, -1}, 20.0f, 90.0f), view, proj_rt, false, vp, W, H);
            expect(inside.kind == LightScissorKind::Full,
                   "prepass scissor: wide spot enclosing camera frustum falls back to Full");
            PrepassLight bad{};
            bad.source = {0, 0, -5, std::numeric_limits<float>::quiet_NaN()};
            expect(render::detail::prepass_light_scissor(bad, view, proj_rt, false, vp, W, H).kind ==
                       LightScissorKind::Full,
                   "prepass scissor: non-finite light falls back to Full");
        }

        // 4. Exhaustive pixel-containment check across narrow (20 deg, testing spherical far rim z=0.95*R),
        // wide (150 deg), tilted, near-plane-crossing, and point lights for both flip=false and flip=true,
        // under both an identity camera view and a rotated/translated non-identity camera view.
        {
            const int BW = 64, BH = 64;
            const gfx::Viewport bvp{0, 0, BW, BH};
            const Matrix4 bproj_gl = Matrix4::perspective(60.0f, 1.0f, 0.5f, 50.0f);
            const PrepassLight local_cases[] = {
                make_point({-1.5f, 1.2f, -6.0f}, 2.2f),
                make_point({2.5f, -0.8f, -1.2f}, 2.0f),             // crosses near plane
                make_spot({-3.0f, 0.0f, -6.0f}, {1.0f, 0.0f, 0.0f}, 5.0f, 20.0f),   // narrow spot (far rim!)
                make_spot({2.0f, 2.0f, -8.0f}, {-0.6f, -0.8f, 0.0f}, 6.0f, 35.0f),  // tilted spot
                make_spot({0.0f, 0.0f, -5.0f}, {0.3f, 0.2f, -1.0f}, 3.5f, 150.0f),  // wide spot
                make_spot({0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.0f}, 8.0f, 14.0f),    // narrow behind-camera crossing near
            };
            const float qx = 0.15f, qy = -0.35f, qz = 0.08f, qw = 0.92f;
            const float qinv = 1.0f / std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
            const Matrix4 cam_worlds[2] = {
                Matrix4::identity(),
                Matrix4::trs({3.0f, -1.5f, 4.0f}, {qx * qinv, qy * qinv, qz * qinv, qw * qinv}, {1, 1, 1}),
            };
            bool all_contained = true;
            int total_lit_checked = 0;
            int total_clipped = 0;
            for (const Matrix4& cam_world : cam_worlds) {
                const Matrix4 cam_view = cam_world.inverse();
                for (bool flip : {false, true}) {
                    const Matrix4 bproj_gpu = gpu_projection(bproj_gl, !flip);
                    const Matrix4 clip_to_world = (bproj_gpu * cam_view).inverse();
                    for (const PrepassLight& local_l : local_cases) {
                        PrepassLight l = local_l;
                        const Vector3 wp = cam_world.point({local_l.source.x, local_l.source.y, local_l.source.z});
                        l.source.x = wp.x;
                        l.source.y = wp.y;
                        l.source.z = wp.z;
                        if (local_l.cone.w > 0.0f) {
                            const Vector3 wf = cam_world.vector({local_l.cone.x, local_l.cone.y, local_l.cone.z});
                            l.cone.x = wf.x;
                            l.cone.y = wf.y;
                            l.cone.z = wf.z;
                        }
                        const auto sc = render::detail::prepass_light_scissor(l, cam_view, bproj_gpu, flip, bvp, BW, BH);
                        if (sc.kind == LightScissorKind::Clipped) ++total_clipped;
                        for (int py = 0; py < BH; ++py) {
                            for (int px = 0; px < BW; ++px) {
                                const float pix_x = float(px) + 0.5f;
                                const float pix_y = flip ? (float(BH) - (float(py) + 0.5f)) : (float(py) + 0.5f);
                                const float ndc_x = pix_x / float(BW) * 2.0f - 1.0f;
                                const float ndc_y = pix_y / float(BH) * -2.0f + 1.0f;
                                for (float z : {0.98f, 0.75f, 0.4f, 0.15f, 0.05f, 0.01f}) {
                                    const float hx = clip_to_world.at(0, 0) * ndc_x + clip_to_world.at(0, 1) * ndc_y +
                                                     clip_to_world.at(0, 2) * z + clip_to_world.at(0, 3);
                                    const float hy = clip_to_world.at(1, 0) * ndc_x + clip_to_world.at(1, 1) * ndc_y +
                                                     clip_to_world.at(1, 2) * z + clip_to_world.at(1, 3);
                                    const float hz = clip_to_world.at(2, 0) * ndc_x + clip_to_world.at(2, 1) * ndc_y +
                                                     clip_to_world.at(2, 2) * z + clip_to_world.at(2, 3);
                                    const float hw = clip_to_world.at(3, 0) * ndc_x + clip_to_world.at(3, 1) * ndc_y +
                                                     clip_to_world.at(3, 2) * z + clip_to_world.at(3, 3);
                                    if (!(hw > 1e-6f)) continue;
                                    const float wx = hx / hw, wy = hy / hw, wz = hz / hw;
                                    const float lx = l.source.x - wx, ly = l.source.y - wy, lz = l.source.z - wz;
                                    const float d2 = (lx * lx + ly * ly + lz * lz) * l.source.w;
                                    if (d2 >= 1.0f) continue;
                                    if (l.cone.w > 0.0f) {
                                        const float axial = -(lx * l.cone.x + ly * l.cone.y + lz * l.cone.z);
                                        if (axial <= 0.0f) continue;
                                        const float px_c = lx + axial * l.cone.x;
                                        const float py_c = ly + axial * l.cone.y;
                                        const float pz_c = lz + axial * l.cone.z;
                                        const float radius =
                                            std::sqrt(px_c * px_c + py_c * py_c + pz_c * pz_c) * l.cone.w / axial;
                                        if (radius >= 1.0f) continue;
                                    }
                                    ++total_lit_checked;
                                    const bool in_rect =
                                        sc.kind == LightScissorKind::Full ||
                                        (sc.kind == LightScissorKind::Clipped && px >= sc.rect.x && py >= sc.rect.y &&
                                         px < sc.rect.x + sc.rect.width && py < sc.rect.y + sc.rect.height);
                                    if (!in_rect) all_contained = false;
                                }
                            }
                        }
                    }
                }
            }
            expect(all_contained && total_lit_checked > 1000 && total_clipped >= 16,
                   "prepass scissor: dense grid containment has zero false negatives across identity & rotated/translated views");
        }
    }

    return failures ? 1 : 0;
}
