// The built-in legacy deferred path accumulates irradiance in RGB and monochrome specular in A.
// Adjacent meshes with the same receivers and encoding can share a single screen-space resolve.
#include "core/profile.h"
#include "render/geometry_pool.h"
#include "render/renderer_internal.h"
#include "render/lighting.h"
#include "assets/settings.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#ifdef __vita__
#include "core/log.h"
#include "gfx/gxm/gxm.h"
#else
#include "gfx/d3d11/hlsl.h"
#endif

namespace radical::render::detail {

bool g_legacy_prepass_has_finals = false;

LightScissorResult prepass_light_scissor(const PrepassLight& light, const Matrix4& cam_view,
                                         const Matrix4& cam_proj_gpu, bool flip, const gfx::Viewport& buf_vp,
                                         int buf_w, int buf_h);

namespace {

#ifndef __vita__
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
#else
struct CgConstants {
    Matrix4 clip_to_world;
    Matrix4 cascade_w2c[4];
    Vector4 cascade_bias[4];
    Vector4 cascade_split[4];
    Matrix4 spot_w2c;
    Vector4 spot_bias;
    Vector4 point_shadow;
    Vector4 cascade_fade;
    Vector4 shadow_meta;           // tiles, stable, point_size, 0
    Vector4 inv_map_sizes;         // 1/dir_w, 1/dir_h, 1/spot_w, 1/spot_h
    Vector4 inv_target_and_point;  // 1/target_w, 1/target_h, 1/point_w, 1/point_h
    Vector4 eye;
    Vector4 viewport;
    Vector4 luminance;
    Vector4 pass_meta;             // < 0 copy normals else light pass, hdr, flip, have_depth
    Vector4 light_source;
    Vector4 light_color;
    Vector4 light_cone;
};
static_assert(sizeof(CgConstants) == 45 * sizeof(Vector4), "CgConstants must stay tightly packed float4s");

gfx::ProgramLayout cg_fragment_layout() {
    gfx::ProgramLayout layout;
    auto add = [&](const char* name, size_t off, size_t bytes) {
        layout.constants.push_back({name, 0, int(off), int(bytes)});
    };
    add("clipToWorld",       offsetof(CgConstants, clip_to_world),        sizeof(CgConstants::clip_to_world));
    add("cascadeW2C",        offsetof(CgConstants, cascade_w2c),          sizeof(CgConstants::cascade_w2c));
    add("cascadeBias",       offsetof(CgConstants, cascade_bias),         sizeof(CgConstants::cascade_bias));
    add("cascadeSplit",      offsetof(CgConstants, cascade_split),        sizeof(CgConstants::cascade_split));
    add("spotW2C",           offsetof(CgConstants, spot_w2c),             sizeof(CgConstants::spot_w2c));
    add("spotBias",          offsetof(CgConstants, spot_bias),            sizeof(CgConstants::spot_bias));
    add("pointShadow",       offsetof(CgConstants, point_shadow),         sizeof(CgConstants::point_shadow));
    add("cascadeFade",       offsetof(CgConstants, cascade_fade),         sizeof(CgConstants::cascade_fade));
    add("shadowMeta",        offsetof(CgConstants, shadow_meta),          sizeof(CgConstants::shadow_meta));
    add("invMapSizes",       offsetof(CgConstants, inv_map_sizes),        sizeof(CgConstants::inv_map_sizes));
    add("invTargetAndPoint", offsetof(CgConstants, inv_target_and_point), sizeof(CgConstants::inv_target_and_point));
    add("eye",               offsetof(CgConstants, eye),                  sizeof(CgConstants::eye));
    add("viewport",          offsetof(CgConstants, viewport),             sizeof(CgConstants::viewport));
    add("luminance",         offsetof(CgConstants, luminance),            sizeof(CgConstants::luminance));
    add("passMeta",          offsetof(CgConstants, pass_meta),            sizeof(CgConstants::pass_meta));
    add("lightSource",       offsetof(CgConstants, light_source),         sizeof(CgConstants::light_source));
    add("lightColor",        offsetof(CgConstants, light_color),          sizeof(CgConstants::light_color));
    add("lightCone",         offsetof(CgConstants, light_cone),           sizeof(CgConstants::light_cone));
    layout.textures = {
        {"normals",   0, 0},
        {"depths",    1, 1},
        {"shadowMap", 2, 2},
        {"spotMap",   3, 3},
        {"pointMap",  4, 4},
    };
    return layout;
}
#endif

struct QueuedCB {
    gfx::Stage stage = gfx::Stage::Vertex;
    int slot = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
    uint64_t version = 0;
    bool reused = false;  // true if a later queued FinalDraw omitted this slot via last_cb_ver dedup
};

struct FinalDraw {
    std::unique_ptr<SavedUniformBuffer> uniforms;
    gfx::Program* vs = nullptr;
    gfx::Program* ps = nullptr;
    gfx::PipelineState state{};
    gfx::Buffer* index_buffer = nullptr;
    bool index32 = false;
    gfx::Topology topology = gfx::Topology::Triangles;
    uint32_t index_count = 0, instance_count = 1;
    uint32_t first_index = 0;
    int32_t base_vertex = 0;
    uint32_t stream_first = 0, stream_count = 0;
    uint32_t attrib_first = 0, attrib_count = 0;
    uint32_t cb_first = 0, cb_count = 0;
    uint32_t tex_first = 0, tex_count = 0;
    uint32_t smp_first = 0, smp_count = 0;
    uint32_t range_first = 0, range_count = 0;
};

struct Prepass {
    static constexpr int kTrackedSlots = 16;
    gfx::Device* dev = nullptr;
    bool tried_programs = false;
    std::unique_ptr<gfx::Program> vs, ps;
#ifdef __vita__
    std::unique_ptr<gfx::Program> ps_copy, ps_unshadowed;
#endif
    geometry::StaticSpan triangle;
    std::unique_ptr<gfx::Texture> normals, buffer, projected;
    bool copy_normals = false;
    std::vector<uint8_t> cb_data;
    std::vector<QueuedCB> cbs;
    std::vector<PreparedPass::Tex> textures;
    std::vector<PreparedPass::Samp> samplers;
    std::vector<gfx::VertexStream> streams;
    std::vector<gfx::VertexAttrib> attribs;
    std::vector<gfx::DrawIndexRange> ranges;
    std::vector<FinalDraw> finals;
    std::vector<PrepassLight> lights;
#ifdef __vita__
    std::vector<LightScissorResult> light_scissors;
#endif
    uint64_t lights_ver = 0;
    bool hdr = false;
    gfx::Texture* depth = nullptr;
    gfx::Viewport viewport{};
    uint64_t cam_gl_ver = 0;
    Matrix4 cam_vp = Matrix4::identity();
    Matrix4 cam_view = Matrix4::identity();
    Matrix4 cam_proj_gpu = Matrix4::identity();
    Matrix4 cam_view_inv = Matrix4::identity();
    bool into_texture = false;
    // Consecutive binding deduplication across queued finals (reset after resolve()).
    uint64_t last_cb_ver[2][kTrackedSlots]{};
    uint32_t last_cb_size[2][kTrackedSlots]{};
    uint32_t last_cb_idx[2][kTrackedSlots]{};
    gfx::Texture* last_tex[2][kTrackedSlots]{};
    bool last_tex_set[2][kTrackedSlots]{};
    gfx::Sampler last_smp[2][kTrackedSlots]{};
    bool last_smp_set[2][kTrackedSlots]{};

    void reset_dedup() {
        std::memset(last_cb_ver, 0, sizeof(last_cb_ver));
        std::memset(last_cb_size, 0, sizeof(last_cb_size));
        std::memset(last_tex_set, 0, sizeof(last_tex_set));
        std::memset(last_smp_set, 0, sizeof(last_smp_set));
    }

    bool same_camera(const CamEnv& env) const {
        if (into_texture != env.into_texture) return false;
        if (cam_gl_ver != 0 && cam_gl_ver == env.gl_ver) return true;
        return std::memcmp(cam_vp.m, env.vp.m, sizeof(cam_vp.m)) == 0 &&
               std::memcmp(cam_view.m, env.view.m, sizeof(cam_view.m)) == 0;
    }

    bool prepare(gfx::Device* device, const CamEnv& env, const std::vector<PrepassLight>& sources, bool linear,
                 bool sample_normals, uint64_t sources_ver);
    void resolve();
    void draw_screen();
};
Prepass batch;

bool Prepass::prepare(gfx::Device* device, const CamEnv& env, const std::vector<PrepassLight>& sources, bool linear,
                      bool sample_normals, uint64_t sources_ver) {
    const Rect r = pixel_viewport();
    gfx::Texture* attachment = g_target_rt ? g_target_rt->depth.get() : device->backbuffer_depth();
    const gfx::Viewport vp{int(r.x), env.into_texture ? int(r.y) : env.target_h - int(r.y + r.height),
                           int(r.width), int(r.height)};
    const bool remap = sample_normals && (!env.into_texture || r.width != env.target_w || r.height != env.target_h);
    auto ensure_screen = [&]() {
        if (!tried_programs) {
            tried_programs = true;
#ifdef __vita__
            const gfx::ProgramLayout fs_layout = cg_fragment_layout();
            vs = compile_gxm_program(dev, gfx::Stage::Vertex, "<legacy-prepass> vertex",
                                     gfx::gxm::kLegacyPrepassVertexCg, nullptr);
            ps = compile_gxm_program(dev, gfx::Stage::Fragment, "<legacy-prepass> fragment",
                                     gfx::gxm::kLegacyPrepassFragmentCg, &fs_layout);
            ps_copy = compile_gxm_program(dev, gfx::Stage::Fragment, "<legacy-prepass-copy> fragment",
                                          gfx::gxm::kLegacyPrepassCopyFragmentCg, &fs_layout);
            ps_unshadowed = compile_gxm_program(dev, gfx::Stage::Fragment, "<legacy-prepass-unshadowed> fragment",
                                                gfx::gxm::kLegacyPrepassUnshadowedFragmentCg, &fs_layout);
#else
            vs = gfx::compile_hlsl(dev, gfx::Stage::Vertex, kVertex);
            ps = gfx::compile_hlsl(dev, gfx::Stage::Fragment, kFragment);
#endif
        }
#ifdef __vita__
        if (!vs || !ps || !ps_copy || !ps_unshadowed) return false;
#else
        if (!vs || !ps) return false;
#endif
        constexpr float vertices[] = {-1, -1, -1, 3, 3, -1};
        gfx::Buffer* tri_buf = nullptr;
        uint32_t tri_off = 0;
        if (!triangle.get(gfx::BufferKind::Vertex, vertices, sizeof vertices, tri_buf, tri_off)) return false;
        return true;
    };
    auto ensure = [&](std::unique_ptr<gfx::Texture>& t, int w, int h, gfx::Format format) {
        if (!t || t->desc.width != w || t->desc.height != h || t->desc.format != format) {
            gfx::TextureDesc desc{w, h, 1, format, true};
            desc.no_reclaim = true;
            t = dev->create_texture(desc);
        }
        return bool(t);
    };
    if (!finals.empty()) {
        const bool same_lights =
            (sources_ver != 0 && sources_ver == lights_ver) ||
            (lights.size() == sources.size() &&
             (lights.empty() || !std::memcmp(lights.data(), sources.data(), lights.size() * sizeof(PrepassLight))));
        if (dev == device && attachment == depth && same_camera(env) &&
            vp.x == viewport.x && vp.y == viewport.y && vp.width == viewport.width && vp.height == viewport.height &&
            hdr == linear && same_lights) {
            if (!remap || copy_normals) return true;
            if (ensure_screen() && ensure(projected, int(r.width), int(r.height), gfx::Format::RGBA8)) {
                copy_normals = true;
                return true;
            }
        }
        resolve();
    }

    if (!attachment || r.width <= 0 || r.height <= 0 || r.x < 0 || r.y < 0 ||
        r.x + r.width > env.target_w || r.y + r.height > env.target_h) return false;
    if (dev != device) {
        *this = {};
        dev = device;
    }
    // A full-sized texture target already uses the final pass's UV convention. Normals alone
    // need neither a screen draw nor a compiler in that case.
    const bool screen = remap || !sources.empty();
    if (screen && !ensure_screen()) return false;

    const gfx::Format light_format = (linear || dev->hdr_targets()) ? gfx::Format::RGBA16F : gfx::Format::RGBA8;
    if (!ensure(normals, env.target_w, env.target_h, gfx::Format::RGBA8) ||
        (remap && !ensure(projected, int(r.width), int(r.height), gfx::Format::RGBA8)) ||
        (!sources.empty() && !ensure(buffer, int(r.width), int(r.height), light_format))) return false;
    dev->retain_depth(attachment);
    copy_normals = remap;
    cam_gl_ver = env.gl_ver;
    cam_vp = env.vp;
    cam_view = env.view;
    cam_proj_gpu = env.proj_gpu;
    cam_view_inv = env.view_inverse();
    into_texture = env.into_texture;
    viewport = vp;
    depth = attachment;
    hdr = linear;
    lights = sources;
    lights_ver = sources_ver;
    reset_dedup();
    return true;
}

void Prepass::resolve() {
    static profile::Counter* const c_resolve = profile::counter("render: legacy_prepass_resolve");
    profile::Scope sc_resolve(c_resolve);
    if (copy_normals || !lights.empty()) {
        dev->set_render_target(copy_normals ? projected.get() : buffer.get(), nullptr);
        draw_screen();
    }
    dev->set_render_target(g_target_rt ? g_target_rt->color.get() : nullptr, g_target_rt ? depth : nullptr);
    dev->set_viewport(viewport);
    const uint8_t* raw_cb = cb_data.data();
    const gfx::VertexStream* raw_streams = streams.data();
    const gfx::VertexAttrib* raw_attribs = attribs.data();
    static gfx::DrawCall call;
    for (const FinalDraw& draw : finals) {
        for (uint32_t i = 0; i < draw.cb_count; ++i) {
            const QueuedCB& c = cbs[draw.cb_first + i];
            if (!c.reused) {
                dev->set_constants_borrowed(c.stage, c.slot, raw_cb + c.offset, c.size, c.version);
            } else if (c.version) {
                dev->set_constants_versioned(c.stage, c.slot, raw_cb + c.offset, c.size, c.version);
            } else {
                dev->set_constants(c.stage, c.slot, raw_cb + c.offset, c.size);
            }
        }
        for (uint32_t i = 0; i < draw.tex_count; ++i) {
            const PreparedPass::Tex& t = textures[draw.tex_first + i];
            dev->set_texture(t.stage, t.slot, t.texture);
            if (t.sampler_slot >= 0) dev->set_sampler(t.stage, t.sampler_slot, t.sampler);
        }
        for (uint32_t i = 0; i < draw.smp_count; ++i) {
            const PreparedPass::Samp& s = samplers[draw.smp_first + i];
            dev->set_sampler(s.stage, s.slot, s.sampler);
        }
        call.uniform_buffers = draw.uniforms ? &draw.uniforms->binding : nullptr;
        call.vs = draw.vs;
        call.ps = draw.ps;
        call.state = draw.state;
        call.attribs = raw_attribs + draw.attrib_first;
        call.attrib_count = int(draw.attrib_count);
        call.stream_count = int(draw.stream_count);
        for (uint32_t s = 0; s < draw.stream_count; ++s) call.streams[s] = raw_streams[draw.stream_first + s];
        call.index_buffer = draw.index_buffer;
        call.index32 = draw.index32;
        call.topology = draw.topology;
        call.index_count = draw.index_count;
        call.instance_count = draw.instance_count;
        call.first_index = draw.first_index;
        call.base_vertex = draw.base_vertex;
        if (draw.range_count > 0) {
            dev->draw_indexed_ranges(call, ranges.data() + draw.range_first, draw.range_count);
        } else {
            dev->draw(call);
        }
    }
    finals.clear();
    g_legacy_prepass_has_finals = false;
    cb_data.clear();
    cbs.clear();
    textures.clear();
    samplers.clear();
    streams.clear();
    attribs.clear();
    ranges.clear();
    cam_gl_ver = 0;
    lights_ver = 0;
    reset_dedup();
}

void Prepass::draw_screen() {
    dev->set_viewport({0, 0, viewport.width, viewport.height});
    const bool local = std::any_of(lights.begin(), lights.end(), [](const PrepassLight& l) { return l.source.w > 0; });
    const bool shadows = std::any_of(lights.begin(), lights.end(), [](const PrepassLight& l) {
        return l.color.w > 0;
    });
    gfx::Texture* snapshot = local || shadows ? dev->snapshot_depth(depth) : nullptr;
    const gfx::Sampler point_clamp{gfx::Filter::Point, gfx::Wrap::Clamp, gfx::Wrap::Clamp};
    dev->set_texture(gfx::Stage::Fragment, 0, normals.get());
    dev->set_sampler(gfx::Stage::Fragment, 0, point_clamp);
    dev->set_texture(gfx::Stage::Fragment, 1, snapshot);
    dev->set_sampler(gfx::Stage::Fragment, 1, point_clamp);

    const Matrix4 clip_to_world = cam_vp.inverse();
    const Matrix4& inv = cam_view_inv;
    const float distance =
        std::max({g_legacy_shadow.distance, g_legacy_spot_shadow.distance, g_legacy_point_shadows.distance});
    const Vector4 eye{inv.m[12], inv.m[13], inv.m[14], shadows && distance > 0 ? 10.0f / distance : 0.0f};
    const Vector4 vp{float(viewport.x), float(viewport.y), float(viewport.width), float(viewport.height)};
    const Vector4 luminance = assets::settings().active_color_space == 1 ? Vector4{0.2126f, 0.7152f, 0.0722f, 0}
                                                                         : Vector4{0.22f, 0.707f, 0.071f, 0};

    if (shadows && snapshot) {
        dev->set_texture(gfx::Stage::Fragment, 2, g_legacy_shadow.map);
        dev->set_sampler(gfx::Stage::Fragment, 2, point_clamp);
        dev->set_texture(gfx::Stage::Fragment, 3, g_legacy_spot_shadow.map);
        dev->set_sampler(gfx::Stage::Fragment, 3, point_clamp);
        dev->set_texture(gfx::Stage::Fragment, 4, g_legacy_point_shadows.map);
        dev->set_sampler(gfx::Stage::Fragment, 4, point_clamp);
    }

    constexpr float vertices[] = {-1, -1, -1, 3, 3, -1};
    gfx::Buffer* tri_buf = nullptr;
    uint32_t tri_off = 0;
    if (!triangle.get(gfx::BufferKind::Vertex, vertices, sizeof vertices, tri_buf, tri_off)) return;

    gfx::DrawCall call;
    call.vs = vs.get();
    call.ps = ps.get();
    call.state.ztest = 8;
    call.state.zwrite = false;
    call.state.cull = 0;
    const gfx::VertexAttrib pos{gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 2};
    call.attribs = &pos;
    call.attrib_count = call.stream_count = 1;
    call.streams[0] = {tri_buf, 2 * sizeof(float), tri_off};
    call.index_count = 3;

#ifdef __vita__
    auto inv_dim = [](const gfx::Texture* t, float& iw, float& ih) {
        iw = t && t->desc.width > 0 ? 1.0f / float(t->desc.width) : 0.0f;
        ih = t && t->desc.height > 0 ? 1.0f / float(t->desc.height) : 0.0f;
    };
    CgConstants cb{};
    cb.clip_to_world = clip_to_world;
    inv_dim(normals.get(), cb.inv_target_and_point.x, cb.inv_target_and_point.y);
    if (shadows && snapshot) {
        const int tiles = std::clamp(g_legacy_shadow.count, 0, 4);
        cb.shadow_meta = {float(tiles), g_legacy_shadow.stable ? 1.0f : 0.0f,
                          float(g_legacy_point_shadows.face_size), 0.0f};
        cb.cascade_fade = g_legacy_shadow.fade;
        for (int t = 0; t < tiles; ++t) {
            cb.cascade_w2c[t] = g_legacy_shadow.tiles[t].world_to_clip;
            cb.cascade_bias[t] = g_legacy_shadow.tiles[t].bias;
            cb.cascade_split[t] = g_legacy_shadow.tiles[t].split;
        }
        cb.spot_w2c = g_legacy_spot_shadow.tiles[0].world_to_clip;
        cb.spot_bias = g_legacy_spot_shadow.tiles[0].bias;
        inv_dim(g_legacy_shadow.map, cb.inv_map_sizes.x, cb.inv_map_sizes.y);
        inv_dim(g_legacy_spot_shadow.map, cb.inv_map_sizes.z, cb.inv_map_sizes.w);
        inv_dim(g_legacy_point_shadows.map, cb.inv_target_and_point.z, cb.inv_target_and_point.w);
    }
    cb.eye = eye;
    cb.viewport = vp;
    cb.luminance = luminance;
    cb.pass_meta = {0.0f, hdr ? 1.0f : 0.0f, !into_texture ? 1.0f : 0.0f, snapshot ? 1.0f : 0.0f};

    if (copy_normals) {
        call.ps = ps_copy.get();
        call.state.scissor = false;
        cb.pass_meta.x = -1.0f;
        dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
        dev->draw(call);
        if (!lights.empty()) dev->set_render_target(buffer.get(), nullptr);
    }
    if (!lights.empty()) {
        const gfx::Viewport buf_vp{0, 0, viewport.width, viewport.height};
        const bool use_scissor = light_scissor_enabled();
        const bool flip = !into_texture;
        light_scissors.resize(lights.size());
        size_t first_full = lights.size();
        for (size_t i = 0; i < lights.size(); ++i) {
            if (!snapshot && lights[i].source.w > 0.0f) {
                light_scissors[i] = {LightScissorKind::Empty, {}};
            } else if (!use_scissor) {
                light_scissors[i] = {LightScissorKind::Full, {}};
            } else {
                light_scissors[i] =
                    prepass_light_scissor(lights[i], cam_view, cam_proj_gpu, flip, buf_vp, viewport.width, viewport.height);
            }
            if (first_full == lights.size() && light_scissors[i].kind == LightScissorKind::Full) first_full = i;
        }
        auto enable_accum_blend = [&]() {
            auto& blend = call.state.blend;
            blend.src = blend.src_alpha = hdr ? 1 : 0;
            blend.dst = hdr ? 1 : 3;
            blend.dst_alpha = hdr ? 1 : 5;
        };
        auto draw_light = [&](size_t i) {
            bool light_shadowed = false;
            if (snapshot && lights[i].color.w > 0.0f) {
                if (lights[i].source.w == 0.0f) light_shadowed = g_legacy_shadow.map != nullptr;
                else if (lights[i].cone.w > 0.0f) light_shadowed = g_legacy_spot_shadow.map != nullptr;
                else light_shadowed = g_legacy_point_shadows.map != nullptr;
            }
            call.ps = light_shadowed ? ps.get() : ps_unshadowed.get();
            if (light_scissors[i].kind == LightScissorKind::Clipped) {
                dev->set_scissor(light_scissors[i].rect);
                call.state.scissor = true;
            } else {
                call.state.scissor = false;
            }
            cb.pass_meta.x = 1.0f;
            cb.light_source = lights[i].source;
            cb.light_color = lights[i].color;
            cb.light_cone = lights[i].cone;
            cb.point_shadow = {};
            if (light_shadowed && lights[i].source.w > 0.0f && lights[i].cone.w <= 0.0f) {
                const int slot = std::clamp(int(std::floor(lights[i].cone.x + 0.5f)), 0, kMaxPointShadows - 1);
                if (slot < g_legacy_point_shadows.count) cb.point_shadow = g_legacy_point_shadows.params[slot];
            }
            dev->set_constants(gfx::Stage::Fragment, 0, &cb, sizeof cb);
            dev->draw(call);
        };
        if (first_full < lights.size()) {
            // First full-viewport light initializes every pixel of `buffer` without a separate clear or blend.
            draw_light(first_full);
            enable_accum_blend();
            for (size_t i = 0; i < lights.size(); ++i) {
                if (i == first_full || light_scissors[i].kind == LightScissorKind::Empty) continue;
                draw_light(i);
            }
        } else {
            // All lights are scissored or offscreen: clear `buffer` to the identity value (0 in HDR, exp2(0)=1 in LDR).
            const float clear_val = hdr ? 0.0f : 1.0f;
            const float clear_rgba[4] = {clear_val, clear_val, clear_val, clear_val};
            dev->clear(true, clear_rgba, false, 0, false, 0);
            enable_accum_blend();
            for (size_t i = 0; i < lights.size(); ++i) {
                if (light_scissors[i].kind == LightScissorKind::Empty) continue;
                draw_light(i);
            }
        }
        call.state.scissor = false;
    }
#else
    Constants cb{};
    cb.clip_to_world = clip_to_world;
    if (shadows && snapshot) {
        cb.tiles = g_legacy_shadow.count;
        cb.stable = g_legacy_shadow.stable;
        cb.cascade_fade = g_legacy_shadow.fade;
        std::copy_n(g_legacy_shadow.tiles, cb.tiles, cb.cascade);
        cb.spot = g_legacy_spot_shadow.tiles[0];
        cb.point_size = g_legacy_point_shadows.face_size;
        std::copy_n(g_legacy_point_shadows.params, g_legacy_point_shadows.count, cb.point_shadow);
    }
    cb.eye = eye;
    cb.viewport = vp;
    cb.luminance = luminance;
    cb.hdr = hdr;
    cb.flip = !into_texture;
    cb.have_depth = snapshot != nullptr;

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
#endif
    dev->set_texture(gfx::Stage::Fragment, 0, nullptr);
    dev->set_texture(gfx::Stage::Fragment, 1, nullptr);
    if (shadows) {
        dev->set_texture(gfx::Stage::Fragment, 2, nullptr);
        dev->set_texture(gfx::Stage::Fragment, 3, nullptr);
        dev->set_texture(gfx::Stage::Fragment, 4, nullptr);
    }
}

}  // namespace

LightScissorResult prepass_light_scissor(const PrepassLight& light, const Matrix4& cam_view,
                                         const Matrix4& cam_proj_gpu, bool flip, const gfx::Viewport& buf_vp,
                                         int buf_w, int buf_h) {
    if (light.source.w <= 0.0f) return {LightScissorKind::Full, {}};
    if (!std::isfinite(light.source.x) || !std::isfinite(light.source.y) || !std::isfinite(light.source.z) ||
        !std::isfinite(light.source.w)) {
        return {LightScissorKind::Full, {}};
    }
    const float range = 1.0f / std::sqrt(light.source.w);
    if (!std::isfinite(range) || !(range > 0.0f)) return {LightScissorKind::Full, {}};

    const Matrix4 proj_buf = flip ? (Matrix4::scale(1.0f, -1.0f, 1.0f) * cam_proj_gpu) : cam_proj_gpu;
    const Vector3 pos{light.source.x, light.source.y, light.source.z};

    if (!(light.cone.w > 0.0f)) {
        return project_point_light_scissor(pos, range, cam_view, proj_buf, buf_vp, buf_w, buf_h);
    }

    // Legacy deferred spot lights evaluate Euclidean range (|p - apex|^2 < R^2) intersected with
    // the circular cone (r < z * tan(half_angle)). Build the exact 9-vertex conservative hull of
    // that sphere-cap-truncated cone (tangent planes to the sphere at z1 = R*cos(h), r1 = R*sin(h)
    // meet z2 = R at r2 = R*tan(h/2)) and clip against the reversed-Z near plane (w - z >= 0).
    const float cot = light.cone.w;
    if (!std::isfinite(cot) || !std::isfinite(light.cone.x) || !std::isfinite(light.cone.y) ||
        !std::isfinite(light.cone.z)) {
        return {LightScissorKind::Full, {}};
    }
    const float flen2 = light.cone.x * light.cone.x + light.cone.y * light.cone.y + light.cone.z * light.cone.z;
    if (!(flen2 > 1e-12f)) return {LightScissorKind::Full, {}};
    const float inv_f = 1.0f / std::sqrt(flen2);
    const Vector3 fwd{light.cone.x * inv_f, light.cone.y * inv_f, light.cone.z * inv_f};
    const Vector3 ref = std::fabs(fwd.y) < 0.9f ? Vector3{0.0f, 1.0f, 0.0f} : Vector3{1.0f, 0.0f, 0.0f};
    Vector3 right{ref.y * fwd.z - ref.z * fwd.y, ref.z * fwd.x - ref.x * fwd.z, ref.x * fwd.y - ref.y * fwd.x};
    const float rlen2 = right.x * right.x + right.y * right.y + right.z * right.z;
    if (!(rlen2 > 1e-12f)) return {LightScissorKind::Full, {}};
    const float inv_r = 1.0f / std::sqrt(rlen2);
    right = {right.x * inv_r, right.y * inv_r, right.z * inv_r};
    const Vector3 up{fwd.y * right.z - fwd.z * right.y, fwd.z * right.x - fwd.x * right.z,
                     fwd.x * right.y - fwd.y * right.x};

    const float tan_h = 1.0f / cot;
    const float cos_h = 1.0f / std::sqrt(1.0f + tan_h * tan_h);
    const float sin_h = tan_h * cos_h;
    const float tan_half_h = sin_h / (1.0f + cos_h);
    const float r_pad = range * 1.001f;
    const float z1 = r_pad * cos_h;
    const float r1 = r_pad * sin_h;
    const float z2 = r_pad;
    const float r2 = r_pad * tan_half_h;

    auto pt = [&](float sx, float sy, float sz) -> Vector3 {
        return {pos.x + right.x * sx + up.x * sy + fwd.x * sz,
                pos.y + right.y * sx + up.y * sy + fwd.y * sz,
                pos.z + right.z * sx + up.z * sy + fwd.z * sz};
    };
    const Vector3 hull[9] = {
        pos,
        pt(-r1, -r1, z1), pt(+r1, -r1, z1), pt(+r1, +r1, z1), pt(-r1, +r1, z1),
        pt(-r2, -r2, z2), pt(+r2, -r2, z2), pt(+r2, +r2, z2), pt(-r2, +r2, z2),
    };
    if (buf_vp.width <= 0 || buf_vp.height <= 0 || buf_w <= 0 || buf_h <= 0) return {LightScissorKind::Full, {}};
    const int vx0 = std::max(0, buf_vp.x);
    const int vy0 = std::max(0, buf_vp.y);
    const int vx1 = std::min(buf_w, buf_vp.x + buf_vp.width);
    const int vy1 = std::min(buf_h, buf_vp.y + buf_vp.height);
    if (vx1 <= vx0 || vy1 <= vy0) return {LightScissorKind::Empty, {}};

    const Matrix4 vp_buf = proj_buf * cam_view;
    struct ClipVert {
        float x, y, z, w;
    };
    ClipVert cv[9];
    float d_near[9];
    bool any_in_near = false;
    for (int i = 0; i < 9; ++i) {
        const Vector3& p = hull[i];
        cv[i] = {
            vp_buf.at(0, 0) * p.x + vp_buf.at(0, 1) * p.y + vp_buf.at(0, 2) * p.z + vp_buf.at(0, 3),
            vp_buf.at(1, 0) * p.x + vp_buf.at(1, 1) * p.y + vp_buf.at(1, 2) * p.z + vp_buf.at(1, 3),
            vp_buf.at(2, 0) * p.x + vp_buf.at(2, 1) * p.y + vp_buf.at(2, 2) * p.z + vp_buf.at(2, 3),
            vp_buf.at(3, 0) * p.x + vp_buf.at(3, 1) * p.y + vp_buf.at(3, 2) * p.z + vp_buf.at(3, 3),
        };
        if (!std::isfinite(cv[i].x) || !std::isfinite(cv[i].y) || !std::isfinite(cv[i].z) || !std::isfinite(cv[i].w))
            return {LightScissorKind::Full, {}};
        d_near[i] = cv[i].w - cv[i].z;
        if (d_near[i] >= 0.0f) any_in_near = true;
    }
    if (!any_in_near) return {LightScissorKind::Empty, {}};

    static constexpr uint8_t kEdges[16][2] = {
        {0, 1}, {0, 2}, {0, 3}, {0, 4},
        {1, 2}, {2, 3}, {3, 4}, {4, 1},
        {1, 5}, {2, 6}, {3, 7}, {4, 8},
        {5, 6}, {6, 7}, {7, 8}, {8, 5},
    };
    ClipVert clipped[25];
    size_t n_clipped = 0;
    for (int i = 0; i < 9; ++i)
        if (d_near[i] >= 0.0f) clipped[n_clipped++] = cv[i];
    for (const auto& e : kEdges) {
        const float da = d_near[e[0]], db = d_near[e[1]];
        if ((da < 0.0f) != (db < 0.0f)) {
            const float denom = da - db;
            if (std::fabs(denom) <= 1e-12f) return {LightScissorKind::Full, {}};
            const float t = da / denom;
            const ClipVert& a = cv[e[0]];
            const ClipVert& b = cv[e[1]];
            clipped[n_clipped++] = {
                a.x + (b.x - a.x) * t,
                a.y + (b.y - a.y) * t,
                a.z + (b.z - a.z) * t,
                a.w + (b.w - a.w) * t,
            };
        }
    }
    if (n_clipped == 0) return {LightScissorKind::Empty, {}};

    bool any_in_far = false;
    float min_nx = 1e30f, max_nx = -1e30f, min_ny = 1e30f, max_ny = -1e30f;
    for (size_t i = 0; i < n_clipped; ++i) {
        const ClipVert& c = clipped[i];
        if (!(c.w > 1e-4f)) return {LightScissorKind::Full, {}};
        if (c.z >= 0.0f) any_in_far = true;
        const float inv_w = 1.0f / c.w;
        const float nx = c.x * inv_w;
        const float ny = c.y * inv_w;
        if (!std::isfinite(nx) || !std::isfinite(ny)) return {LightScissorKind::Full, {}};
        min_nx = std::min(min_nx, nx);
        max_nx = std::max(max_nx, nx);
        min_ny = std::min(min_ny, ny);
        max_ny = std::max(max_ny, ny);
    }
    if (!any_in_far) return {LightScissorKind::Empty, {}};

    constexpr int kScissorPadPx = 2;
    const float vpx = float(buf_vp.x), vpy = float(buf_vp.y);
    const float vpw = float(buf_vp.width), vph = float(buf_vp.height);
    const float wx0 = vpx + (min_nx * 0.5f + 0.5f) * vpw;
    const float wx1 = vpx + (max_nx * 0.5f + 0.5f) * vpw;
    const float wy0 = vpy + (0.5f - max_ny * 0.5f) * vph;
    const float wy1 = vpy + (0.5f - min_ny * 0.5f) * vph;
    if (!std::isfinite(wx0) || !std::isfinite(wx1) || !std::isfinite(wy0) || !std::isfinite(wy1))
        return {LightScissorKind::Full, {}};

    const auto clamp_i = [](float v, int lo, int hi) -> int {
        if (v <= float(lo)) return lo;
        if (v >= float(hi)) return hi;
        return int(v);
    };
    const int sx0 = clamp_i(std::floor(wx0) - float(kScissorPadPx), vx0, vx1);
    const int sy0 = clamp_i(std::floor(wy0) - float(kScissorPadPx), vy0, vy1);
    const int sx1 = clamp_i(std::ceil(wx1) + float(kScissorPadPx), vx0, vx1);
    const int sy1 = clamp_i(std::ceil(wy1) + float(kScissorPadPx), vy0, vy1);
    if (sx1 <= sx0 || sy1 <= sy0) return {LightScissorKind::Empty, {}};
    if (sx0 <= vx0 && sy0 <= vy0 && sx1 >= vx1 && sy1 >= vy1) return {LightScissorKind::Full, {}};
    return {LightScissorKind::Clipped, {sx0, sy0, sx1 - sx0, sy1 - sy0}};
}

bool legacy_texture_pending(const gfx::Texture* texture) {
    for (const PreparedPass::Tex& t : batch.textures)
        if (t.texture == texture) return true;
    return false;
}

void legacy_prepass_flush_impl() {
    if (!batch.finals.empty()) batch.resolve();
}

LegacyTargets legacy_targets(const CamEnv& env, const std::vector<PrepassLight>& lights, bool hdr, bool sample_normals,
                             uint64_t lights_ver) {
    if (!batch.prepare(device(), env, lights, hdr, sample_normals, lights_ver)) return {};
    return {lights.empty() ? nullptr : batch.buffer.get(), batch.copy_normals ? batch.projected.get() : batch.normals.get()};
}

bool legacy_prepass_active(const CamEnv& env) {
    if (batch.finals.empty() || batch.dev != device()) return false;
    const Rect r = pixel_viewport();
    gfx::Texture* attachment = g_target_rt ? g_target_rt->depth.get() : batch.dev->backbuffer_depth();
    const gfx::Viewport vp{int(r.x), env.into_texture ? int(r.y) : env.target_h - int(r.y + r.height),
                           int(r.width), int(r.height)};
    return attachment && attachment == batch.depth && batch.same_camera(env) &&
           vp.x == batch.viewport.x && vp.y == batch.viewport.y &&
           vp.width == batch.viewport.width && vp.height == batch.viewport.height;
}

void legacy_prepass_begin_depth() {
    if (batch.finals.empty()) {
        batch.dev->set_render_target(batch.normals.get(), batch.depth);
        const float empty[4] = {};
        batch.dev->clear(true, empty, false, 0, false, 0);
        batch.dev->set_viewport(batch.viewport);
    }
}

void legacy_prepass_enqueue_final(const LegacyFinalSubmission& sub, const gfx::DrawCall& geometry) {
    legacy_prepass_enqueue_final_runs(sub, geometry, nullptr, 0);
}

void legacy_prepass_enqueue_final_runs(const LegacyFinalSubmission& sub, const gfx::DrawCall& geometry,
                                       const gfx::DrawIndexRange* ranges, size_t range_count) {
    gfx::DrawCall resolved;
    if (geometry.vertex_source) {
        resolved = geometry;
        if (!resolved.resolve_vertices(sub.vs)) return;
    }
    const auto& vertices = geometry.vertex_source ? resolved : geometry;
    FinalDraw& draw = batch.finals.emplace_back();
    if (vertices.uniform_buffers) draw.uniforms = std::make_unique<SavedUniformBuffer>(*vertices.uniform_buffers);
    g_legacy_prepass_has_finals = true;
    draw.vs = sub.vs;
    draw.ps = sub.ps;
    draw.state = sub.state;
    draw.cb_first = uint32_t(batch.cbs.size());
    for (uint32_t i = 0; i < sub.cb_count; ++i) {
        const LegacyFinalCB& src = sub.cbs[i];
        const int si = src.stage == gfx::Stage::Vertex ? 0 : 1;
        if (src.version != 0 && src.slot >= 0 && src.slot < Prepass::kTrackedSlots &&
            batch.last_cb_ver[si][src.slot] == src.version && batch.last_cb_size[si][src.slot] == src.size) {
            batch.cbs[batch.last_cb_idx[si][src.slot]].reused = true;
            continue;
        }
        const uint32_t cb_idx = uint32_t(batch.cbs.size());
        if (src.slot >= 0 && src.slot < Prepass::kTrackedSlots) {
            batch.last_cb_ver[si][src.slot] = src.version;
            batch.last_cb_size[si][src.slot] = src.size;
            batch.last_cb_idx[si][src.slot] = cb_idx;
        }
        const uint32_t off = uint32_t(batch.cb_data.size());
        if (src.size > 0 && src.data) {
            const auto* bytes = static_cast<const uint8_t*>(src.data);
            batch.cb_data.insert(batch.cb_data.end(), bytes, bytes + src.size);
        }
        batch.cbs.push_back({src.stage, src.slot, off, src.size, src.version, false});
    }
    draw.cb_count = uint32_t(batch.cbs.size()) - draw.cb_first;
    draw.tex_first = uint32_t(batch.textures.size());
    for (uint32_t i = 0; i < sub.tex_count; ++i) {
        const PreparedPass::Tex& t = sub.textures[i];
        const int si = t.stage == gfx::Stage::Vertex ? 0 : 1;
        const bool tex_same = (t.slot >= 0 && t.slot < Prepass::kTrackedSlots && batch.last_tex_set[si][t.slot] &&
                               batch.last_tex[si][t.slot] == t.texture);
        const bool smp_same = (t.sampler_slot < 0) ||
                              (t.sampler_slot < Prepass::kTrackedSlots && batch.last_smp_set[si][t.sampler_slot] &&
                               batch.last_smp[si][t.sampler_slot] == t.sampler);
        if (tex_same && smp_same) continue;
        if (t.slot >= 0 && t.slot < Prepass::kTrackedSlots) {
            batch.last_tex[si][t.slot] = t.texture;
            batch.last_tex_set[si][t.slot] = true;
        }
        if (t.sampler_slot >= 0 && t.sampler_slot < Prepass::kTrackedSlots) {
            batch.last_smp[si][t.sampler_slot] = t.sampler;
            batch.last_smp_set[si][t.sampler_slot] = true;
        }
        batch.textures.push_back(t);
    }
    draw.tex_count = uint32_t(batch.textures.size()) - draw.tex_first;
    draw.smp_first = uint32_t(batch.samplers.size());
    for (uint32_t i = 0; i < sub.smp_count; ++i) {
        const PreparedPass::Samp& s = sub.samplers[i];
        const int si = s.stage == gfx::Stage::Vertex ? 0 : 1;
        if (s.slot >= 0 && s.slot < Prepass::kTrackedSlots && batch.last_smp_set[si][s.slot] &&
            batch.last_smp[si][s.slot] == s.sampler) {
            continue;
        }
        if (s.slot >= 0 && s.slot < Prepass::kTrackedSlots) {
            batch.last_smp[si][s.slot] = s.sampler;
            batch.last_smp_set[si][s.slot] = true;
        }
        batch.samplers.push_back(s);
    }
    draw.smp_count = uint32_t(batch.samplers.size()) - draw.smp_first;
    draw.range_first = uint32_t(batch.ranges.size());
    draw.range_count = uint32_t(range_count);
    if (range_count > 0 && ranges) batch.ranges.insert(batch.ranges.end(), ranges, ranges + range_count);
    const uint32_t sc = uint32_t(std::clamp(vertices.stream_count, 0, 16));
    const uint32_t ac = uint32_t(std::clamp(vertices.attrib_count, 0, 16));
    draw.stream_first = uint32_t(batch.streams.size());
    draw.stream_count = sc;
    if (sc > 0) batch.streams.insert(batch.streams.end(), vertices.streams, vertices.streams + sc);
    draw.attrib_first = uint32_t(batch.attribs.size());
    draw.attrib_count = ac;
    if (ac > 0 && vertices.attribs) batch.attribs.insert(batch.attribs.end(), vertices.attribs, vertices.attribs + ac);
    draw.index_buffer = geometry.index_buffer;
    draw.index32 = geometry.index32;
    draw.topology = geometry.topology;
    draw.index_count = geometry.index_count;
    draw.instance_count = geometry.instance_count;
    draw.first_index = geometry.first_index;
    draw.base_vertex = geometry.base_vertex;
}

void submit_legacy_prepass(const PreparedPass& base, PreparedPass&& final, const gfx::DrawCall& geometry) {
    legacy_prepass_begin_depth();
    submit_pass(base, geometry);
    batch.reset_dedup();
    gfx::DrawCall resolved;
    if (geometry.vertex_source) {
        resolved = geometry;
        if (!resolved.resolve_vertices(final.programs.vs)) return;
    }
    const auto& vertices = geometry.vertex_source ? resolved : geometry;
    FinalDraw& draw = batch.finals.emplace_back();
    if (vertices.uniform_buffers) draw.uniforms = std::make_unique<SavedUniformBuffer>(*vertices.uniform_buffers);
    g_legacy_prepass_has_finals = true;
    draw.vs = final.programs.vs;
    draw.ps = final.programs.ps;
    draw.state = final.state;
    const uint32_t data_base = uint32_t(batch.cb_data.size());
    if (!final.data.empty()) {
        batch.cb_data.insert(batch.cb_data.end(), final.data.begin(), final.data.end());
    }
    draw.cb_first = uint32_t(batch.cbs.size());
    draw.cb_count = uint32_t(final.constants.size());
    for (const auto& c : final.constants) {
        batch.cbs.push_back({c.stage, c.slot, data_base + uint32_t(c.offset), uint32_t(c.size), 0, true});
    }
    draw.tex_first = uint32_t(batch.textures.size());
    draw.tex_count = uint32_t(final.textures.size());
    if (!final.textures.empty()) batch.textures.insert(batch.textures.end(), final.textures.begin(), final.textures.end());
    draw.smp_first = uint32_t(batch.samplers.size());
    draw.smp_count = uint32_t(final.samplers.size());
    if (!final.samplers.empty()) batch.samplers.insert(batch.samplers.end(), final.samplers.begin(), final.samplers.end());
    const uint32_t sc = uint32_t(std::clamp(vertices.stream_count, 0, 16));
    const uint32_t ac = uint32_t(std::clamp(vertices.attrib_count, 0, 16));
    draw.stream_first = uint32_t(batch.streams.size());
    draw.stream_count = sc;
    if (sc > 0) batch.streams.insert(batch.streams.end(), vertices.streams, vertices.streams + sc);
    draw.attrib_first = uint32_t(batch.attribs.size());
    draw.attrib_count = ac;
    if (ac > 0 && vertices.attribs) batch.attribs.insert(batch.attribs.end(), vertices.attribs, vertices.attribs + ac);
    draw.index_buffer = geometry.index_buffer;
    draw.index32 = geometry.index32;
    draw.topology = geometry.topology;
    draw.index_count = geometry.index_count;
    draw.instance_count = geometry.instance_count;
    draw.first_index = geometry.first_index;
    draw.base_vertex = geometry.base_vertex;
}

}  // namespace radical::render::detail

namespace radical::render {
void flush_legacy_prepass() { detail::legacy_prepass_flush_impl(); }
}  // namespace radical::render
