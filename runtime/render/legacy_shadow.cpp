// Shadow casters shared by legacy deferred cameras and forward lighting.
#include "core/profile.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "assets/settings.h"
#include "render/renderer_internal.h"
#include "render/lighting.h"
#include "render/visibility.h"
#include "render/camera.h"
#include "render/scene_internal.h"
#ifdef __vita__
#include "core/log.h"
#include "gfx/gxm/gxm.h"
#else
#include "gfx/d3d11/hlsl.h"
#endif

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#ifdef __vita__
#include <cstdlib>
#endif

namespace radical::render::detail {

LegacyShadow g_legacy_shadow, g_legacy_spot_shadow;
LegacyPointShadows g_legacy_point_shadows;

namespace {

constexpr int kSize = 2048;

#ifndef __vita__
#define RADICAL_SHADOW_CASTER_COMMON R"(
cbuffer Shadow : register(b0) {
    float4x4 objectToWorld;
    float4x4 worldToObject;
    float4x4 worldToClip;
    float4 lightPos;   // directional: (toLight, 0); spot: (position, 1)
    float4 lightFwd;   // light forward axis in world space
    float4 shadowBias; // x: depthBias (<= 0), y: clampNear, z: normalBias, w: 1 if worldToClip holds MVP
    float4 cutoutSt;   // xy: scale, zw: offset (cutout VS only)
};
float4 casterPos(float3 position, float3 normal) {
    float4 clipPos;
    if (shadowBias.w > 0.5) {
        clipPos = mul(worldToClip, float4(position, 1));
    } else {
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
        clipPos = mul(worldToClip, float4(wPos, 1));
    }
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
    uv = texcoord * cutoutSt.xy + cutoutSt.zw;
    return casterPos(position, normal);
}
)";

#undef RADICAL_SHADOW_CASTER_COMMON
constexpr char kCutoutFragment[] = R"(
Texture2D mainTex : register(t0);
SamplerState mainSampler : register(s0);
cbuffer Cutout : register(b0) { float alpha; float cutoff; float dither; float reflectivity; };
// Keep the vertex signature's first register so TEXCOORD0 reads the second.
void main(float4 position : SV_Position, float2 uv : TEXCOORD0) {
    float coverage = mainTex.Sample(mainSampler, uv).a * alpha;
    if (dither > 0.5) {
        // Approximate Standard's 4x4 dither mask in shadow-map texels.
        float2 p = floor(position.xy);
        float2 lo = fmod(p, 2);
        float2 hi = fmod(floor(p * 0.5), 2);
        float rank = 4 * (2 * abs(lo.x - lo.y) + lo.y) + 2 * abs(hi.x - hi.y) + hi.y;
        coverage = lerp(coverage, 1.0, reflectivity);
        clip(coverage * 16 - rank - 0.5);
    } else {
        clip(coverage - cutoff);
    }
}
)";
#endif

struct CasterConstants {
    Matrix4 object_to_world;
    Matrix4 world_to_object;
    Matrix4 world_to_clip;
    Vector4 light_pos;
    Vector4 light_fwd;
    Vector4 shadow_bias;
    Vector4 cutout_st;
};

#ifdef __vita__
gfx::ProgramLayout cg_caster_layout() {
    gfx::ProgramLayout layout;
    auto add = [&](const char* name, size_t off, size_t bytes) {
        layout.constants.push_back({name, 0, int(off), int(bytes)});
    };
    add("objectToWorld", offsetof(CasterConstants, object_to_world), sizeof(CasterConstants::object_to_world));
    add("worldToObject", offsetof(CasterConstants, world_to_object), sizeof(CasterConstants::world_to_object));
    add("worldToClip",   offsetof(CasterConstants, world_to_clip),   sizeof(CasterConstants::world_to_clip));
    add("lightPos",      offsetof(CasterConstants, light_pos),       sizeof(CasterConstants::light_pos));
    add("lightFwd",      offsetof(CasterConstants, light_fwd),       sizeof(CasterConstants::light_fwd));
    add("shadowBias",    offsetof(CasterConstants, shadow_bias),     sizeof(CasterConstants::shadow_bias));
    add("cutoutSt",      offsetof(CasterConstants, cutout_st),       sizeof(CasterConstants::cutout_st));
    return layout;
}

gfx::ProgramLayout cg_cutout_fragment_layout() {
    gfx::ProgramLayout layout;
    layout.constants = {
        {"cutoutParams", 0, 0, 16},
    };
    layout.textures = {
        {"mainTex", 0, 0},
    };
    return layout;
}
#endif

struct Resources {
    gfx::Device* dev = nullptr;
    std::unique_ptr<gfx::Program> vs;
    std::unique_ptr<gfx::Program> depth_ps;
    std::unique_ptr<gfx::Program> cutout_vs, cutout_ps;
    bool tried_cutout = false;
    std::unique_ptr<gfx::Texture> directional_map, spot_map, point_map;
    std::vector<std::unique_ptr<gfx::Texture>> forward_maps;
    std::unique_ptr<gfx::Texture> forward_cubes[kMaxPointShadows];
    Matrix4 world_to_clip;
    Vector4 light_pos;
    Vector4 light_fwd;
    Vector4 bias;
    bool perspective = false;
    bool flip_winding = false;

    bool ensure_programs(gfx::Device* device) {
        if (dev != device) {
            *this = {};
            dev = device;
#ifdef __vita__
            const gfx::ProgramLayout vlayout = cg_caster_layout();
            vs = compile_gxm_program(dev, gfx::Stage::Vertex, "<legacy-shadow-caster> vertex",
                                     gfx::gxm::kLegacyShadowCasterVertexCg, &vlayout);
            depth_ps = compile_gxm_program(dev, gfx::Stage::Fragment, "<legacy-shadow-depth> fragment",
                                           gfx::gxm::kLegacyShadowDepthFragmentCg, nullptr);
#else
            vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kCaster);
#endif
        }
        if (!vs) return false;
#ifdef __vita__
        if (!depth_ps) return false;
#endif
        return true;
    }

    enum class MapKind { Directional, Spot, Point };
    gfx::Texture* prepare(gfx::Device* device, MapKind kind, int width, int height, int slot = -1) {
        if (!ensure_programs(device)) return nullptr;
        if (slot >= 0 && size_t(slot) >= forward_maps.size()) forward_maps.resize(size_t(slot) + 1);
        auto& map = slot >= 0 ? forward_maps[slot] :
                    kind == MapKind::Point ? point_map : (kind == MapKind::Spot ? spot_map : directional_map);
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
    const Renderer* renderer = nullptr;
    const Queued* queued = nullptr;
    Vector3 center{};
    Vector3 extents{};
    Matrix4 world = Matrix4::identity();
    Matrix4 world_inv = Matrix4::identity();
    float det3 = 1.0f;
    bool inv_ready = false;
    bool has_skinned_stream = false;
    bool skin_failed = false;
    gfx::VertexStream skinned_stream{};
    uint64_t skinned_ring_epoch = 0;
};

// Fast exact upper 3x3 inverse for affine world matrices (bottom row 0,0,0,1),
// plus det3 for winding sign. Falls back to full Matrix4::inverse() if projective.
// Shadow caster shaders only read the upper 3x3 of worldToObject for normal transformation.
inline float compute_det3(const Matrix4& w) { return matrix_det3(w); }

inline Matrix4 affine_normal_inverse(const Matrix4& w, float det3) {
    if (w.m[3] != 0.0f || w.m[7] != 0.0f || w.m[11] != 0.0f || w.m[15] != 1.0f) return w.inverse();
    if (det3 == 0.0f) return Matrix4::identity();
    const float inv = 1.0f / det3;
    Matrix4 o = Matrix4::identity();
    o.m[0]  =  (w.m[5] * w.m[10] - w.m[9] * w.m[6]) * inv;
    o.m[1]  = -(w.m[1] * w.m[10] - w.m[9] * w.m[2]) * inv;
    o.m[2]  =  (w.m[1] * w.m[6]  - w.m[5] * w.m[2]) * inv;
    o.m[4]  = -(w.m[4] * w.m[10] - w.m[8] * w.m[6]) * inv;
    o.m[5]  =  (w.m[0] * w.m[10] - w.m[8] * w.m[2]) * inv;
    o.m[6]  = -(w.m[0] * w.m[6]  - w.m[4] * w.m[2]) * inv;
    o.m[8]  =  (w.m[4] * w.m[9]  - w.m[8] * w.m[5]) * inv;
    o.m[9]  = -(w.m[0] * w.m[9]  - w.m[8] * w.m[1]) * inv;
    o.m[10] =  (w.m[0] * w.m[5]  - w.m[4] * w.m[1]) * inv;
    return o;
}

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

// LightShadowResolution: -1 FromQualitySettings, 0 Low, 1 Medium, 2 High, 3 VeryHigh.
int effective_resolution(const Light& light) {
    const int r = light.shadow_resolution >= 0 ? light.shadow_resolution : assets::settings().cascades.resolution;
    return std::clamp(r, 0, 3);
}

int shadow_max_side(const gfx::Device* dev, const Light* light = nullptr) {
    int limit = dev->max_texture_side();
#ifdef __vita__
    // Cap default Vita shadow atlas dimensions (1024 = 4 MiB DF32 / 2 MiB D16) so 2048/4096
    // quality presets do not exhaust Vita LPDDR. Explicit per-light shadow_custom_resolution or
    // RADICAL_VITA_SHADOW_MAX_SIZE can override this cap up to the device limit.
    static const int vita_cap = [] {
        int cap = 1024;
        if (const char* v = std::getenv("RADICAL_VITA_SHADOW_MAX_SIZE"); v && *v) {
            const int n = std::atoi(v);
            if (n >= 128 && n <= 4096) cap = n;
        }
        return cap;
    }();
    if (!light || light->shadow_custom_resolution <= 0) limit = std::min(limit, vita_cap);
#else
    (void)light;
#endif
    return limit;
}

int next_power_of_two(int value, int lo, int hi) {
    int size = lo;
    while (size < hi && size < value) size *= 2;
    return std::min(size, hi);
}

int single_directional_size(const Light& light, int max_side) {
    const int limit = std::min(4096, max_side);
    if (light.shadow_custom_resolution > 0) return next_power_of_two(light.shadow_custom_resolution, 128, limit);
    if (light.shadow_resolution >= 0) return std::min(limit, 512 << std::clamp(light.shadow_resolution, 0, 3));
    return std::min(limit, kSize);
}

int spot_map_size(const Light& light, int max_side) {
    const int limit = std::min(4096, max_side);
    if (light.shadow_custom_resolution > 0) return next_power_of_two(light.shadow_custom_resolution, 128, limit);
    return std::min(limit, 512 << effective_resolution(light));
}

int point_face_size_for(const Light& light, int max_side) {
    if (light.shadow_custom_resolution > 0)
        return next_power_of_two(light.shadow_custom_resolution, 128, std::min(2048, max_side));
    return 128 << effective_resolution(light);
}

// Unity's directional atlas is a power of two. In the D3D11 editor a High atlas
// steps from 1024 to 2048 between 539 and 540 pixels along the longer axis.
// Two cascades use just the first row. Four use both, ordered left to right.
int cascade_tile_size(const Camera* cam, const Light& light, int max_side) {
    const int limit = std::min(4096, max_side);
    if (light.shadow_custom_resolution > 0) return next_power_of_two(light.shadow_custom_resolution, 128, limit) / 2;
    const Rect rect = camera_pixel_rect(cam);
    const float pixels = std::max(rect.width, rect.height);
    const float desired = pixels * 0.95f * float(1 << effective_resolution(light));
    int width = 32;
    while (width < limit && width * 2 <= desired) width *= 2;
    return width / 2;
}

// Compute receiver volumes in light space and selection tests in world space.
// CloseFit splits the axial range. StableFit splits the usable frustum diagonal
// and encloses each slice in a sphere, independent of the light orientation.
int split_directional(const Camera* cam, const Light& light, const Matrix4& view, float distance, int max_side,
                      LegacyShadow& shadow, Bounds* slices) {
    const auto& quality = assets::settings().cascades;
    const float near_z = cam->near_clip;
    const int count = quality.count;
    if ((count != 2 && count != 4) || !(distance > near_z)) return single_directional_size(light, max_side);
    const auto& s = quality.split4;
    const float ratios[] = {0, count == 2 ? quality.split2 : s.x, count == 2 ? 1.0f : s.y, s.z, 1};
    for (int i = 0; i < count; ++i)
        if (!(ratios[i + 1] > ratios[i])) return single_directional_size(light, max_side);  // malformed profile: keep single-map path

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
    return cascade_tile_size(cam, light, max_side);
}

bool prepare_tile(const Light& light, const Matrix4& view, const std::vector<Caster>& casters,
                  Bounds& receivers, const Bounds* sphere, int size, ShadowTile& tile,
                  float& out_spot_inv_cot, float& out_tile_near_z) {
    out_spot_inv_cot = 0.0f;
    out_tile_near_z = -FLT_MAX;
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
        out_spot_inv_cot = 1.0f / projection.m[0];
        out_tile_near_z = near_z;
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
        out_tile_near_z = near_z;
        // Tighten the tile XY culling box to the actual ortho projection frustum (while keeping receivers' Z hi).
        receivers.lo.x = std::max(receivers.lo.x, cx - half);
        receivers.hi.x = std::min(receivers.hi.x, cx + half);
        receivers.lo.y = std::max(receivers.lo.y, cy - half);
        receivers.hi.y = std::min(receivers.hi.y, cy + half);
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

void draw_caster_fast(Caster& caster, std::vector<std::unique_ptr<gfx::Buffer>>& large_buffers, bool need_normal_inv,
                      LightTarget& target) {
    const Matrix4* inv_ptr = nullptr;
    if (need_normal_inv) {
        if (!caster.inv_ready) {
            caster.world_inv = affine_normal_inverse(caster.world, caster.det3);
            caster.inv_ready = true;
        }
        inv_ptr = &caster.world_inv;
    }
    if (const Renderer* r = caster.renderer) {
        target.casting = r->shadow_casting_mode;
        const gfx::VertexStream* preskinned = nullptr;
        if (r->class_id == ClassID::SkinnedMeshRenderer) {
            visibility_note_skin_shadow(r);
            const auto* skin = static_cast<const SkinnedMeshRenderer*>(r);
            const Mesh* smesh = skin->active_mesh();
            const bool rigid_single = smesh && !skin->bone_ids.empty() && smesh->is_rigid_single_bone();
            if (!rigid_single && !caster.skin_failed) {
                const uint64_t ring_ep = g_ring[0].epoch;
                if (!caster.has_skinned_stream || (caster.skinned_ring_epoch != 0 && caster.skinned_ring_epoch != ring_ep)) {
                    std::unique_ptr<gfx::Buffer> lb;
                    if (skin_mesh_renderer_once(skin, caster.world, caster.skinned_stream, lb)) {
                        caster.has_skinned_stream = true;
                        if (lb) {
                            caster.skinned_ring_epoch = 0;  // dedicated buffer: immune to transient ring roll
                            large_buffers.push_back(std::move(lb));
                        } else {
                            caster.skinned_ring_epoch = g_ring[0].epoch;
                        }
                    } else {
                        caster.skin_failed = true;
                    }
                }
                if (caster.has_skinned_stream) preskinned = &caster.skinned_stream;
            }
        }
        draw_mesh_renderer_shadow(r, caster.world, inv_ptr, &caster.det3, r->shadow_casting_mode, preskinned);
    } else {
        const Queued& q = *caster.queued;
        target.casting = q.cast_shadows;
        if (!q.has_props) {
            submit_mesh_shadow_draw(q.mesh, q.submesh, caster.world, inv_ptr, &caster.det3, q.material, nullptr,
                                    q.cast_shadows, nullptr);
        } else {
            submit_mesh_shadow_draw(q.mesh, q.submesh, caster.world, inv_ptr, &caster.det3, q.material, &q.props,
                                    q.cast_shadows, nullptr);
        }
    }
}

void render_map(Camera* cam, const std::vector<Item>& items, gfx::Device* dev, float distance,
                Light::Type type, LegacyShadow& shadow, int slot = -1,
                const Light* light = nullptr, Matrix4 view = {}) {
    if (!light) light = prepass_shadow_light(cam->culling_mask, type, view);
    if (!light) return;

    const Transform* camera = cam->game_object ? cam->game_object->transform() : nullptr;
    const Vector3 eye = view.point(camera ? camera->position() : Vector3{});
    Bounds receivers;
    static std::vector<Caster> casters;
    static std::vector<ShadowMesh> meshes;
    casters.clear();
    meshes.clear();
    collect_shadow_meshes(cam, light->culling_mask, light->rendering_layer_mask, meshes);
    casters.reserve(meshes.size() + items.size());
    for (const ShadowMesh& m : meshes) {
        Vector3 c, e;
        if (m.has_local_bounds && m.has_world) {
            transform_aabb(view * m.world, m.local_center, m.local_extents, c, e);
        } else {
            transform_aabb(view, m.center, m.extents, c, e);
        }
        const Renderer* r = m.renderer;
        if (m.visible && r->receive_shadows && r->shadow_casting_mode != 3) receivers.include(c, e, eye, distance);
        if (r->shadow_casting_mode) {
            Caster cas;
            cas.renderer = r;
            cas.center = c;
            cas.extents = e;
            cas.world = m.has_world ? m.world : Matrix4::identity();
            cas.det3 = m.has_world ? compute_det3(cas.world) : 1.0f;
            casters.push_back(cas);
        }
    }
    for (const Item& item : items) {
        const Queued& q = *item.q;
        if (q.quad_data || !(light->rendering_layer_mask & 1) ||
            (q.material->queue() > 2500 && !(q.cast_shadows && material_has_dithered_shadow_caster(q.material))) ||
            !(light->culling_mask & cam->culling_mask & (1u << (q.layer & 31)))) continue;
        Vector3 c, e;
        transform_aabb(view * q.matrix, q.mesh->center, q.mesh->extents, c, e);
        if (q.receive_shadows && q.cast_shadows != 3) receivers.include(c, e, eye, distance);
        if (q.cast_shadows) {
            Caster cas;
            cas.queued = &q;
            cas.center = c;
            cas.extents = e;
            cas.world = q.matrix;
            cas.det3 = compute_det3(q.matrix);
            casters.push_back(cas);
        }
    }
    if (receivers.lo.x > receivers.hi.x) return;
    const bool spot = type == Light::Spot;
    Bounds slices[4], ranges[4];
    float spot_inv_cot[4] = {};
    float tile_near_z[4] = {};
    int max_side = shadow_max_side(dev, light);
    if (slot >= 0 && light->shadow_custom_resolution <= 0) {
        const Rect r = camera_pixel_rect(cam);
        max_side = next_power_of_two(int(std::max(r.width, r.height)), 128, max_side);
    }
    const int size = spot ? spot_map_size(*light, max_side)
                          : split_directional(cam, *light, view, distance, max_side, shadow, slices);
    bool any = false;
    for (int i = 0; i < shadow.count; ++i) {
        ranges[i] = receivers;
        if (shadow.count > 1 && !ranges[i].intersect(slices[i])) continue;
        any |= prepare_tile(*light, view, casters, ranges[i], shadow.stable ? &slices[i] : nullptr, size,
                            shadow.tiles[i], spot_inv_cot[i], tile_near_z[i]);
    }
    if (!any) return;
    shadow.map = resources.prepare(dev, spot ? Resources::MapKind::Spot : Resources::MapKind::Directional,
                                   size * (shadow.count > 1 ? 2 : 1), size * (shadow.count == 4 ? 2 : 1), slot);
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
    resources.perspective = spot;
    resources.flip_winding = false;
    std::vector<std::unique_ptr<gfx::Buffer>> large_buffers;
    for (int i = 0; i < shadow.count; ++i) {
        if (!shadow.tiles[i].bias.z) continue;
        resources.world_to_clip = shadow.tiles[i].world_to_clip;
        resources.bias = shadow.tiles[i].bias;
        const bool need_normal_inv = resources.bias.y != 0.0f;
        const float inv_cot = spot_inv_cot[i];
        const float nz = tile_near_z[i];
        dev->set_viewport({(i & 1) * size, (i >> 1) * size, size, size});
        for (Caster& caster : casters) {
            if (!ranges[i].overlaps(caster)) continue;
            if (caster.center.z + caster.extents.z < nz) continue;
            if (spot) {
                const float z_hi = std::min(ranges[i].hi.z, caster.center.z + caster.extents.z);
                const float lim = z_hi * inv_cot;
                if (caster.center.x - caster.extents.x > lim || caster.center.x + caster.extents.x < -lim ||
                    caster.center.y - caster.extents.y > lim || caster.center.y + caster.extents.y < -lim)
                    continue;
            }
            draw_caster_fast(caster, large_buffers, need_normal_inv, target);
        }
    }
}

struct CubeFace {
    Vector3 right, up, forward;
};

// Six proper-rotation (det = +1) world-aligned cube face bases matching pointShadowCoverage.
constexpr CubeFace kCubeFaces[6] = {
    {{0, 0, -1}, {0, 1, 0}, {1, 0, 0}},   // 0: +X
    {{0, 0, 1}, {0, 1, 0}, {-1, 0, 0}},   // 1: -X
    {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}},   // 2: +Y
    {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}},   // 3: -Y
    {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}},    // 4: +Z
    {{-1, 0, 0}, {0, 1, 0}, {0, 0, -1}},  // 5: -Z
};

Matrix4 point_face_view(const CubeFace& cf, const Vector3& pos) {
    Matrix4 m{};
    m.at(0, 0) = cf.right.x;
    m.at(0, 1) = cf.right.y;
    m.at(0, 2) = cf.right.z;
    m.at(0, 3) = -(cf.right.x * pos.x + cf.right.y * pos.y + cf.right.z * pos.z);
    m.at(1, 0) = cf.up.x;
    m.at(1, 1) = cf.up.y;
    m.at(1, 2) = cf.up.z;
    m.at(1, 3) = -(cf.up.x * pos.x + cf.up.y * pos.y + cf.up.z * pos.z);
    m.at(2, 0) = cf.forward.x;
    m.at(2, 1) = cf.forward.y;
    m.at(2, 2) = cf.forward.z;
    m.at(2, 3) = -(cf.forward.x * pos.x + cf.forward.y * pos.y + cf.forward.z * pos.z);
    m.at(3, 3) = 1.0f;
    return m;
}

void to_cube_face_aabb(int face, const Vector3& d, const Vector3& e, Vector3& fc, Vector3& fe) {
    switch (face) {
        case 0: fc = {-d.z, d.y, d.x}; fe = {e.z, e.y, e.x}; break;   // +X
        case 1: fc = {d.z, d.y, -d.x}; fe = {e.z, e.y, e.x}; break;   // -X
        case 2: fc = {d.x, -d.z, d.y}; fe = {e.x, e.z, e.y}; break;   // +Y
        case 3: fc = {d.x, d.z, -d.y}; fe = {e.x, e.z, e.y}; break;   // -Y
        case 4: fc = {d.x, d.y, d.z}; fe = {e.x, e.y, e.z}; break;    // +Z
        default: fc = {-d.x, d.y, -d.z}; fe = {e.x, e.y, e.z}; break; // -Z
    }
}

void render_point_maps(Camera* cam, const std::vector<Item>& items, gfx::Device* dev, float distance,
                       LegacyPointShadows& shadows, bool cubes = false) {
    std::vector<PointShadowCandidate> candidates;
    prepass_point_shadow_lights(cam->culling_mask, candidates);
    if (candidates.empty()) return;

    const Transform* camera = cam->game_object ? cam->game_object->transform() : nullptr;
    const Vector3 eye = camera ? camera->position() : Vector3{};

    candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const PointShadowCandidate& c) {
        const float near_z = std::max(0.001f, c.light->shadow_near_plane);
        if (!(c.range > near_z)) return true;
        const float dx = c.pos.x - eye.x, dy = c.pos.y - eye.y, dz = c.pos.z - eye.z;
        const float reach = distance + c.range;
        return dx * dx + dy * dy + dz * dz > reach * reach;
    }), candidates.end());
    if (candidates.empty()) return;

    auto priority = [&](const PointShadowCandidate& c) {
        const float dx = c.pos.x - eye.x, dy = c.pos.y - eye.y, dz = c.pos.z - eye.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        return c.luminance / (1.0f + d2 / (c.range * c.range));
    };
    std::stable_sort(candidates.begin(), candidates.end(), [&](const PointShadowCandidate& a,
                                                               const PointShadowCandidate& b) {
        return priority(a) > priority(b);
    });

    uint32_t union_mask = 0, union_rendering = 0;
    for (const PointShadowCandidate& c : candidates) {
        union_mask |= c.light->culling_mask;
        union_rendering |= c.light->rendering_layer_mask;
    }
    static std::vector<ShadowMesh> meshes;
    meshes.clear();
    collect_shadow_meshes(cam, union_mask, union_rendering, meshes);

    struct QueuedWorld {
        const Queued* q;
        Vector3 center, extents;
        uint32_t layer_bit;
    };
    std::vector<QueuedWorld> queued_items;
    for (const Item& item : items) {
        const Queued& q = *item.q;
        if (q.quad_data || (q.material->queue() > 2500 &&
                            !(q.cast_shadows && material_has_dithered_shadow_caster(q.material)))) continue;
        const uint32_t layer_bit = 1u << (uint32_t(q.layer) & 31u);
        if (!(cam->culling_mask & union_mask & layer_bit)) continue;
        Vector3 c, e;
        transform_aabb(q.matrix, q.mesh->center, q.mesh->extents, c, e);
        queued_items.push_back({&q, c, e, layer_bit});
    }

    struct FacePlan {
        bool active = false;
        float max_z = 0;
    };
    struct LightPlan {
        const Light* light = nullptr;
        Vector3 pos{};
        float near_z = 0, far_z = 0;
        FacePlan faces[6]{};
        std::vector<Caster> casters;
    };
    std::vector<LightPlan> plans;
    plans.reserve(std::min<size_t>(candidates.size(), kMaxPointShadows));

    for (const PointShadowCandidate& cand : candidates) {
        if (int(plans.size()) >= kMaxPointShadows) break;
        LightPlan plan;
        plan.light = cand.light;
        plan.pos = cand.pos;
        plan.near_z = std::max(0.001f, cand.light->shadow_near_plane);
        plan.far_z = cand.range;
        const Light* light = cand.light;
        const Vector3 pos = cand.pos;
        const float near_z = plan.near_z, far_z = plan.far_z;

        auto overlaps_sphere = [&](const Vector3& c, const Vector3& e) {
            const float dx = std::max(0.0f, std::abs(pos.x - c.x) - e.x);
            const float dy = std::max(0.0f, std::abs(pos.y - c.y) - e.y);
            const float dz = std::max(0.0f, std::abs(pos.z - c.z) - e.z);
            return dx * dx + dy * dy + dz * dz <= far_z * far_z;
        };
        auto include_receiver = [&](const Vector3& c, const Vector3& e) {
            const Vector3 lo{
                std::max({c.x - e.x, eye.x - distance, pos.x - far_z}),
                std::max({c.y - e.y, eye.y - distance, pos.y - far_z}),
                std::max({c.z - e.z, eye.z - distance, pos.z - far_z}),
            };
            const Vector3 hi{
                std::min({c.x + e.x, eye.x + distance, pos.x + far_z}),
                std::min({c.y + e.y, eye.y + distance, pos.y + far_z}),
                std::min({c.z + e.z, eye.z + distance, pos.z + far_z}),
            };
            if (lo.x > hi.x || lo.y > hi.y || lo.z > hi.z) return;
            const Vector3 rc{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
            const Vector3 re{(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
            if (!overlaps_sphere(rc, re)) return;
            const Vector3 d{rc.x - pos.x, rc.y - pos.y, rc.z - pos.z};
            for (int f = 0; f < 6; ++f) {
                Vector3 fc, fe;
                to_cube_face_aabb(f, d, re, fc, fe);
                if (fc.z + fe.z < near_z || fc.z - fe.z > far_z) continue;
                const float z_hi = std::min(far_z, fc.z + fe.z);
                if (fc.x - fe.x > z_hi || fc.x + fe.x < -z_hi ||
                    fc.y - fe.y > z_hi || fc.y + fe.y < -z_hi) continue;
                plan.faces[f].active = true;
                plan.faces[f].max_z = std::max(plan.faces[f].max_z, z_hi);
            }
        };

        for (const ShadowMesh& m : meshes) {
            const Renderer* r = m.renderer;
            if (!(r->rendering_layer_mask & light->rendering_layer_mask)) continue;
            const int layer = r->game_object ? r->game_object->layer : 0;
            if (!(light->culling_mask & (1u << (uint32_t(layer) & 31u)))) continue;
            if (m.visible && r->receive_shadows && r->shadow_casting_mode != 3)
                include_receiver(m.center, m.extents);
            if (r->shadow_casting_mode && overlaps_sphere(m.center, m.extents)) {
                Caster cas;
                cas.renderer = r;
                cas.center = m.center;
                cas.extents = m.extents;
                cas.world = m.has_world ? m.world : Matrix4::identity();
                cas.det3 = m.has_world ? compute_det3(cas.world) : 1.0f;
                plan.casters.push_back(cas);
            }
        }
        if (light->rendering_layer_mask & 1) {
            for (const QueuedWorld& qw : queued_items) {
                if (!(light->culling_mask & qw.layer_bit)) continue;
                const Queued& q = *qw.q;
                if (q.receive_shadows && q.cast_shadows != 3)
                    include_receiver(qw.center, qw.extents);
                if (q.cast_shadows && overlaps_sphere(qw.center, qw.extents)) {
                    Caster cas;
                    cas.queued = &q;
                    cas.center = qw.center;
                    cas.extents = qw.extents;
                    cas.world = q.matrix;
                    cas.det3 = compute_det3(q.matrix);
                    plan.casters.push_back(cas);
                }
            }
        }
        bool any_face = false;
        for (const FacePlan& fp : plan.faces) any_face |= fp.active;
        if (any_face && !plan.casters.empty()) plans.push_back(std::move(plan));
    }
    if (plans.empty()) return;

    const int count = int(plans.size());
    bool any_custom = false;
    for (const LightPlan& plan : plans)
        if (plan.light->shadow_custom_resolution > 0) any_custom = true;
    const int max_side = any_custom ? dev->max_texture_side() : shadow_max_side(dev);
    int face_size = 128;
    for (const LightPlan& plan : plans)
        face_size = std::max(face_size, point_face_size_for(*plan.light, shadow_max_side(dev, plan.light)));
    while (face_size > 64 && (6 * face_size > max_side || count * face_size > max_side)) face_size /= 2;
    gfx::Texture* map = nullptr;
    if (cubes) {
        if (!resources.ensure_programs(dev)) return;
        if (!any_custom) {
            const Rect r = camera_pixel_rect(cam);
            face_size = next_power_of_two(int(std::max(r.width, r.height) / 4), 128, face_size);
        }
    } else {
        map = resources.prepare(dev, Resources::MapKind::Point, 6 * face_size, count * face_size);
        if (!map) return;
    }

    shadows.map = map;
    shadows.count = count;
    shadows.face_size = face_size;
    shadows.distance = distance;

    RestoreTarget restore{dev};
    const float empty[4] = {};
    if (!cubes) {
        dev->set_render_target(nullptr, map);
        dev->clear(false, empty, true, 0, false, 0);
    }
    LightTarget target;
    ScopedLightTarget scope(&target);
    resources.perspective = true;
    // D3D depth cubemaps flip clip-space Y relative to the 2D shadow atlas (proj(1,1) = +1 vs -1),
    // reversing screen-space triangle winding for single-sided casters.
    resources.flip_winding = cubes;
    struct ResetWinding {
        ~ResetWinding() { resources.flip_winding = false; }
    } reset_winding;
    const float texel = 2.0f / float(face_size);

    std::vector<std::unique_ptr<gfx::Buffer>> large_buffers;
    for (int slot = 0; slot < count; ++slot) {
        LightPlan& plan = plans[slot];
        const Light& light = *plan.light;
        const float inv_span = 1.0f / (plan.far_z - plan.near_z);
        const float proj_a = plan.near_z * plan.far_z * inv_span;  // n*f / (f - n)
        const float proj_b = -plan.near_z * inv_span;              // -n / (f - n)
        const float soft = light.shadows == 2 ? 1.0f : 0.0f;
        const float bias = std::max(light.shadow_bias, 0.0f);
        if (cubes) {
            auto& cube = resources.forward_cubes[slot];
            if (!cube || cube->desc.width != face_size) cube = dev->create_depth_cube(face_size);
            if (!cube) continue;
        }
        shadows.lights[slot] = plan.light;
        shadows.params[slot] = {proj_a, proj_b, bias, soft};
        resources.light_pos = {plan.pos.x, plan.pos.y, plan.pos.z, 1.0f};
        // Unity's SHADOWS_CUBE_IN_DEPTH_TEX skips caster depth bias and applies it when sampling.
        resources.bias = {0.0f, std::max(light.shadow_normal_bias, 0.0f) * texel, float(face_size), soft};
        const bool need_normal_inv = resources.bias.y != 0.0f;
        // D3D cube faces use the opposite Y orientation from the prepass atlas.
        Matrix4 proj{};
        proj.at(0, 0) = 1.0f;
        proj.at(1, 1) = cubes ? 1.0f : -1.0f;
        proj.at(2, 2) = proj_b;
        proj.at(2, 3) = proj_a;
        proj.at(3, 2) = 1.0f;
        const float bias_pad = std::max(light.shadow_bias, 0.0f) + 0.1f;

        for (int face = 0; face < 6; ++face) {
            if (cubes) {
                dev->set_depth_face(resources.forward_cubes[slot].get(), face);
                dev->clear(false, empty, true, 0, false, 0);
            }
            if (!plan.faces[face].active) continue;
            const float face_limit = std::min(plan.far_z, plan.faces[face].max_z + bias_pad);
            const CubeFace& cf = kCubeFaces[face];
            resources.light_fwd = {cf.forward.x, cf.forward.y, cf.forward.z, 0.0f};
            resources.world_to_clip = proj * point_face_view(cf, plan.pos);
            dev->set_viewport({cubes ? 0 : face * face_size, cubes ? 0 : slot * face_size, face_size, face_size});
            for (Caster& caster : plan.casters) {
                const Vector3 rel{caster.center.x - plan.pos.x, caster.center.y - plan.pos.y,
                                  caster.center.z - plan.pos.z};
                Vector3 fc, fe;
                to_cube_face_aabb(face, rel, caster.extents, fc, fe);
                if (fc.z + fe.z < plan.near_z || fc.z - fe.z > face_limit) continue;
                const float z_hi = std::min(face_limit, fc.z + fe.z);
                if (fc.x - fe.x > z_hi || fc.x + fe.x < -z_hi ||
                    fc.y - fe.y > z_hi || fc.y + fe.y < -z_hi) continue;
                draw_caster_fast(caster, large_buffers, need_normal_inv, target);
            }
        }
    }
}

}  // namespace

#ifndef __vita__
void render_forward_shadows(Camera* cam, const std::vector<Item>& items) {
    static const bool spots = env_switch("RADICAL_FORWARD_SPOT_SHADOWS", true);
    static const bool points = env_switch("RADICAL_FORWARD_POINT_SHADOWS", true);
    const float distance = std::min(assets::settings().shadow_distance, cam->far_clip);
    if (!(distance > 0) || !device()) return;
    static std::vector<ForwardShadowLight> lights;
    forward_shadow_lights(cam->culling_mask, lights);
    if (lights.empty()) return;
    LegacyPointShadows cubes{};
    if (points && std::any_of(lights.begin(), lights.end(), [](const auto& l) { return l.light->type == Light::Point; }))
        render_point_maps(cam, items, device(), distance, cubes, true);

    // Map the spot's clip coordinates to UVs, keeping reversed Z and homogeneous W.
    Matrix4 clip_to_uv = Matrix4::scale(0.5f, -0.5f, 1.0f);
    clip_to_uv.m[12] = clip_to_uv.m[13] = 0.5f;
    int slot = 0;
    for (const auto& source : lights) {
        auto& b = *source.block;
        if (source.light->type == Light::Point) {
            int i = 0;
            while (i < cubes.count && cubes.lights[i] != source.light) ++i;
            if (i == cubes.count) continue;
            b.shadow_depth = resources.forward_cubes[i].get();
            b.spot_shadow_mask = source.light->rendering_layer_mask;
            // The shader applies reversed Z after computing the projected receiver depth.
            const Vector4& p = cubes.params[i];
            b.light_projection[0] = p.y - 1.0f;
            b.light_projection[1] = -p.x;
            b.light_projection[2] = p.z;
            b.light_projection[3] = 1.0f;
        } else {
            if (!spots) continue;
            LegacyShadow shadow;
            render_map(cam, items, device(), distance, Light::Spot, shadow, slot, source.light, source.view);
            if (!shadow.map) continue;
            b.shadow_depth = shadow.map;
            b.spot_shadow_mask = source.light->rendering_layer_mask;
            b.world_to_shadow = clip_to_uv * shadow.tiles[0].world_to_clip;
            ++slot;
        }
        b.shadow_data[0] = 1.0f - std::clamp(source.light->shadow_strength, 0.0f, 1.0f);
        b.shadow_data[2] = 10.0f / distance;
        b.shadow_data[3] = -9.0f;
    }
    if (slot) RLOG_ONCE("render", "forward spot shadows: %d maps on first receiving camera", slot);
    if (cubes.count) RLOG_ONCE("render", "forward point shadows: %d cubes on first receiving camera", cubes.count);
}
#endif

void render_legacy_shadow(Camera* cam, const std::vector<Item>& items) {
    static profile::Counter* const c_shadow = profile::counter("render: legacy_shadow");
    profile::Scope sc_shadow(c_shadow);
    g_legacy_shadow = {};
    g_legacy_spot_shadow = {};
    g_legacy_point_shadows = {};
    if (cam->rendering_path != Camera::DeferredLighting || cam->orthographic) return;
    const float distance = std::min(assets::settings().shadow_distance, cam->far_clip);
    if (!(distance > 0)) return;
    gfx::Device* dev = device();
    if (!dev || !(g_target_rt ? g_target_rt->depth.get() : dev->backbuffer_depth())) return;
    render_map(cam, items, dev, distance, Light::Directional, g_legacy_shadow);
    render_map(cam, items, dev, distance, Light::Spot, g_legacy_spot_shadow);
    render_point_maps(cam, items, dev, distance, g_legacy_point_shadows);
}

void submit_shadow_caster(const Matrix4& world, gfx::DrawCall geometry, int mode, const ShadowCutout& cutout,
                          const Matrix4* world_inv, const float* precomputed_det3) {
    bool has_normal = false;
    for (int i = 0; i < geometry.attrib_count; ++i) {
        if (geometry.attribs[i].semantic == gfx::Semantic::Normal) {
            has_normal = true;
            break;
        }
    }
    const float normal_bias = has_normal ? resources.bias.y : 0.0f;
    const float det3 = precomputed_det3 ? *precomputed_det3 : compute_det3(world);
    const bool mvp_only = normal_bias == 0.0f;
    const CasterConstants cb{
        mvp_only ? Matrix4::identity() : world,
        mvp_only ? Matrix4::identity() : (world_inv ? *world_inv : affine_normal_inverse(world, det3)),
        mvp_only ? resources.world_to_clip.mul_affine(world) : resources.world_to_clip,
        resources.light_pos,
        resources.light_fwd,
        {resources.bias.x, resources.perspective ? 0.0f : 1.0f, normal_bias, mvp_only ? 1.0f : 0.0f},
        {cutout.st[0], cutout.st[1], cutout.st[2], cutout.st[3]},
    };
    resources.dev->set_constants(gfx::Stage::Vertex, 0, &cb, sizeof cb);
    geometry.vs = resources.vs.get();
    geometry.ps = resources.depth_ps.get();
    geometry.state.blend.write_mask = 0;
    bool bound_cutout = false;
    if (cutout.texture && !resources.tried_cutout) {
        resources.tried_cutout = true;
#ifdef __vita__
        const gfx::ProgramLayout vlayout = cg_caster_layout();
        const gfx::ProgramLayout flayout = cg_cutout_fragment_layout();
        resources.cutout_vs = compile_gxm_program(resources.dev, gfx::Stage::Vertex, "<legacy-shadow-cutout> vertex",
                                                  gfx::gxm::kLegacyShadowCutoutVertexCg, &vlayout);
        resources.cutout_ps = compile_gxm_program(resources.dev, gfx::Stage::Fragment, "<legacy-shadow-cutout> fragment",
                                                  gfx::gxm::kLegacyShadowCutoutFragmentCg, &flayout);
#else
        resources.cutout_vs = gfx::compile_hlsl(resources.dev, gfx::Stage::Vertex, kCutoutVertex);
        resources.cutout_ps = gfx::compile_hlsl(resources.dev, gfx::Stage::Fragment, kCutoutFragment);
#endif
    }
    if (cutout.dither && (!resources.cutout_vs || !resources.cutout_ps)) return;
    if (cutout.texture && resources.cutout_vs && resources.cutout_ps) {
        geometry.vs = resources.cutout_vs.get();
        geometry.ps = resources.cutout_ps.get();
        const float params[4] = {cutout.alpha, cutout.cutoff, cutout.dither ? 1.0f : 0.0f, cutout.reflectivity};
        resources.dev->set_constants(gfx::Stage::Fragment, 0, params, sizeof params);
        resources.dev->set_texture(gfx::Stage::Fragment, 0, cutout.texture);
        resources.dev->set_sampler(gfx::Stage::Fragment, 0, cutout.sampler);
        bound_cutout = true;
    }
    geometry.state.ztest = 7;  // GreaterEqual, clear depth 0
    geometry.state.zwrite = true;
    geometry.state.front_ccw = (det3 >= 0.0f) ^ resources.flip_winding;
    geometry.state.cull = mode == 2 ? 0 : 2;  // TwoSided
    geometry.state.offset_factor = resources.bias.w > 0 ? -1.5f : -1.0f;
    resources.dev->draw(geometry);
    if (bound_cutout) resources.dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
}

static uint64_t g_camera_depth_draws = 0;

void submit_depth_only_draw(const Matrix4& world, gfx::DrawCall geometry, uint8_t cull, const ShadowCutout& cutout,
                            const float* precomputed_det3) {
    const float det3 = precomputed_det3 ? *precomputed_det3 : compute_det3(world);
    const CasterConstants cb{
        Matrix4::identity(),
        Matrix4::identity(),
        resources.world_to_clip.mul_affine(world),
        {0.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 1.0f},
        {cutout.st[0], cutout.st[1], cutout.st[2], cutout.st[3]},
    };
    resources.dev->set_constants(gfx::Stage::Vertex, 0, &cb, sizeof cb);
    geometry.vs = resources.vs.get();
    geometry.ps = resources.depth_ps.get();
    geometry.state.blend.write_mask = 0;
    bool bound_cutout = false;
    if (cutout.texture && !resources.tried_cutout) {
        resources.tried_cutout = true;
#ifdef __vita__
        const gfx::ProgramLayout vlayout = cg_caster_layout();
        const gfx::ProgramLayout flayout = cg_cutout_fragment_layout();
        resources.cutout_vs = compile_gxm_program(resources.dev, gfx::Stage::Vertex, "<legacy-shadow-cutout> vertex",
                                                  gfx::gxm::kLegacyShadowCutoutVertexCg, &vlayout);
        resources.cutout_ps = compile_gxm_program(resources.dev, gfx::Stage::Fragment, "<legacy-shadow-cutout> fragment",
                                                  gfx::gxm::kLegacyShadowCutoutFragmentCg, &flayout);
#else
        resources.cutout_vs = gfx::compile_hlsl(resources.dev, gfx::Stage::Vertex, kCutoutVertex);
        resources.cutout_ps = gfx::compile_hlsl(resources.dev, gfx::Stage::Fragment, kCutoutFragment);
#endif
    }
    if (cutout.dither && (!resources.cutout_vs || !resources.cutout_ps)) return;
    if (cutout.texture && resources.cutout_vs && resources.cutout_ps) {
        geometry.vs = resources.cutout_vs.get();
        geometry.ps = resources.cutout_ps.get();
        const float params[4] = {cutout.alpha, cutout.cutoff, cutout.dither ? 1.0f : 0.0f, cutout.reflectivity};
        resources.dev->set_constants(gfx::Stage::Fragment, 0, params, sizeof params);
        resources.dev->set_texture(gfx::Stage::Fragment, 0, cutout.texture);
        resources.dev->set_sampler(gfx::Stage::Fragment, 0, cutout.sampler);
        bound_cutout = true;
    }
    geometry.state.ztest = 7;  // GreaterEqual, clear depth 0
    geometry.state.zwrite = true;
    geometry.state.front_ccw = det3 >= 0.0f;
    geometry.state.cull = cull;
    geometry.state.offset_factor = 0.0f;
    geometry.state.offset_units = 0.0f;
    resources.dev->draw(geometry);
    ++g_camera_depth_draws;
    if (bound_cutout) resources.dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
}

bool render_camera_depth(Camera* cam, const std::vector<Item>& items, gfx::Texture* depth_target) {
    static profile::Counter* const c_cam_depth = profile::counter("render: camera_depth");
    profile::Scope sc_depth(c_cam_depth);
    gfx::Device* dev = device();
    if (!dev || !cam || !depth_target || !resources.ensure_programs(dev)) return false;

    const Matrix4 view = camera_world_to_camera(cam);
    const Matrix4 proj_gl = camera_projection(cam);
    resources.world_to_clip = gpu_projection(proj_gl, true) * view;

    RestoreTarget restore{dev};
    dev->set_render_target(nullptr, depth_target);
    dev->set_viewport({0, 0, depth_target->desc.width, depth_target->desc.height});
    const float empty[4] = {};
    dev->clear(false, empty, true, 0.0f, false, 0);

    const uint64_t draws_before = g_camera_depth_draws;
    const uint32_t mask = cam->culling_mask;
    if (mask != 0) {
        if (g_cull_visible_list && g_cull_visible_cam == cam) {
            // Draw the same frozen rigid worlds as color even after OnPreRender.
            // Only a clean cache may be extended by skinning during depth submission.
            auto* skin_cache = clean_visible_tcache(cam);
            for (const Drawable& d : *g_cull_visible_list) {
                if (!d.primary_mesh()) continue;
                const auto* r = static_cast<const Renderer*>(d.obj);
                if (!r || r->is_destroyed() || r->destroying || !r->enabled || r->force_rendering_off ||
                    r->shadow_casting_mode == 3 || !r->game_object || r->game_object->is_destroyed() ||
                    r->game_object->destroying || !r->game_object->active_in_hierarchy())
                    continue;
                if (r->material_count() == 1 && d.transparent) continue;
                const Matrix4 world = g_cull_visible_tcache
                                          ? g_cull_visible_tcache->mesh_world_at(d.world_idx)
                                          : (r->render_transform() ? transform_local_to_world(r->render_transform())
                                                                   : Matrix4::identity());
                draw_mesh_renderer_depth(r, world, skin_cache, d.world_idx);
            }
        } else {
            static std::vector<CameraDepthMesh> meshes;
            meshes.clear();
            collect_camera_depth_meshes(cam, meshes);
            for (const CameraDepthMesh& m : meshes) {
                draw_mesh_renderer_depth(m.renderer, m.world);
            }
        }
    }

    for (const Item& item : items) {
        if (!item.q) continue;
        const Queued& q = *item.q;
        if (q.quad_data || q.cast_shadows == 3 || !material_has_opaque_shadow_caster(q.material)) continue;
        submit_camera_depth_draw(q.mesh, q.submesh, q.matrix, nullptr, q.material, q.has_props ? &q.props : nullptr,
                                 nullptr);
    }
    return g_camera_depth_draws != draws_before;
}

}  // namespace radical::render::detail
