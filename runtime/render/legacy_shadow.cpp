// One orthographic directional shadow map for perspective legacy deferred cameras.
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

LegacyShadow g_legacy_shadow;

namespace {

constexpr int kSize = 2048;
constexpr char kCaster[] = R"(
cbuffer Shadow : register(b0) { float4x4 objectToClip; };
float4 main(float3 position : POSITION) : SV_Position {
    return mul(objectToClip, float4(position, 1));
}
)";

struct Resources {
    gfx::Device* dev = nullptr;
    std::unique_ptr<gfx::Program> vs;
    std::unique_ptr<gfx::Texture> map;

    bool prepare(gfx::Device* device) {
        if (dev != device) {
            *this = {};
            dev = device;
            vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kCaster);
        }
        if (!vs) return false;
        if (!map) {
            gfx::TextureDesc desc{kSize, kSize, 1, gfx::Format::D32F, true};
            desc.no_reclaim = desc.sample_depth = true;
            map = dev->create_texture(desc);
        }
        return bool(map);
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

}  // namespace

void render_legacy_shadow(Camera* cam, const std::vector<Item>& items) {
    g_legacy_shadow = {};
    if (cam->rendering_path != Camera::DeferredLighting || cam->orthographic) return;
    const float distance = std::min(assets::settings().shadow_distance, cam->far_clip);
    if (!(distance > 0)) return;
    gfx::Device* dev = device();
    if (!dev || !(g_target_rt ? g_target_rt->depth.get() : dev->backbuffer_depth())) return;
    Matrix4 view;
    const Light* light = prepass_shadow_light(cam->culling_mask, view);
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
    float near_z = FLT_MAX;
    for (const Caster& caster : casters)
        if (receivers.overlaps(caster)) near_z = std::min(near_z, caster.center.z - caster.extents.z);
    if (near_z == FLT_MAX || !resources.prepare(dev)) return;

    // Snap the light-space centre to whole texels. Leave room for normal offset and the rounding.
    const Vector3 lo = receivers.lo, hi = receivers.hi;
    const float texel = std::max({hi.x - lo.x, hi.y - lo.y, 0.001f}) / (kSize - 4);
    const float cx = std::round((lo.x + hi.x) * 0.5f / texel) * texel;
    const float cy = std::round((lo.y + hi.y) * 0.5f / texel) * texel;
    const float half = texel * (kSize / 2);
    near_z = std::min(near_z, lo.z) - std::max(light->shadow_near_plane, texel);
    const float far_z = hi.z + texel;
    // Light-local +Z is forward. Flip to GL view space, then use the camera's D3D convention.
    const Matrix4 projection = Matrix4::ortho(cx - half, cx + half, cy - half, cy + half, near_z, far_z);
    g_legacy_shadow.world_to_clip = gpu_projection(projection, true) * Matrix4::scale(1, 1, -1) * view;
    g_legacy_shadow.bias = {std::max(light->shadow_bias, 0.0f) * texel / (far_z - near_z),
                            std::max(light->shadow_normal_bias, 0.0f) * texel, kSize, light->shadows == 2 ? 1.0f : 0.0f};
    g_legacy_shadow.distance = distance;
    g_legacy_shadow.light = light;
    g_legacy_shadow.map = resources.map.get();

    RestoreTarget restore{dev};
    dev->set_render_target(nullptr, resources.map.get());
    dev->set_viewport({0, 0, kSize, kSize});
    const float empty[4] = {};
    dev->clear(false, empty, true, 0, false, 0);
    LightTarget target;
    ScopedLightTarget scope(&target);
    for (const Caster& caster : casters) {
        if (!receivers.overlaps(caster)) continue;
        if (const Renderer* r = caster.renderer) {
            target.casting = r->shadow_casting_mode;
            const Transform* t = r->render_transform();
            draw_mesh_renderer(r, t ? transform_local_to_world(t) : Matrix4::identity());
        } else {
            const Queued& q = *caster.queued;
            target.casting = q.cast_shadows;
            submit_mesh_draw(q.mesh, q.submesh, q.matrix, q.material, nullptr);
        }
    }
}

void submit_shadow_caster(const Matrix4& world, gfx::DrawCall geometry, int mode) {
    const Matrix4 mvp = g_legacy_shadow.world_to_clip * world;
    resources.dev->set_constants(gfx::Stage::Vertex, 0, &mvp, sizeof mvp);
    geometry.vs = resources.vs.get();
    geometry.ps = nullptr;
    geometry.state.ztest = 7;  // GreaterEqual, clear depth 0
    geometry.state.zwrite = true;
    geometry.state.front_ccw = true;
    geometry.state.cull = mode == 2 ? 0 : 2;  // TwoSided
    geometry.state.offset_factor = -0.5f;  // cover half a texel's depth slope
    resources.dev->draw(geometry);
}

}  // namespace radical::render::detail
#endif
