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
constexpr char kCaster[] = R"(
cbuffer Shadow : register(b0) { float4x4 objectToClip; };
float4 main(float3 position : POSITION) : SV_Position {
    return mul(objectToClip, float4(position, 1));
}
)";

constexpr char kCutoutVertex[] = R"(
cbuffer Shadow : register(b0) { float4x4 objectToClip; };
float4 main(float3 position : POSITION, float2 texcoord : TEXCOORD0, out float2 uv : TEXCOORD0) : SV_Position {
    uv = texcoord;
    return mul(objectToClip, float4(position, 1));
}
)";
constexpr char kCutoutFragment[] = R"(
Texture2D mainTex : register(t0);
SamplerState mainSampler : register(s0);
cbuffer Cutout : register(b0) { float4 st; float alpha; float cutoff; };
// Keep the vertex signature's first register so TEXCOORD0 reads the second.
void main(float4 position : SV_Position, float2 uv : TEXCOORD0) {
    clip(mainTex.Sample(mainSampler, uv * st.xy + st.zw).a * alpha - cutoff);
}
)";

struct Resources {
    gfx::Device* dev = nullptr;
    std::unique_ptr<gfx::Program> vs;
    std::unique_ptr<gfx::Program> cutout_vs, cutout_ps;
    bool tried_cutout = false;
    std::unique_ptr<gfx::Texture> directional_map, spot_map;
    Matrix4 world_to_clip;

    gfx::Texture* prepare(gfx::Device* device, bool spot) {
        if (dev != device) {
            *this = {};
            dev = device;
            vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kCaster);
        }
        if (!vs) return nullptr;
        auto& map = spot ? spot_map : directional_map;
        if (!map) {
            gfx::TextureDesc desc{kSize, kSize, 1, gfx::Format::D32F, true};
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
    Matrix4 projection;
    float texel, depth_bias;
    if (spot) {
        // Off-axis receivers can have blockers nearer the axis. Keep the whole
        // cone up to the last receiver, including casters outside the camera.
        const float near_z = std::max(0.001f, light->shadow_near_plane);
        const float far_z = std::min(light->range, receivers.hi.z);
        if (!(far_z > near_z) || receivers.lo.z > light->range) return;
        projection = Matrix4::perspective(std::clamp(light->spot_angle, 1.0f, 179.0f), 1, near_z, light->range);
        const float half = far_z / projection.m[0];
        if (receivers.lo.x > half || receivers.hi.x < -half || receivers.lo.y > half || receivers.hi.y < -half) return;
        receivers = {{-half, -half, near_z}, {half, half, far_z}};
        // One texel in world units per unit of light-space Z. Perspective
        // depth has derivative near*far / ((far-near)*Z^2).
        texel = 2 / (kSize * projection.m[0]);
        depth_bias = texel * near_z * light->range / (light->range - near_z);
    } else {
        float near_z = FLT_MAX;
        for (const Caster& caster : casters)
            if (receivers.overlaps(caster)) near_z = std::min(near_z, caster.center.z - caster.extents.z);
        if (near_z == FLT_MAX) return;
        // Snap the light-space centre to whole texels. Leave room for normal offset and the rounding.
        const Vector3 lo = receivers.lo, hi = receivers.hi;
        texel = std::max({hi.x - lo.x, hi.y - lo.y, 0.001f}) / (kSize - 4);
        const float cx = std::round((lo.x + hi.x) * 0.5f / texel) * texel;
        const float cy = std::round((lo.y + hi.y) * 0.5f / texel) * texel;
        const float half = texel * (kSize / 2);
        near_z = std::min(near_z, lo.z) - std::max(light->shadow_near_plane, texel);
        const float far_z = hi.z + texel;
        projection = Matrix4::ortho(cx - half, cx + half, cy - half, cy + half, near_z, far_z);
        depth_bias = texel / (far_z - near_z);
    }
    shadow.map = resources.prepare(dev, spot);
    if (!shadow.map) return;
    // Light-local +Z is forward. Flip to GL view space, then use the camera's D3D convention.
    shadow.world_to_clip = gpu_projection(projection, true) * Matrix4::scale(1, 1, -1) * view;
    shadow.bias = {std::max(light->shadow_bias, 0.0f) * depth_bias,
                   std::max(light->shadow_normal_bias, 0.0f) * texel, kSize, light->shadows == 2 ? 1.0f : 0.0f};
    shadow.distance = distance;
    shadow.light = light;
    resources.world_to_clip = shadow.world_to_clip;

    RestoreTarget restore{dev};
    dev->set_render_target(nullptr, shadow.map);
    dev->set_viewport({0, 0, kSize, kSize});
    const float empty[4] = {};
    dev->clear(false, empty, true, 0, false, 0);
    LightTarget target;
    ScopedLightTarget scope(&target);
    for (const Caster& caster : casters) {
        if (!receivers.overlaps(caster)) continue;
        if (spot && caster.center.z + caster.extents.z < receivers.lo.z) continue;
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
    const Matrix4 mvp = resources.world_to_clip * world;
    resources.dev->set_constants(gfx::Stage::Vertex, 0, &mvp, sizeof mvp);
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
    geometry.state.ztest = 7;  // GreaterEqual, clear depth 0
    geometry.state.zwrite = true;
    geometry.state.front_ccw = true;
    geometry.state.cull = mode == 2 ? 0 : 2;  // TwoSided
    geometry.state.offset_factor = -0.5f;  // cover half a texel's depth slope
    resources.dev->draw(geometry);
    if (geometry.ps) resources.dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
}

}  // namespace radical::render::detail
#endif
