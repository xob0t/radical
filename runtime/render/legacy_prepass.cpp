// The built-in legacy deferred path accumulates irradiance in RGB and monochrome specular in A.
// Adjacent meshes with the same receivers and encoding can share a single screen-space resolve.
#ifndef __vita__
#include "render/renderer_internal.h"
#include "render/lighting.h"
#include "assets/settings.h"

#include <algorithm>
#include <cstring>
#include "gfx/d3d11/hlsl.h"

namespace radical::render::detail {
namespace {

constexpr char kVertex[] = R"(
float4 main(float2 p : POSITION) : SV_Position { return float4(p, 0, 1); }
)";

constexpr char kFragment[] = R"(
Texture2D<float4> normals : register(t0);
Texture2D<float> depths : register(t1);
Texture2D<float> shadowMap : register(t2);
Texture2D<float> spotMap : register(t3);
Texture2D<float> pointMap : register(t4);
struct Light { float4 source, color, cone; };
struct Tile { float4x4 worldToClip; float4 bias, split; };
cbuffer Lighting : register(b0) {
    float4x4 clipToWorld;
    Tile cascade[4];
    Tile spot;
    float4 pointShadow[8];
    float4 cascadeFade;
    int tiles, stable, pointSize, padding;
    float4 eye;
    float4 viewport;
    float4 luminance;
    int count, hdr, flip, haveDepth;
    Light lights[32];
};
// Reversed Z: a larger stored depth is closer to the light. Filter the comparison
// results, since averaging blocker depths would invent surfaces between casters.
float blocked(Texture2D<float> map, int2 texel, float z) {
    return map.Load(int3(texel, 0)) > z ? 1.0 : 0.0;
}
float shadowCoverage(Texture2D<float> map, float4 clip, float4 bias, int tile) {
    if (clip.w <= 0 || clip.z < 0 || clip.z > clip.w) return 0;
    float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
    if (any(uv < 0) || any(uv >= 1)) return 0;
    float z = clip.z / clip.w;
    float2 texel = uv * bias.z;
    if (tile >= 0) {
        // Each quadrant is a separate map, including the four taps at a soft edge.
        texel = clamp(texel, 0.5, bias.z - 0.5) + int2(tile & 1, tile >> 1) * bias.z;
    }
    [branch] if (bias.w == 0) return blocked(map, int2(texel), z);
    texel -= 0.5;
    int2 p = int2(floor(texel));
    float2 f = frac(texel);
    return lerp(lerp(blocked(map, p, z), blocked(map, p + int2(1, 0), z), f.x),
                lerp(blocked(map, p + int2(0, 1), z), blocked(map, p + int2(1, 1), z), f.x), f.y);
}
float pointShadowCoverage(Texture2D<float> map, float3 world, float3 lightPos, float4 params, int slot) {
    float3 d = world - lightPos;
    float3 ad = abs(d);
    int face;
    float3 local;
    if (ad.x >= ad.y && ad.x >= ad.z) {
        if (d.x >= 0) { face = 0; local = float3(-d.z, d.y,  d.x); }
        else          { face = 1; local = float3( d.z, d.y, -d.x); }
    } else if (ad.y >= ad.z) {
        if (d.y >= 0) { face = 2; local = float3( d.x, -d.z,  d.y); }
        else          { face = 3; local = float3( d.x,  d.z, -d.y); }
    } else {
        if (d.z >= 0) { face = 4; local = float3( d.x, d.y,  d.z); }
        else          { face = 5; local = float3(-d.x, d.y, -d.z); }
    }
    if (local.z <= 0) return 0;
    // Match Unity's SHADOWS_CUBE_IN_DEPTH_TEX sampling bias (UnityShadowLibrary.cginc).
    float biased = max(1e-5, local.z - params.z) * 0.97;
    float z = params.x / biased + params.y;
    if (z < 0 || z > 1) return 0;
    float2 uv = local.xy / local.z * 0.5 + 0.5;
    int size = pointSize;
    float fsize = float(size);
    int2 origin = int2(face, slot) * size;
    [branch] if (params.w == 0) {
        int2 t = clamp(int2(uv * fsize), 0, size - 1);
        return blocked(map, origin + t, z);
    }
    float2 texel = clamp(uv * fsize, 0.5, fsize - 0.5) - 0.5;
    int2 p = int2(floor(texel));
    float2 f = frac(texel);
    int2 p0 = origin + p;
    int2 p1 = origin + min(p + 1, size - 1);
    return lerp(lerp(blocked(map, p0, z), blocked(map, int2(p1.x, p0.y), z), f.x),
                lerp(blocked(map, int2(p0.x, p1.y), z), blocked(map, p1, z), f.x), f.y);
}
float4 main(float4 p : SV_Position) : SV_Target {
    // ComputeScreenPos in the final pass addresses the viewport bottom-up. Texture targets
    // already have an inverted projection, while the back buffer needs its rows reversed.
    float2 pixel = p.xy;
    if (flip) pixel.y = viewport.w - pixel.y;
    int3 addr = int3(pixel + viewport.xy, 0);
    float4 ns = normals.Load(addr);
    if (count < 0) return ns; // viewport-sized copy for finals using projected UVs
    float4 sum = 0;
    if (any(ns.rgb)) {
        float3 n = normalize(ns.xyz * 2 - 1);
        float2 ndc = pixel / viewport.zw * float2(2, -2) + float2(-1, 1);
        float z = haveDepth ? depths.Load(addr) : 1;
        float4 h = mul(clipToWorld, float4(ndc, z, 1));
        float3 world = h.xyz / h.w;
        float3 view = normalize(eye.xyz - world);
        // Single-map shadows fade over the last tenth, before normal bias.
        float shadowFade = saturate(10 - distance(eye.xyz, world) * eye.w);
        float sunFade = shadowFade;
        int tile = 0;
        if (tiles > 1) {
            // Both cascade modes fade across the last fifth of shadowDistance.
            float d = stable ? distance(cascadeFade.xyz, world) + cascadeFade.w
                             : dot(cascadeFade, float4(world, 1));
            sunFade = saturate(5 - d * (0.5 * eye.w));
            // StableFit spheres overlap. The nearest containing sphere wins.
            for (; tile < tiles; ++tile) {
                float4 s = cascade[tile].split;
                float3 delta = world - s.xyz;
                if (stable ? dot(delta, delta) < s.w : dot(s.xyz, world) < s.w) break;
            }
            if (tile == tiles) { sunFade = 0; tile = 0; }
        }
        for (int i = 0; i < count; ++i) {
            float4 source = lights[i].source;
            float4 cone = lights[i].cone;
            float3 l = source.xyz;
            float atten = 1;
            if (source.w > 0) {
                if (!haveDepth) continue;
                l -= world;
                float d2 = dot(l, l) * source.w;
                if (d2 >= 1) continue;
                atten = saturate((1 - d2) / 0.36) / (1 + 25 * d2);
                if (cone.w > 0) {
                    float axial = dot(-l, cone.xyz);
                    if (axial <= 0) continue;
                    float radius = length(l + axial * cone.xyz) * cone.w / axial;
                    if (radius >= 1) continue;
                    // Unity 2020's default projected spot cookie. A quintic
                    // fit to the measured radial profile, independent of range.
                    float t = saturate((1.025 - radius) / 0.4);
                    atten *= t * t * t * (10 + t * (6 * t - 15));
                }
                l = normalize(l);
            }
            float nl = saturate(dot(n, l));
            float strength = lights[i].color.w * (source.w > 0 ? shadowFade : sunFade);
            if (haveDepth && strength > 0) {
                float4 receiver = float4(world, 1);
                if (source.w == 0)
                    atten *= 1 - strength * shadowCoverage(shadowMap, mul(cascade[tile].worldToClip, receiver),
                                                            cascade[tile].bias, tiles > 1 ? tile : -1);
                else if (cone.w > 0)
                    atten *= 1 - strength * shadowCoverage(spotMap, mul(spot.worldToClip, receiver), spot.bias, -1);
                else {
                    int slot = int(cone.x);
                    atten *= 1 - strength * pointShadowCoverage(pointMap, world, source.xyz, pointShadow[slot], slot);
                }
            }
            // The legacy light buffer stores the Blinn highlight independently of
            // Lambert diffuse. Even at zero N dot L the highlight can receive a shadow.
            float nh = saturate(dot(n, normalize(view + l)));
            float spec = pow(nh, max(1e-4, ns.a * 128));
            float3 color = lights[i].color.rgb;
            sum += float4(color * (nl * atten), dot(color, luminance.xyz) * (spec * atten));
        }
    }
    return hdr ? sum : exp2(-sum);
}
)";

struct Constants {
    Matrix4 clip_to_world;
    ShadowTile cascade[4], spot;
    Vector4 point_shadow[kMaxPointShadows];
    Vector4 cascade_fade;
    int tiles, stable, point_size, padding;
    Vector4 eye, viewport, luminance;
    int count, hdr, flip, have_depth;
    PrepassLight lights[32];
};
static_assert(kMaxPointShadows == 8, "pointShadow array size must match HLSL cbuffer");

struct FinalDraw {
    PreparedPass pass;
    MeshCall mesh;
};

struct Prepass {
    gfx::Device* dev = nullptr;
    bool tried_programs = false;
    std::unique_ptr<gfx::Program> vs, ps;
    std::unique_ptr<gfx::Buffer> triangle;
    std::unique_ptr<gfx::Texture> normals, buffer, projected;
    bool copy_normals = false;
    std::vector<FinalDraw> finals;
    std::vector<PrepassLight> lights;
    bool hdr = false;
    gfx::Texture* depth = nullptr;
    gfx::Viewport viewport{};
    const CamEnv* cam = nullptr;

    bool prepare(gfx::Device* device, const CamEnv& env, const std::vector<PrepassLight>& sources, bool linear,
                 bool sample_normals);
    void resolve();
    void draw_screen();
};
Prepass batch;

bool Prepass::prepare(gfx::Device* device, const CamEnv& env, const std::vector<PrepassLight>& sources, bool linear,
                      bool sample_normals) {
    const Rect r = pixel_viewport();
    const bool remap = sample_normals && (!env.into_texture || r.width != env.target_w || r.height != env.target_h);
    if (!finals.empty()) {
        if (hdr == linear && (!remap || copy_normals) && lights.size() == sources.size() &&
            (lights.empty() || !std::memcmp(lights.data(), sources.data(), lights.size() * sizeof(PrepassLight))))
            return true;
        resolve();
    }

    gfx::Texture* attachment = g_target_rt ? g_target_rt->depth.get() : device->backbuffer_depth();
    if (!attachment || r.width <= 0 || r.height <= 0 || r.x < 0 || r.y < 0 ||
        r.x + r.width > env.target_w || r.y + r.height > env.target_h) return false;
    if (dev != device) {
        *this = {};
        dev = device;
    }
    // A full-sized texture target already uses the final pass's UV convention. Normals alone
    // need neither a screen draw nor a compiler in that case.
    const bool screen = remap || !sources.empty();
    if (screen && !tried_programs) {
        tried_programs = true;
        vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kVertex);
        ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, kFragment);
    }
    if (screen && (!vs || !ps)) return false;
    if (screen && !triangle) {
        constexpr float vertices[] = {-1, -1, -1, 3, 3, -1};
        triangle = dev->create_buffer(gfx::BufferKind::Vertex, sizeof vertices, vertices, gfx::BufferUsage::Static);
        if (!triangle) return false;
    }

    auto ensure = [&](std::unique_ptr<gfx::Texture>& t, int w, int h, gfx::Format format) {
        if (!t || t->desc.width != w || t->desc.height != h || t->desc.format != format) {
            gfx::TextureDesc desc{w, h, 1, format, true};
            desc.no_reclaim = true;
            t = dev->create_texture(desc);
        }
        return bool(t);
    };
    if (!ensure(normals, env.target_w, env.target_h, gfx::Format::RGBA8) ||
        (remap && !ensure(projected, int(r.width), int(r.height), gfx::Format::RGBA8)) ||
        (!sources.empty() && !ensure(buffer, int(r.width), int(r.height), gfx::Format::RGBA16F))) return false;
    copy_normals = remap;
    cam = &env;
    viewport = {int(r.x), env.into_texture ? int(r.y) : env.target_h - int(r.y + r.height), int(r.width), int(r.height)};
    depth = attachment;
    hdr = linear;
    lights = sources;
    return true;
}

void Prepass::resolve() {
    if (copy_normals || !lights.empty()) {
        dev->set_render_target(copy_normals ? projected.get() : buffer.get(), nullptr);
        draw_screen();
    }
    dev->set_render_target(g_target_rt ? g_target_rt->color.get() : nullptr, g_target_rt ? depth : nullptr);
    dev->set_viewport(viewport);
    for (FinalDraw& draw : finals) {
        draw.mesh.call.attribs = draw.mesh.attribs;
        submit_pass(draw.pass, draw.mesh.call);
    }
    finals.clear();
}

void Prepass::draw_screen() {
    dev->set_viewport({0, 0, viewport.width, viewport.height});
    const bool local = std::any_of(lights.begin(), lights.end(), [](const PrepassLight& l) { return l.source.w > 0; });
    const bool shadows = std::any_of(lights.begin(), lights.end(), [](const PrepassLight& l) {
        return l.color.w > 0;
    });
    gfx::Texture* snapshot = local || shadows ? dev->snapshot_depth(depth) : nullptr;
    dev->set_texture(gfx::Stage::Fragment, 0, normals.get());
    dev->set_texture(gfx::Stage::Fragment, 1, snapshot);

    Constants cb{};
    cb.clip_to_world = cam->vp.inverse();
    if (shadows && snapshot) {
        dev->set_texture(gfx::Stage::Fragment, 2, g_legacy_shadow.map);
        cb.tiles = g_legacy_shadow.count;
        cb.stable = g_legacy_shadow.stable;
        cb.cascade_fade = g_legacy_shadow.fade;
        std::copy_n(g_legacy_shadow.tiles, cb.tiles, cb.cascade);
        dev->set_texture(gfx::Stage::Fragment, 3, g_legacy_spot_shadow.map);
        cb.spot = g_legacy_spot_shadow.tiles[0];
        dev->set_texture(gfx::Stage::Fragment, 4, g_legacy_point_shadows.map);
        cb.point_size = g_legacy_point_shadows.face_size;
        std::copy_n(g_legacy_point_shadows.params, g_legacy_point_shadows.count, cb.point_shadow);
    }
    const Matrix4& inv = cam->view_inverse();
    const float distance =
        std::max({g_legacy_shadow.distance, g_legacy_spot_shadow.distance, g_legacy_point_shadows.distance});
    cb.eye = {inv.m[12], inv.m[13], inv.m[14], shadows && distance > 0 ? 10.0f / distance : 0.0f};
    cb.viewport = {float(viewport.x), float(viewport.y), float(viewport.width), float(viewport.height)};
    cb.luminance = assets::settings().active_color_space == 1 ? Vector4{0.2126f, 0.7152f, 0.0722f, 0}
                                                             : Vector4{0.22f, 0.707f, 0.071f, 0};
    cb.hdr = hdr;
    cb.flip = !cam->into_texture;
    cb.have_depth = snapshot != nullptr;

    gfx::DrawCall call;
    call.vs = vs.get();
    call.ps = ps.get();
    call.state.ztest = 8;
    call.state.zwrite = false;
    call.state.cull = 0;
    const gfx::VertexAttrib pos{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2};
    call.attribs = &pos;
    call.attrib_count = call.stream_count = 1;
    call.streams[0] = {triangle.get(), 2 * sizeof(float), 0};
    call.index_count = 3;
    if (copy_normals) {
        cb.count = -1;
        dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
        dev->draw(call);
        if (!lights.empty()) dev->set_render_target(buffer.get(), nullptr);
    }
    for (size_t i = 0; i < lights.size(); i += std::size(cb.lights)) {
        cb.count = int(std::min(std::size(cb.lights), lights.size() - i));
        std::copy_n(lights.data() + i, cb.count, cb.lights);
        dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
        dev->draw(call);
        // Extra groups add in HDR or multiply the exponentials in LDR.
        auto& blend = call.state.blend;
        blend.src = blend.src_alpha = hdr ? 1 : 0;
        blend.dst = hdr ? 1 : 3;
        blend.dst_alpha = hdr ? 1 : 5;
    }
    dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
    dev->set_texture(gfx::Stage::Fragment, 1, nullptr);
    if (shadows) {
        dev->set_texture(gfx::Stage::Fragment, 2, nullptr);
        dev->set_texture(gfx::Stage::Fragment, 3, nullptr);
        dev->set_texture(gfx::Stage::Fragment, 4, nullptr);
    }
}

}  // namespace

bool legacy_texture_pending(const gfx::Texture* texture) {
    for (const FinalDraw& draw : batch.finals)
        for (const auto& t : draw.pass.textures)
            if (t.texture == texture) return true;
    return false;
}

void flush_legacy_prepass() {
    if (!batch.finals.empty()) batch.resolve();
}

LegacyTargets legacy_targets(const CamEnv& env, const std::vector<PrepassLight>& lights, bool hdr, bool sample_normals) {
    if (!batch.prepare(device(), env, lights, hdr, sample_normals)) return {};
    return {lights.empty() ? nullptr : batch.buffer.get(), batch.copy_normals ? batch.projected.get() : batch.normals.get()};
}

void submit_legacy_prepass(const PreparedPass& base, PreparedPass&& final, const gfx::DrawCall& geometry) {
    if (batch.finals.empty()) {
        batch.dev->set_render_target(batch.normals.get(), batch.depth);
        const float empty[4] = {};
        batch.dev->clear(true, empty, false, 0, false, 0);
    }
    submit_pass(base, geometry);
    auto& draw = batch.finals.emplace_back();
    draw.pass = std::move(final);
    draw.mesh.call = geometry;
    std::copy_n(geometry.attribs, geometry.attrib_count, draw.mesh.attribs);
}

}  // namespace radical::render::detail
#endif
