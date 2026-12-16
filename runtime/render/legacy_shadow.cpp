// Independent directional and spot maps for perspective legacy deferred cameras.
#ifndef __vita__
#include "assets/settings.h"
#include "render/renderer_internal.h"
#include "render/lighting.h"
#include "render/camera.h"
#include "render/scene_internal.h"
#include "gfx/d3d11/hlsl.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace radical::render::detail {

LegacyShadow g_legacy_shadow, g_legacy_spot_shadow;

namespace {

constexpr int kSize = 2048;

#define RADICAL_SHADOW_CASTER_COMMON R"(
cbuffer Shadow : register(b0) {
    float4x4 objectToWorld;
    float4x4 worldToObject;
    float4x4 worldToClip;
    float4 lightPos;   // directional: (toLight, 0); spot: (position, 1)
    float4 lightFwd;   // light forward axis in world space
    float4 shadowBias; // x: depthBias (<= 0), y: clampNear, z: normalBias, w: 0
};
float4 casterPos(float3 position, float3 normal) {
    float3 wPos = mul(objectToWorld, float4(position, 1)).xyz;
    if (shadowBias.z != 0) {
        float3 wNormal = mul(normal, (float3x3)worldToObject);
        float n2 = dot(wNormal, wNormal);
        if (n2 > 1e-12) {
            wNormal *= rsqrt(n2);
            float3 toLight = lightPos.xyz - wPos * lightPos.w;
            float l2 = dot(toLight, toLight);
            if (l2 > 1e-12) {
                float shadowCos = dot(wNormal, toLight * rsqrt(l2));
                float shadowSine = sqrt(saturate(1 - shadowCos * shadowCos));
                float scale = lightPos.w > 0 ? max(dot(wPos - lightPos.xyz, lightFwd.xyz), 0.0) : 1.0;
                wPos -= wNormal * (shadowBias.z * scale * shadowSine);
            }
        }
    }
    float4 clipPos = mul(worldToClip, float4(wPos, 1));
    if (shadowBias.x < 0 && clipPos.w > 0)
        clipPos.z += max(-1.0, shadowBias.x / clipPos.w);
    float clamped = min(clipPos.z, clipPos.w);
    clipPos.z = lerp(clipPos.z, clamped, shadowBias.y);
    return clipPos;
}
)"

constexpr char kCaster[] = RADICAL_SHADOW_CASTER_COMMON R"(
float4 main(float3 position : POSITION, float3 normal : NORMAL) : SV_Position {
    return casterPos(position, normal);
}
)";

constexpr char kCutoutVertex[] = RADICAL_SHADOW_CASTER_COMMON R"(
float4 main(float3 position : POSITION, float3 normal : NORMAL, float2 texcoord : TEXCOORD0,
            out float2 uv : TEXCOORD0) : SV_Position {
    uv = texcoord;
    return casterPos(position, normal);
}
)";

#undef RADICAL_SHADOW_CASTER_COMMON
constexpr char kCutoutFragment[] = R"(
Texture2D mainTex : register(t0);
SamplerState mainSampler : register(s0);
cbuffer Cutout : register(b0) { float4 st; float alpha; float cutoff; };
// Keep the vertex signature's first register so TEXCOORD0 reads the second.
void main(float4 position : SV_Position, float2 uv : TEXCOORD0) {
    clip(mainTex.Sample(mainSampler, uv * st.xy + st.zw).a * alpha - cutoff);
}
)";

struct CasterConstants {
    Matrix4 object_to_world;
    Matrix4 world_to_object;
    Matrix4 world_to_clip;
    Vector4 light_pos;
    Vector4 light_fwd;
    Vector4 shadow_bias;
};

struct Resources {
    gfx::Device* dev = nullptr;
    std::unique_ptr<gfx::Program> vs;
    std::unique_ptr<gfx::Program> cutout_vs, cutout_ps;
    bool tried_cutout = false;
    std::unique_ptr<gfx::Texture> directional_map, spot_map;
    Matrix4 world_to_clip;
    Vector4 light_pos;
    Vector4 light_fwd;
    Vector4 bias;
    bool spot = false;

    gfx::Texture* prepare(gfx::Device* device, bool spot, int width, int height) {
        if (dev != device) {
            *this = {};
            dev = device;
            vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kCaster);
        }
        if (!vs) return nullptr;
        auto& map = spot ? spot_map : directional_map;
        if (!map || map->desc.width != width || map->desc.height != height) {
            gfx::TextureDesc desc{width, height, 1, gfx::Format::D32F, true};
            desc.no_reclaim = desc.sample_depth = true;
            map = dev->create_texture(desc);
        }
        return map.get();
    }
};
Resources resources;

struct Caster {
    const Renderer* renderer;
    const Queued* queued;
    Vector3 center, extents;
};

// Fit XY only to receivers. Distant casters cannot dilute the resolution of the visible scene.
struct Bounds {
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    void include(Vector3 c, Vector3 e, Vector3 eye, float distance) {
        // Conservatively clip each receiver to the box around the camera's shadow sphere.
        // Keep upstream casters outside that box if they project into it.
        Vector3 a{std::max(c.x - e.x, eye.x - distance), std::max(c.y - e.y, eye.y - distance),
                  std::max(c.z - e.z, eye.z - distance)};
        Vector3 b{std::min(c.x + e.x, eye.x + distance), std::min(c.y + e.y, eye.y + distance),
                  std::min(c.z + e.z, eye.z + distance)};
        if (a.x > b.x || a.y > b.y || a.z > b.z) return;
        lo = {std::min(lo.x, a.x), std::min(lo.y, a.y), std::min(lo.z, a.z)};
        hi = {std::max(hi.x, b.x), std::max(hi.y, b.y), std::max(hi.z, b.z)};
    }
    bool intersect(const Bounds& b) {
        lo = {std::max(lo.x, b.lo.x), std::max(lo.y, b.lo.y), std::max(lo.z, b.lo.z)};
        hi = {std::min(hi.x, b.hi.x), std::min(hi.y, b.hi.y), std::min(hi.z, b.hi.z)};
        return lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z;
    }
    bool overlaps(const Caster& caster) const {
        const Vector3 c = caster.center, e = caster.extents;
        return c.x + e.x >= lo.x && c.x - e.x <= hi.x && c.y + e.y >= lo.y && c.y - e.y <= hi.y && c.z - e.z <= hi.z;
    }
};

// Only device state is redirected. Keep the active RenderTexture and the GL matrices untouched.
struct RestoreTarget {
    gfx::Device* dev;
    ~RestoreTarget() {
        dev->set_render_target(g_target_rt ? g_target_rt->color.get() : nullptr,
                               g_target_rt ? g_target_rt->depth.get() : nullptr);
        const Rect r = pixel_viewport();
        dev->set_viewport({int(r.x), g_target_is_texture ? int(r.y) : g_target_h - int(r.y + r.height),
                           int(r.width), int(r.height)});
    }
};

// Unity's directional atlas is a power of two. In the D3D11 editor a High atlas
// steps from 1024 to 2048 between 539 and 540 pixels along the longer axis.
// Two cascades use just the first row. Four use both, ordered left to right.
int cascade_tile_size(const Camera* cam, int resolution) {
    const Rect rect = camera_pixel_rect(cam);
    const float pixels = std::max(rect.width, rect.height);
    const float desired = pixels * 0.95f * float(1 << std::clamp(resolution, 0, 3));
    int width = 32;
    while (width < 4096 && width * 2 <= desired) width *= 2;
    return width / 2;
}

// Compute receiver volumes in light space and selection tests in world space.
// CloseFit splits the axial range. StableFit splits the usable frustum diagonal
// and encloses each slice in a sphere, independent of the light orientation.
int split_directional(const Camera* cam, const Matrix4& view, float distance, LegacyShadow& shadow, Bounds* slices) {
    const auto& quality = assets::settings().cascades;
    const float near_z = cam->near_clip;
    const int count = quality.count;
    if ((count != 2 && count != 4) || !(distance > near_z)) return kSize;
    const auto& s = quality.split4;
    const float ratios[] = {0, count == 2 ? quality.split2 : s.x, count == 2 ? 1.0f : s.y, s.z, 1};
    for (int i = 0; i < count; ++i)
        if (!(ratios[i + 1] > ratios[i])) return kSize;  // malformed profile: keep the single-map path

    shadow.count = count;
    shadow.stable = quality.projection != 0;
    const Matrix4 world_to_camera = camera_world_to_local(cam);
    const Matrix4 camera = world_to_camera.inverse();
    const Matrix4 projection = camera_projection(cam);
    const Vector3 forward = camera.vector({0, 0, 1});
    const float x = (1 + std::abs(projection.m[8])) / projection.m[0];
    const float y = (1 + std::abs(projection.m[9])) / projection.m[5];
    const float slope2 = x * x + y * y;
    float range = distance - near_z;
    if (shadow.stable) {
        // Measured unity_ShadowFadeCenterAndType places the centre ahead of the
        // eye by 1/3, 4/15 and 1/5 of shadowDistance for 30, 60 and 90 degrees.
        // Intersect a frustum corner ray with that sphere in units of distance.
        const float c = 0.4f * (1 - std::clamp(cam->field_of_view, 0.0f, 180.0f) / 180);
        const Vector3 center = camera.point({0, 0, c * distance});
        shadow.fade = {center.x, center.y, center.z, c * distance};
        range *= (c + std::sqrt(c * c + (1 + slope2) * (1 - 2 * c))) / (1 + slope2);
    } else {
        shadow.fade = {forward.x, forward.y, forward.z, world_to_camera.m[14]};
    }
    const Matrix4 to_light = view * camera;
    for (int i = 0; i < count; ++i) {
        const float a = near_z + range * ratios[i], b = near_z + range * ratios[i + 1];
        if (shadow.stable) {
            // Equate distances to near and far corners, stopping at the far
            // plane once its corners alone determine the minimum radius.
            const float z = std::min(b, (a + b) * (1 + slope2) * 0.5f);
            const float r2 = (b - z) * (b - z) + b * b * slope2;
            const Vector3 center = camera.point({0, 0, z});
            shadow.tiles[i].split = {center.x, center.y, center.z, r2};
            const float radius = std::sqrt(r2);
            const Vector3 p = view.point(center);
            slices[i] = {{p.x - radius, p.y - radius, p.z - radius},
                         {p.x + radius, p.y + radius, p.z + radius}};
        } else {
            shadow.tiles[i].split = {forward.x, forward.y, forward.z, b - world_to_camera.m[14]};
            for (float z : {a, b}) {
                const Vector3 center{projection.m[8] * z / projection.m[0], projection.m[9] * z / projection.m[5], z};
                Vector3 p, e;
                transform_aabb(to_light, center, {z / projection.m[0], z / projection.m[5], 0}, p, e);
                slices[i].include(p, e, {}, FLT_MAX);
            }
        }
    }
    return cascade_tile_size(cam, quality.resolution);
}

bool prepare_tile(const Light& light, const Matrix4& view, const std::vector<Caster>& casters,
                  Bounds& receivers, const Bounds* sphere, int size, ShadowTile& tile) {
    const bool spot = light.type == Light::Spot;
    Matrix4 projection;
    float texel, depth_bias;
    if (spot) {
        // Off-axis receivers can have blockers nearer the axis. Keep the whole
        // cone up to the last receiver, including casters outside the camera.
        const float near_z = std::max(0.001f, light.shadow_near_plane);
        const float far_z = std::min(light.range, receivers.hi.z);
        if (!(far_z > near_z) || receivers.lo.z > light.range) return false;
        projection = Matrix4::perspective(std::clamp(light.spot_angle, 1.0f, 179.0f), 1, near_z, light.range);
        const float half = far_z / projection.m[0];
        if (receivers.lo.x > half || receivers.hi.x < -half || receivers.lo.y > half || receivers.hi.y < -half) return false;
        receivers = {{-half, -half, near_z}, {half, half, far_z}};
        // One texel in world units per unit of light-space Z. Perspective
        // depth has derivative -near*far / ((far-near)*Z^2), so dividing a
        // world-unit depth bias by clip.w in the caster vertex shader gives
        // a constant world-space offset at every distance.
        texel = 2 / (size * projection.m[0]);
        depth_bias = near_z * light.range / (light.range - near_z);
    } else {
        float near_z = FLT_MAX;
        for (const Caster& caster : casters)
            if (receivers.overlaps(caster)) near_z = std::min(near_z, caster.center.z - caster.extents.z);
        if (near_z == FLT_MAX) return false;
        // Snap the light-space centre to whole texels. Leave room for normal offset and the rounding.
        const Bounds& fit = sphere ? *sphere : receivers;
        const Vector3 lo = fit.lo, hi = fit.hi;
        const float side = std::max({hi.x - lo.x, hi.y - lo.y, 0.001f});
        // The measured StableFit projection pads the diameter by ten texels.
        texel = sphere ? side * (1 + 10.0f / size) / size : side / (size - 4);
        const float cx = std::round((lo.x + hi.x) * 0.5f / texel) * texel;
        const float cy = std::round((lo.y + hi.y) * 0.5f / texel) * texel;
        const float half = texel * (size / 2);
        near_z = std::min(near_z, receivers.lo.z) - std::max(light.shadow_near_plane, texel);
        const float far_z = receivers.hi.z + texel;
        projection = Matrix4::ortho(cx - half, cx + half, cy - half, cy + half, near_z, far_z);
        // Light.shadowBias is in world units; map it to reversed-Z [0, 1] depth.
        depth_bias = 1.0f / (far_z - near_z);
    }
    // Light-local +Z is forward. Flip to GL view space, then use the camera's D3D convention.
    tile.world_to_clip = gpu_projection(projection, true) * Matrix4::scale(1, 1, -1) * view;
    tile.bias = {-std::max(light.shadow_bias, 0.0f) * depth_bias, std::max(light.shadow_normal_bias, 0.0f) * texel,
                 float(size), light.shadows == 2 ? 1.0f : 0.0f};
    return true;
}

void render_map(Camera* cam, const std::vector<Item>& items, gfx::Device* dev, float distance,
                Light::Type type, LegacyShadow& shadow) {
    Matrix4 view;
    const Light* light = prepass_shadow_light(cam->culling_mask, type, view);
    if (!light) return;

    const Transform* camera = cam->game_object ? cam->game_object->transform() : nullptr;
    const Vector3 eye = view.point(camera ? camera->position() : Vector3{});
    Bounds receivers;
    std::vector<Caster> casters;
    std::vector<ShadowMesh> meshes;
    collect_shadow_meshes(cam, light->culling_mask, light->rendering_layer_mask, meshes);
    for (const ShadowMesh& m : meshes) {
        Vector3 c, e;
        transform_aabb(view, m.center, m.extents, c, e);
        const Renderer* r = m.renderer;
        if (m.visible && r->receive_shadows && r->shadow_casting_mode != 3) receivers.include(c, e, eye, distance);
        if (r->shadow_casting_mode) casters.push_back({r, nullptr, c, e});
    }
    for (const Item& item : items) {
        const Queued& q = *item.q;
        if (q.quad_data || q.material->queue() > 2500 || !(light->rendering_layer_mask & 1) ||
            !(light->culling_mask & cam->culling_mask & (1u << (q.layer & 31)))) continue;
        Vector3 c, e;
        transform_aabb(view * q.matrix, q.mesh->center, q.mesh->extents, c, e);
        if (q.receive_shadows && q.cast_shadows != 3) receivers.include(c, e, eye, distance);
        if (q.cast_shadows) casters.push_back({nullptr, &q, c, e});
    }
    if (receivers.lo.x > receivers.hi.x) return;
    const bool spot = type == Light::Spot;
    Bounds slices[4], ranges[4];
    const int size = spot ? kSize : split_directional(cam, view, distance, shadow, slices);
    bool any = false;
    for (int i = 0; i < shadow.count; ++i) {
        ranges[i] = receivers;
        if (shadow.count > 1 && !ranges[i].intersect(slices[i])) continue;
        any |= prepare_tile(*light, view, casters, ranges[i], shadow.stable ? &slices[i] : nullptr, size,
                            shadow.tiles[i]);
    }
    if (!any) return;
    shadow.map = resources.prepare(dev, spot, size * (shadow.count > 1 ? 2 : 1), size * (shadow.count == 4 ? 2 : 1));
    if (!shadow.map) return;
    shadow.distance = distance;
    shadow.light = light;

    RestoreTarget restore{dev};
    dev->set_render_target(nullptr, shadow.map);
    const float empty[4] = {};
    dev->clear(false, empty, true, 0, false, 0);
    LightTarget target;
    ScopedLightTarget scope(&target);
    const Vector3 fwd{view.at(2, 0), view.at(2, 1), view.at(2, 2)};
    if (spot) {
        const Vector3 pos = view.inverse().point({0, 0, 0});
        resources.light_pos = {pos.x, pos.y, pos.z, 1.0f};
    } else {
        resources.light_pos = {-fwd.x, -fwd.y, -fwd.z, 0.0f};
    }
    resources.light_fwd = {fwd.x, fwd.y, fwd.z, 0.0f};
    resources.spot = spot;
    for (int i = 0; i < shadow.count; ++i) {
        if (!shadow.tiles[i].bias.z) continue;
        resources.world_to_clip = shadow.tiles[i].world_to_clip;
        resources.bias = shadow.tiles[i].bias;
        dev->set_viewport({(i & 1) * size, (i >> 1) * size, size, size});
        for (const Caster& caster : casters) {
            if (!ranges[i].overlaps(caster)) continue;
            if (spot && caster.center.z + caster.extents.z < ranges[i].lo.z) continue;
            if (const Renderer* r = caster.renderer) {
                target.casting = r->shadow_casting_mode;
                const Transform* t = r->render_transform();
                draw_mesh_renderer(r, t ? transform_local_to_world(t) : Matrix4::identity());
            } else {
                const Queued& q = *caster.queued;
                target.casting = q.cast_shadows;
                submit_mesh_draw(q.mesh, q.submesh, q.matrix, q.material, q.has_props ? &q.props : nullptr);
            }
        }
    }
}

}  // namespace

void render_legacy_shadow(Camera* cam, const std::vector<Item>& items) {
    g_legacy_shadow = {};
    g_legacy_spot_shadow = {};
    if (cam->rendering_path != Camera::DeferredLighting || cam->orthographic) return;
    const float distance = std::min(assets::settings().shadow_distance, cam->far_clip);
    if (!(distance > 0)) return;
    gfx::Device* dev = device();
    if (!dev || !(g_target_rt ? g_target_rt->depth.get() : dev->backbuffer_depth())) return;
    render_map(cam, items, dev, distance, Light::Directional, g_legacy_shadow);
    render_map(cam, items, dev, distance, Light::Spot, g_legacy_spot_shadow);
}

void submit_shadow_caster(const Matrix4& world, gfx::DrawCall geometry, int mode, const ShadowCutout& cutout) {
    bool has_normal = false;
    for (int i = 0; i < geometry.attrib_count; ++i) {
        if (geometry.attribs[i].semantic == gfx::Semantic::Normal) {
            has_normal = true;
            break;
        }
    }
    const float normal_bias = has_normal ? resources.bias.y : 0.0f;
    const CasterConstants cb{
        world,
        normal_bias != 0.0f ? world.inverse() : Matrix4::identity(),
        resources.world_to_clip,
        resources.light_pos,
        resources.light_fwd,
        {resources.bias.x, resources.spot ? 0.0f : 1.0f, normal_bias, 0.0f},
    };
    resources.dev->set_constants(gfx::Stage::Vertex, 0, &cb, sizeof cb);
    geometry.vs = resources.vs.get();
    geometry.ps = nullptr;
    if (cutout.texture && !resources.tried_cutout) {
        resources.tried_cutout = true;
        resources.cutout_vs = gfx::compile_hlsl(resources.dev, gfx::Stage::Vertex, kCutoutVertex);
        resources.cutout_ps = gfx::compile_hlsl(resources.dev, gfx::Stage::Fragment, kCutoutFragment);
    }
    if (cutout.texture && resources.cutout_vs && resources.cutout_ps) {
        geometry.vs = resources.cutout_vs.get();
        geometry.ps = resources.cutout_ps.get();
        const float params[8] = {cutout.st[0], cutout.st[1], cutout.st[2], cutout.st[3], cutout.alpha, cutout.cutoff};
        resources.dev->set_constants(gfx::Stage::Fragment, 0, params, sizeof params);
        resources.dev->set_texture(gfx::Stage::Fragment, 0, cutout.texture);
        resources.dev->set_sampler(gfx::Stage::Fragment, 0, cutout.sampler);
    }
    const float det3 =
        world.m[0] * (world.m[5] * world.m[10] - world.m[9] * world.m[6]) -
        world.m[4] * (world.m[1] * world.m[10] - world.m[9] * world.m[2]) +
        world.m[8] * (world.m[1] * world.m[6] - world.m[5] * world.m[2]);
    geometry.state.ztest = 7;  // GreaterEqual, clear depth 0
    geometry.state.zwrite = true;
    geometry.state.front_ccw = det3 >= 0.0f;
    geometry.state.cull = mode == 2 ? 0 : 2;  // TwoSided
    geometry.state.offset_factor = resources.bias.w > 0 ? -1.5f : -1.0f;
    resources.dev->draw(geometry);
    if (geometry.ps) resources.dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
}

}  // namespace radical::render::detail
#endif
