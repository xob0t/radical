#include "gfx/gxm/shader_cache.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string_view>
#include <tuple>

namespace radical::gfx::gxm {

const char* const kClearVertexCg = R"(
void main(float2 position : POSITION, uniform float depth, out float4 out_position : POSITION) {
    out_position = float4(position, depth, 1.0);
}
)";

const char* const kClearFragmentCg = R"(
float4 main(uniform float4 color) : COLOR { return color; }
)";

const char* const kLegacyPrepassVertexCg = R"(
void main(float2 p : POSITION, out float4 o_pos : POSITION, out float2 o_uv : TEXCOORD0) {
    o_pos = float4(p, 0.0, 1.0);
    o_uv = p * float2(0.5, -0.5) + 0.5;
}
)";

// Minimal viewport-aligned normals copy (1 sampler, 3 uniforms, zero lighting/shadow math).
const char* const kLegacyPrepassCopyFragmentCg = R"(
uniform sampler2D normals;
uniform float4 invTargetAndPoint; // x: 1/targetW, y: 1/targetH
uniform float4 viewport;
uniform float4 passMeta;          // z: flip

half4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 pixel = uv * viewport.zw;
    if (passMeta.z > 0.5) pixel.y = viewport.w - pixel.y;
    float2 targetUv = (floor(pixel + viewport.xy) + 0.5) * invTargetAndPoint.xy;
    return (half4)tex2D(normals, targetUv);
}
)";

// Unshadowed single-light resolve: 2 samplers (normals + depths), zero shadow map samplers/branches.
// Uses f1tex2D(depths, ...) because SGX543's TPU delivers X8U24_SD depth as 1-component F32;
// untyped tex2D() emits a U8N4 unpack on real Vita hardware and reads mantissa garbage.
const char* const kLegacyPrepassUnshadowedFragmentCg = R"(
uniform sampler2D normals;
uniform sampler2D depths;

uniform float4 clipToWorld[4];
uniform float4 invTargetAndPoint; // x: 1/targetW, y: 1/targetH
uniform float4 eye;
uniform float4 viewport;
uniform float4 luminance;
uniform float4 passMeta;          // y: hdr, z: flip, w: haveDepth
uniform float4 lightSource;
uniform float4 lightColor;
uniform float4 lightCone;

float4 mulPos(float4 c0, float4 c1, float4 c2, float4 c3, float3 v) {
    return c0 * v.x + c1 * v.y + c2 * v.z + c3;
}

half4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 flipUv = float2(uv.x, passMeta.z > 0.5 ? 1.0 - uv.y : uv.y);
    float2 targetUv = (floor(flipUv * viewport.zw + viewport.xy) + 0.5) * invTargetAndPoint.xy;
    half4 ns = (half4)tex2D(normals, targetUv);
    half4 sum = half4(half(0.0), half(0.0), half(0.0), half(0.0));
    if (dot(ns.rgb, ns.rgb) > half(0.0)) {
        half3 nraw = ns.xyz * half(2.0) - half(1.0);
        half3 n = nraw * rsqrt(max(dot(nraw, nraw), half(1e-4)));
        float2 ndc = flipUv * float2(2.0, -2.0) + float2(-1.0, 1.0);
        bool haveDepth = passMeta.w > 0.5;
        float z = haveDepth ? f1tex2D(depths, targetUv) : 1.0;
        float4 h = mulPos(clipToWorld[0], clipToWorld[1], clipToWorld[2], clipToWorld[3], float3(ndc, z));
        float3 world = h.xyz * (1.0 / h.w);
        float3 viewVec = eye.xyz - world;
        half3 view = (half3)(viewVec * rsqrt(max(dot(viewVec, viewVec), 1e-12)));

        float3 l = lightSource.xyz;
        float atten = 1.0;
        bool active = true;
        if (lightSource.w > 0.0) {
            if (!haveDepth) {
                active = false;
            } else {
                l -= world;
                float d2 = dot(l, l) * lightSource.w;
                if (d2 >= 1.0) {
                    active = false;
                } else {
                    atten = saturate((1.0 - d2) * 2.7777778) / (1.0 + 25.0 * d2);
                    if (lightCone.w > 0.0) {
                        float axial = dot(-l, lightCone.xyz);
                        if (axial <= 0.0) {
                            active = false;
                        } else {
                            float radius = length(l + axial * lightCone.xyz) * lightCone.w / axial;
                            if (radius >= 1.0) {
                                active = false;
                            } else {
                                float t = saturate((1.025 - radius) * 2.5);
                                atten *= t * t * t * (10.0 + t * (6.0 * t - 15.0));
                            }
                        }
                    }
                    l *= rsqrt(max(dot(l, l), 1e-12));
                }
            }
        }
        if (active) {
            half3 lh = (half3)l;
            half nl = saturate(dot(n, lh));
            half3 hv = view + lh;
            float nh = saturate(float(dot(n, hv * rsqrt(max(dot(hv, hv), half(1e-4))))));
            float spec = nh > 0.0 ? pow(nh, max(1e-4, float(ns.a) * 128.0)) : 0.0;
            half3 color = (half3)lightColor.rgb;
            half att = (half)atten;
            sum = half4(color * (nl * att), dot(color, (half3)luminance.xyz) * (half)(spec * atten));
        }
    }
    return passMeta.y > 0.5 ? sum : exp2(-sum);
}
)";

// Shadowed single-light resolve: samples camera depth (X8U24_SD) and shadow maps (F32_R) via
// f1tex2D(...) so real SGX543 TPU fetches 1-component F32 directly without U8N4 unpacking.
const char* const kLegacyPrepassFragmentCg = R"(
uniform sampler2D normals;
uniform sampler2D depths;
uniform sampler2D shadowMap;
uniform sampler2D spotMap;
uniform sampler2D pointMap;

uniform float4 clipToWorld[4];
uniform float4 cascadeW2C[16];
uniform float4 cascadeBias[4];
uniform float4 cascadeSplit[4];
uniform float4 spotW2C[4];
uniform float4 spotBias;
uniform float4 pointShadow;
uniform float4 cascadeFade;
uniform float4 shadowMeta;        // x: tiles, y: stable, z: pointSize, w: 0
uniform float4 invMapSizes;       // x: 1/dirW, y: 1/dirH, z: 1/spotW, w: 1/spotH
uniform float4 invTargetAndPoint; // x: 1/targetW, y: 1/targetH, z: 1/pointW, w: 1/pointH
uniform float4 eye;
uniform float4 viewport;
uniform float4 luminance;
uniform float4 passMeta;          // x: unused (reserved), y: hdr, z: flip, w: haveDepth
uniform float4 lightSource;
uniform float4 lightColor;
uniform float4 lightCone;

float4 mulPos(float4 c0, float4 c1, float4 c2, float4 c3, float3 v) {
    return c0 * v.x + c1 * v.y + c2 * v.z + c3;
}

float shadowCoverage(sampler2D map, float4 clip, float4 bias, float2 invSize, float tiled, float2 tileOff) {
    float cov = 0.0;
    if (clip.w > 0.0 && clip.z >= 0.0 && clip.z <= clip.w) {
        float invW = 1.0 / clip.w;
        float2 uv = clip.xy * invW * float2(0.5, -0.5) + 0.5;
        if (uv.x >= 0.0 && uv.y >= 0.0 && uv.x < 1.0 && uv.y < 1.0) {
            float z = clip.z * invW;
            float2 texel = uv * bias.z;
            if (tiled > 0.5) {
                texel = clamp(texel, float2(0.5, 0.5), float2(bias.z - 0.5, bias.z - 0.5)) + tileOff * bias.z;
            }
            if (bias.w == 0.0) {
                cov = f1tex2D(map, (floor(texel) + 0.5) * invSize) > z ? 1.0 : 0.0;
            } else {
                texel -= 0.5;
                float2 p = floor(texel);
                float2 f = frac(texel);
                float2 uv0 = (p + 0.5) * invSize;
                float c00 = f1tex2D(map, uv0) > z ? 1.0 : 0.0;
                float c10 = f1tex2D(map, uv0 + float2(invSize.x, 0.0)) > z ? 1.0 : 0.0;
                float c01 = f1tex2D(map, uv0 + float2(0.0, invSize.y)) > z ? 1.0 : 0.0;
                float c11 = f1tex2D(map, uv0 + invSize) > z ? 1.0 : 0.0;
                cov = lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
            }
        }
    }
    return cov;
}

float pointShadowCoverage(sampler2D map, float3 world, float3 lightPos, float4 params, float2 invSize, float slot) {
    float3 d = world - lightPos;
    float3 ad = abs(d);
    float face;
    float3 local;
    if (ad.x >= ad.y && ad.x >= ad.z) {
        if (d.x >= 0.0) { face = 0.0; local = float3(-d.z, d.y,  d.x); }
        else            { face = 1.0; local = float3( d.z, d.y, -d.x); }
    } else if (ad.y >= ad.z) {
        if (d.y >= 0.0) { face = 2.0; local = float3( d.x, -d.z,  d.y); }
        else            { face = 3.0; local = float3( d.x,  d.z, -d.y); }
    } else {
        if (d.z >= 0.0) { face = 4.0; local = float3( d.x, d.y,  d.z); }
        else            { face = 5.0; local = float3(-d.x, d.y, -d.z); }
    }
    float cov = 0.0;
    if (local.z > 0.0) {
        float biased = max(1e-5, local.z - params.z) * 0.97;
        float z = params.x / biased + params.y;
        if (z >= 0.0 && z <= 1.0) {
            float2 uv = local.xy * (0.5 / local.z) + 0.5;
            float fsize = shadowMeta.z;
            float2 origin = float2(face, slot) * fsize;
            float2 maxT = float2(fsize - 1.0, fsize - 1.0);
            if (params.w == 0.0) {
                float2 t = clamp(floor(uv * fsize), float2(0.0, 0.0), maxT);
                cov = f1tex2D(map, (origin + t + 0.5) * invSize) > z ? 1.0 : 0.0;
            } else {
                float2 texel = clamp(uv * fsize, float2(0.5, 0.5), float2(fsize - 0.5, fsize - 0.5)) - 0.5;
                float2 p = floor(texel);
                float2 f = frac(texel);
                float2 uv0 = (origin + p + 0.5) * invSize;
                float2 uv1 = (origin + min(p + 1.0, maxT) + 0.5) * invSize;
                float c00 = f1tex2D(map, uv0) > z ? 1.0 : 0.0;
                float c10 = f1tex2D(map, float2(uv1.x, uv0.y)) > z ? 1.0 : 0.0;
                float c01 = f1tex2D(map, float2(uv0.x, uv1.y)) > z ? 1.0 : 0.0;
                float c11 = f1tex2D(map, uv1) > z ? 1.0 : 0.0;
                cov = lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
            }
        }
    }
    return cov;
}

half4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 flipUv = float2(uv.x, passMeta.z > 0.5 ? 1.0 - uv.y : uv.y);
    float2 targetUv = (floor(flipUv * viewport.zw + viewport.xy) + 0.5) * invTargetAndPoint.xy;
    half4 ns = (half4)tex2D(normals, targetUv);
    half4 sum = half4(half(0.0), half(0.0), half(0.0), half(0.0));
    if (dot(ns.rgb, ns.rgb) > half(0.0)) {
        half3 nraw = ns.xyz * half(2.0) - half(1.0);
        half3 n = nraw * rsqrt(max(dot(nraw, nraw), half(1e-4)));
        float2 ndc = flipUv * float2(2.0, -2.0) + float2(-1.0, 1.0);
        bool haveDepth = passMeta.w > 0.5;
        float z = haveDepth ? f1tex2D(depths, targetUv) : 1.0;
        float4 h = mulPos(clipToWorld[0], clipToWorld[1], clipToWorld[2], clipToWorld[3], float3(ndc, z));
        float3 world = h.xyz * (1.0 / h.w);
        float3 viewVec = eye.xyz - world;
        float viewDist2 = max(dot(viewVec, viewVec), 1e-12);
        float invViewDist = rsqrt(viewDist2);
        half3 view = (half3)(viewVec * invViewDist);

        float3 l = lightSource.xyz;
        float atten = 1.0;
        bool active = true;
        if (lightSource.w > 0.0) {
            if (!haveDepth) {
                active = false;
            } else {
                l -= world;
                float d2 = dot(l, l) * lightSource.w;
                if (d2 >= 1.0) {
                    active = false;
                } else {
                    atten = saturate((1.0 - d2) * 2.7777778) / (1.0 + 25.0 * d2);
                    if (lightCone.w > 0.0) {
                        float axial = dot(-l, lightCone.xyz);
                        if (axial <= 0.0) {
                            active = false;
                        } else {
                            float radius = length(l + axial * lightCone.xyz) * lightCone.w / axial;
                            if (radius >= 1.0) {
                                active = false;
                            } else {
                                float t = saturate((1.025 - radius) * 2.5);
                                atten *= t * t * t * (10.0 + t * (6.0 * t - 15.0));
                            }
                        }
                    }
                    l *= rsqrt(max(dot(l, l), 1e-12));
                }
            }
        }
        if (active) {
            half3 lh = (half3)l;
            half nl = saturate(dot(n, lh));
            if (haveDepth && lightColor.w > 0.0) {
                float fade = saturate(10.0 - (viewDist2 * invViewDist) * eye.w);
                float cov = 0.0;
                if (lightSource.w == 0.0) {
                    float4 sclip = float4(0.0, 0.0, 0.0, 0.0);
                    float4 sbias = cascadeBias[0];
                    float tiled = 0.0;
                    float2 tileOff = float2(0.0, 0.0);
                    if (shadowMeta.x > 1.5) {
                        tiled = 1.0;
                        bool stable = shadowMeta.y > 0.5;
                        float d = stable ? distance(cascadeFade.xyz, world) + cascadeFade.w
                                         : dot(cascadeFade, float4(world, 1.0));
                        fade = saturate(5.0 - d * (0.5 * eye.w));
                        float3 dc = world - cascadeSplit[0].xyz;
                        float vc = stable ? dot(dc, dc) : dot(cascadeSplit[0].xyz, world);
                        if (vc < cascadeSplit[0].w) {
                            sclip = mulPos(cascadeW2C[0], cascadeW2C[1], cascadeW2C[2], cascadeW2C[3], world);
                            sbias = cascadeBias[0];
                            tileOff = float2(0.0, 0.0);
                        } else {
                            dc = world - cascadeSplit[1].xyz;
                            vc = stable ? dot(dc, dc) : dot(cascadeSplit[1].xyz, world);
                            if (vc < cascadeSplit[1].w) {
                                sclip = mulPos(cascadeW2C[4], cascadeW2C[5], cascadeW2C[6], cascadeW2C[7], world);
                                sbias = cascadeBias[1];
                                tileOff = float2(1.0, 0.0);
                            } else if (shadowMeta.x > 2.5) {
                                dc = world - cascadeSplit[2].xyz;
                                vc = stable ? dot(dc, dc) : dot(cascadeSplit[2].xyz, world);
                                if (vc < cascadeSplit[2].w) {
                                    sclip = mulPos(cascadeW2C[8], cascadeW2C[9], cascadeW2C[10], cascadeW2C[11], world);
                                    sbias = cascadeBias[2];
                                    tileOff = float2(0.0, 1.0);
                                } else if (shadowMeta.x > 3.5) {
                                    dc = world - cascadeSplit[3].xyz;
                                    vc = stable ? dot(dc, dc) : dot(cascadeSplit[3].xyz, world);
                                    if (vc < cascadeSplit[3].w) {
                                        sclip = mulPos(cascadeW2C[12], cascadeW2C[13], cascadeW2C[14], cascadeW2C[15], world);
                                        sbias = cascadeBias[3];
                                        tileOff = float2(1.0, 1.0);
                                    } else {
                                        fade = 0.0;
                                    }
                                } else {
                                    fade = 0.0;
                                }
                            } else {
                                fade = 0.0;
                            }
                        }
                    } else {
                        sclip = mulPos(cascadeW2C[0], cascadeW2C[1], cascadeW2C[2], cascadeW2C[3], world);
                    }
                    if (fade > 0.0) {
                        cov = shadowCoverage(shadowMap, sclip, sbias, invMapSizes.xy, tiled, tileOff);
                    }
                } else if (lightCone.w > 0.0) {
                    float4 sclip = mulPos(spotW2C[0], spotW2C[1], spotW2C[2], spotW2C[3], world);
                    cov = shadowCoverage(spotMap, sclip, spotBias, invMapSizes.zw, 0.0, float2(0.0, 0.0));
                } else {
                    float slot = clamp(floor(lightCone.x + 0.5), 0.0, 7.0);
                    cov = pointShadowCoverage(pointMap, world, lightSource.xyz,
                                              pointShadow, invTargetAndPoint.zw, slot);
                }
                atten *= 1.0 - lightColor.w * fade * cov;
            }
            half3 hv = view + lh;
            float nh = saturate(float(dot(n, hv * rsqrt(max(dot(hv, hv), half(1e-4))))));
            float spec = nh > 0.0 ? pow(nh, max(1e-4, float(ns.a) * 128.0)) : 0.0;
            half3 color = (half3)lightColor.rgb;
            half att = (half)atten;
            sum = half4(color * (nl * att), dot(color, (half3)luminance.xyz) * (half)(spec * atten));
        }
    }
    return passMeta.y > 0.5 ? sum : exp2(-sum);
}
)";

#define RADICAL_GXM_SHADOW_CASTER_COMMON R"(
uniform float4 objectToWorld[4];
uniform float4 worldToObject[4];
uniform float4 worldToClip[4];
uniform float4 lightPos;
uniform float4 lightFwd;
uniform float4 shadowBias;

float4 casterPos(float3 position, float3 normal) {
    float4 clipPos;
    if (shadowBias.w > 0.5) {
        clipPos = worldToClip[0] * position.x + worldToClip[1] * position.y +
                  worldToClip[2] * position.z + worldToClip[3];
    } else {
        float3 wPos = (objectToWorld[0] * position.x + objectToWorld[1] * position.y +
                       objectToWorld[2] * position.z + objectToWorld[3]).xyz;
        if (shadowBias.z != 0.0) {
            float3 wNormal = float3(dot(normal, worldToObject[0].xyz),
                                    dot(normal, worldToObject[1].xyz),
                                    dot(normal, worldToObject[2].xyz));
            float n2 = dot(wNormal, wNormal);
            if (n2 > 1e-12) {
                wNormal *= rsqrt(n2);
                float3 toLight = lightPos.xyz - wPos * lightPos.w;
                float l2 = dot(toLight, toLight);
                if (l2 > 1e-12) {
                    float shadowCos = dot(wNormal, toLight * rsqrt(l2));
                    float shadowSine = sqrt(saturate(1.0 - shadowCos * shadowCos));
                    float scale = lightPos.w > 0.0 ? max(dot(wPos - lightPos.xyz, lightFwd.xyz), 0.0) : 1.0;
                    wPos -= wNormal * (shadowBias.z * scale * shadowSine);
                }
            }
        }
        clipPos = worldToClip[0] * wPos.x + worldToClip[1] * wPos.y +
                  worldToClip[2] * wPos.z + worldToClip[3];
    }
    if (shadowBias.x < 0.0 && clipPos.w > 0.0)
        clipPos.z += max(-1.0, shadowBias.x / clipPos.w);
    float clamped = min(clipPos.z, clipPos.w);
    clipPos.z = lerp(clipPos.z, clamped, shadowBias.y);
    return clipPos;
}
)"

const char* const kLegacyShadowCasterVertexCg = RADICAL_GXM_SHADOW_CASTER_COMMON R"(
void main(float3 position : POSITION, float3 normal : NORMAL, out float4 o_pos : POSITION) {
    o_pos = casterPos(position, normal);
}
)";

const char* const kLegacyShadowDepthFragmentCg = R"(
half4 main() : COLOR {
    return half4(half(0.0), half(0.0), half(0.0), half(0.0));
}
)";

const char* const kLegacyShadowCutoutVertexCg = RADICAL_GXM_SHADOW_CASTER_COMMON R"(
uniform float4 cutoutSt;
void main(float3 position : POSITION, float3 normal : NORMAL, float2 texcoord : TEXCOORD0,
          out float4 o_pos : POSITION, out float2 o_uv : TEXCOORD0) {
    o_uv = texcoord * cutoutSt.xy + cutoutSt.zw;
    o_pos = casterPos(position, normal);
}
)";
#undef RADICAL_GXM_SHADOW_CASTER_COMMON

const char* const kLegacyShadowCutoutFragmentCg = R"(
uniform sampler2D mainTex;
uniform float4 cutoutParams;
half4 main(float2 uv : TEXCOORD0) : COLOR {
    clip((half)tex2D(mainTex, uv).a * (half)cutoutParams.x - (half)cutoutParams.y);
    return half4(half(0.0), half(0.0), half(0.0), half(0.0));
}
)";

const CgCompileJob& sprite_grid_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<sprite-grid> fragment";
        j.source = R"(
uniform sampler2D _MainTex;
uniform sampler2D _Grid;
half4 main(float2 uv : TEXCOORD0, half4 color : COLOR0, float2 grid_uv : TEXCOORD1) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv) * color;
    half3 light = (half3)tex2D(_Grid, grid_uv).rgb;
    return half4(c.rgb * c.a * light * half(4), c.a);
}
)";
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& sprite_grid_base_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<sprite-grid-base> fragment";
        j.source = R"(
uniform sampler2D _MainTex;
uniform sampler2D _Grid;
half4 main(float2 uv : TEXCOORD0, half4 color : COLOR0, float2 grid_uv : TEXCOORD1,
           half3 base_light : TEXCOORD2) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv) * color;
    half3 premul = c.rgb * c.a;
    half3 grid = (half3)tex2D(_Grid, grid_uv).rgb;
    return half4(saturate(premul * base_light) + saturate(premul * (grid * half(4.0))), c.a);
}
)";
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& sprite_alpha_job() {
    // Only the alpha channel is enabled. Keep the base pass's full half4 sample and tint multiply.
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<sprite-alpha> fragment";
        j.source = R"(
uniform sampler2D _MainTex;
half4 main(float2 uv : TEXCOORD0, half4 color : COLOR0) : COLOR {
    return (half4)tex2D(_MainTex, uv) * color;
}
)";
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_prepass_vertex_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Vertex;
        j.label = "<legacy-prepass> vertex";
        j.source = kLegacyPrepassVertexCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_prepass_fragment_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<legacy-prepass> fragment";
        j.source = kLegacyPrepassFragmentCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_prepass_copy_fragment_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<legacy-prepass-copy> fragment";
        j.source = kLegacyPrepassCopyFragmentCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_prepass_unshadowed_fragment_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<legacy-prepass-unshadowed> fragment";
        j.source = kLegacyPrepassUnshadowedFragmentCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_shadow_caster_vertex_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Vertex;
        j.label = "<legacy-shadow-caster> vertex";
        j.source = kLegacyShadowCasterVertexCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_shadow_depth_fragment_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<legacy-shadow-depth> fragment";
        j.source = kLegacyShadowDepthFragmentCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_shadow_cutout_vertex_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Vertex;
        j.label = "<legacy-shadow-cutout> vertex";
        j.source = kLegacyShadowCutoutVertexCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

const CgCompileJob& legacy_shadow_cutout_fragment_job() {
    static const CgCompileJob job = [] {
        CgCompileJob j;
        j.stage = Stage::Fragment;
        j.label = "<legacy-shadow-cutout> fragment";
        j.source = kLegacyShadowCutoutFragmentCg;
        j.key = cache_key(j.stage, j.source, j.defines);
        return j;
    }();
    return job;
}

namespace {

constexpr uint64_t kFnvBasis = 1469598103934665603ull;
constexpr char kJobsMagic[4] = {'R', 'C', 'G', 'J'};
constexpr uint32_t kJobsVersion = 1;
constexpr uint32_t kMaxJobs = 65536;
constexpr uint32_t kMaxJobString = 1 << 20;
constexpr uint32_t kMaxJobDefines = 1024;
constexpr char kPackMagic[4] = {'R', 'G', 'X', 'P'};
constexpr uint32_t kPackVersion = 1;
constexpr uint32_t kMaxPackEntries = 65536;

uint64_t fnv1a(uint64_t h, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
}

void put64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; i++) v.push_back(uint8_t(x >> (8 * i)));
}

uint32_t get32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

uint64_t get64(const uint8_t* p) { return uint64_t(get32(p)) | uint64_t(get32(p + 4)) << 32; }

void put_str(std::vector<uint8_t>& v, const std::string& s) {
    put32(v, uint32_t(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

bool get_str(const uint8_t* d, size_t n, size_t& pos, uint32_t limit, std::string& out) {
    if (pos + 4 > n) return false;
    const uint32_t len = get32(d + pos);
    pos += 4;
    if (len > limit || pos + len > n) return false;
    out.assign(reinterpret_cast<const char*>(d + pos), len);
    pos += len;
    return true;
}

}  // namespace

std::string compile_options_text() {
    char t[160];
    std::snprintf(t, sizeof t, "entry=%s fx=%d O%d fastmath=%d fastprecision=%d fastint=%d W%d locale=en", kCompileEntry,
                  kCompileUseFx, kCompileOptimizationLevel, kCompileFastmath, kCompileFastprecision, kCompileFastint,
                  kCompileWarningLevel);
    return t;
}

uint64_t cache_key(Stage stage, const std::string& source, const std::vector<std::string>& defines) {
    uint64_t h = kFnvBasis;
    h = fnv1a(h, &kCacheSchema, sizeof kCacheSchema);
    const std::string opts = compile_options_text();
    h = fnv1a(h, opts.c_str(), opts.size() + 1);
    const char* profile = stage == Stage::Vertex ? "sce_vp_psp2" : "sce_fp_psp2";
    h = fnv1a(h, profile, std::strlen(profile) + 1);
    const uint32_t n = uint32_t(source.size());
    h = fnv1a(h, &n, sizeof n);
    h = fnv1a(h, source.data(), source.size());
    for (const std::string& d : defines) h = fnv1a(h, d.c_str(), d.size() + 1);
    return h;
}

std::string cache_filename(uint64_t key) {
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.gxp", (unsigned long long)key);
    return name;
}

std::vector<uint8_t> wrap_entry(uint64_t key, const std::string& identity, const std::vector<uint8_t>& gxp) {
    std::vector<uint8_t> f(kCacheMagic, kCacheMagic + 4);
    put32(f, kCacheSchema);
    put64(f, key);
    put32(f, uint32_t(identity.size()));
    f.insert(f.end(), identity.begin(), identity.end());
    put32(f, uint32_t(gxp.size()));
    put64(f, fnv1a(kFnvBasis, gxp.data(), gxp.size()));
    f.insert(f.end(), gxp.begin(), gxp.end());
    return f;
}

bool unwrap_entry(const std::vector<uint8_t>& f, uint64_t key, const std::string& identity, bool check_identity,
                  std::vector<uint8_t>& gxp, std::string& why) {
    if (f.size() < 20 || std::memcmp(f.data(), kCacheMagic, 4) != 0) return why = "not a cache entry", false;
    if (get32(&f[4]) != kCacheSchema) return why = "an older cache schema", false;
    if (get64(&f[8]) != key) return why = "another program's key", false;
    const size_t id_len = get32(&f[16]);
    if (id_len > 1024 || f.size() < 20 + id_len + 12) return why = "truncated header", false;
    const std::string made_by(reinterpret_cast<const char*>(&f[20]), id_len);
    const size_t at = 20 + id_len;
    const size_t n = get32(&f[at]);
    const uint64_t sum = get64(&f[at + 4]);
    if (f.size() != at + 12 + n) return why = "truncated or padded GXP", false;
    if (fnv1a(kFnvBasis, &f[at + 12], n) != sum) return why = "checksum mismatch", false;
    // With no compiler installed, or for pre-compiled VPK entries, skip the local module mtime check.
    if (check_identity && !identity.empty() && made_by != identity)
        return why = "made by another compiler (" + made_by + ")", false;
    gxp.assign(f.begin() + ptrdiff_t(at + 12), f.end());
    if (!validate_gxp(gxp.data(), gxp.size(), &why)) {
        gxp.clear();
        return false;
    }
    return true;
}

bool validate_gxp(const uint8_t* d, size_t n, std::string* why) {
    // The layout is SceGxmProgram's as Vita3K reads it (vita3k/gxm/include/gxm/types.h): every
    // offset is in bytes from its own field. 156 bytes of header.
    constexpr size_t kHeader = 156;
    char msg[128];
    auto fail = [&](const char* m) {
        if (why) *why = m;
        return false;
    };
    if (!d || n < kHeader) return fail("shorter than a GXP header");
    if (std::memcmp(d, "GXP\0", 4) != 0) return fail("no GXP magic");
    auto at = [&](size_t off) { return get32(d + off); };
    const size_t size = at(8);
    if (size < kHeader || size > n) {
        // (newlib's printf has no %zu: see core/log.cpp)
        std::snprintf(msg, sizeof msg, "the header says %u bytes, the blob has %u", unsigned(size), unsigned(n));
        return fail(msg);
    }
    // A table of `count` elements of `elem` bytes at the offset stored in `field`.
    auto table = [&](size_t field, uint32_t count, size_t elem, const char* what, uint64_t* start_out = nullptr) {
        if (count == 0) return true;
        const uint64_t start = uint64_t(field) + at(field);
        if (count > 65536 || start < kHeader || start + uint64_t(count) * elem > size) {
            std::snprintf(msg, sizeof msg, "%s (%u x %u bytes at %llu) outside the %u-byte program", what,
                          unsigned(count), unsigned(elem), (unsigned long long)start, unsigned(size));
            return fail(msg);
        }
        if (start_out) *start_out = start;
        return true;
    };
    uint64_t params = 0;
    const uint32_t param_count = at(36);
    if (!table(40, param_count, 16, "the parameter table", &params)) return false;
    for (uint32_t i = 0; i < param_count; i++) {
        const uint64_t p = params + uint64_t(i) * 16;
        const int64_t name = int64_t(p) + int32_t(at(size_t(p)));
        if (name < int64_t(kHeader) || uint64_t(name) >= size || !std::memchr(d + name, 0, size - size_t(name))) {
            std::snprintf(msg, sizeof msg, "parameter %u's name is outside the program", i);
            return fail(msg);
        }
    }
    if (at(44) && !table(44, 1, 32, "the varyings")) return false;
    if (!table(64, at(60), 8, "the primary program")) return false;
    if (!table(72, at(68), 8, "the secondary program")) return false;
    if (!table(116, at(112), 8, "the literals")) return false;
    if (!table(124, at(120), 8, "the uniform buffers")) return false;
    if (!table(132, at(128), 4, "the dependent samplers")) return false;
    if (!table(140, at(136), 4, "the texture-buffer samplers")) return false;
    if (!table(148, at(144), 8, "the parameter containers")) return false;
    return true;
}

std::vector<uint8_t> encode_cg_jobs(const std::vector<CgCompileJob>& jobs) {
    std::vector<uint8_t> out(kJobsMagic, kJobsMagic + 4);
    put32(out, kJobsVersion);
    put32(out, uint32_t(jobs.size()));
    for (const CgCompileJob& j : jobs) {
        put64(out, j.key);
        out.push_back(j.stage == Stage::Vertex ? 0 : 1);
        put_str(out, j.label);
        put_str(out, j.source);
        put32(out, uint32_t(j.defines.size()));
        for (const std::string& d : j.defines) put_str(out, d);
    }
    return out;
}

bool decode_cg_jobs(const uint8_t* data, size_t size, std::vector<CgCompileJob>& out, std::string& why) {
    out.clear();
    if (!data || size < 12 || std::memcmp(data, kJobsMagic, 4) != 0) return why = "bad RCGJ magic", false;
    const uint32_t ver = get32(data + 4);
    if (ver != kJobsVersion) return why = "unsupported RCGJ version", false;
    const uint32_t count = get32(data + 8);
    if (count > kMaxJobs) return why = "too many compile jobs", false;
    size_t pos = 12;
    out.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        if (pos + 9 > size) return why = "truncated job header", false;
        CgCompileJob j;
        j.key = get64(data + pos);
        pos += 8;
        const uint8_t st = data[pos++];
        if (st > 1) return why = "bad shader stage", false;
        j.stage = st == 0 ? Stage::Vertex : Stage::Fragment;
        if (!get_str(data, size, pos, kMaxJobString, j.label)) return why = "bad job label", false;
        if (!get_str(data, size, pos, kMaxJobString, j.source)) return why = "bad job source", false;
        if (pos + 4 > size) return why = "truncated defines count", false;
        const uint32_t ndefs = get32(data + pos);
        pos += 4;
        if (ndefs > kMaxJobDefines) return why = "too many defines", false;
        j.defines.reserve(ndefs);
        for (uint32_t k = 0; k < ndefs; k++) {
            std::string d;
            if (!get_str(data, size, pos, 4096, d)) return why = "bad define string", false;
            j.defines.push_back(std::move(d));
        }
        out.push_back(std::move(j));
    }
    if (pos != size) return why = "trailing bytes in RCGJ bundle", false;
    return true;
}

std::vector<uint8_t> encode_cache_pack(const std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& entries) {
    std::vector<size_t> order(entries.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](size_t a, size_t b) { return entries[a].first < entries[b].first; });
    const size_t header_bytes = 12 + entries.size() * 16;
    size_t total = header_bytes;
    for (size_t idx : order) total += entries[idx].second.size();
    std::vector<uint8_t> out;
    out.reserve(total);
    out.insert(out.end(), kPackMagic, kPackMagic + 4);
    put32(out, kPackVersion);
    put32(out, uint32_t(entries.size()));
    uint32_t off = uint32_t(header_bytes);
    for (size_t idx : order) {
        const uint32_t sz = uint32_t(entries[idx].second.size());
        put64(out, entries[idx].first);
        put32(out, off);
        put32(out, sz);
        off += sz;
    }
    for (size_t idx : order) out.insert(out.end(), entries[idx].second.begin(), entries[idx].second.end());
    return out;
}

bool parse_cache_pack_header(const uint8_t* data, size_t size, uint64_t total_file_size, size_t& index_bytes_out,
                             std::string& why) {
    index_bytes_out = 0;
    if (!data || size < 12 || std::memcmp(data, kPackMagic, 4) != 0) return why = "bad RGXP magic", false;
    const uint32_t ver = get32(data + 4);
    if (ver != kPackVersion) return why = "unsupported RGXP version", false;
    const uint32_t count = get32(data + 8);
    if (count > kMaxPackEntries) return why = "too many RGXP entries", false;
    const uint64_t index_end = 12ull + uint64_t(count) * 16ull;
    if (index_end > total_file_size) return why = "truncated RGXP index", false;
    index_bytes_out = size_t(index_end);
    return true;
}

bool parse_cache_pack_index(const uint8_t* data, size_t size, size_t total_file_size,
                            std::vector<CachePackEntry>& out, std::string& why) {
    out.clear();
    size_t index_end = 0;
    if (!parse_cache_pack_header(data, size, uint64_t(total_file_size), index_end, why)) return false;
    if (index_end > size) return why = "truncated RGXP index", false;
    const uint32_t count = get32(data + 8);
    out.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = data + 12 + size_t(i) * 16;
        CachePackEntry e;
        e.key = get64(p);
        e.offset = get32(p + 8);
        e.size = get32(p + 12);
        if (i > 0 && e.key <= out.back().key) {
            out.clear();
            return why = "unsorted or duplicate RGXP keys", false;
        }
        if (e.offset < index_end || uint64_t(e.offset) + e.size > total_file_size) {
            out.clear();
            return why = "RGXP entry range outside file", false;
        }
        out.push_back(e);
    }
    return true;
}

const CachePackEntry* find_in_cache_pack(const std::vector<CachePackEntry>& index, uint64_t key) {
    auto it = std::lower_bound(index.begin(), index.end(), key,
                               [](const CachePackEntry& e, uint64_t k) { return e.key < k; });
    if (it != index.end() && it->key == key) return &*it;
    return nullptr;
}

namespace {

bool ident_start(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool ident_char(char c) { return ident_start(c) || (c >= '0' && c <= '9'); }

// Keep comments and inactive branches. A false positive only costs an extra compile.
// Join continued lines before checking identifiers and token paste operators.
bool launch_defines(const CgCompileJob& job, std::vector<std::string_view>& used) {
    std::string_view source = job.source;
    std::string joined;
    if (source.find('\\') != source.npos) {
        joined.reserve(source.size());
        for (size_t i = 0; i < source.size(); ++i) {
            if (source[i] != '\\') {
                joined += source[i];
                continue;
            }
            if (source.substr(i, 2) == "\\\n") ++i;
            else if (source.substr(i, 3) == "\\\r\n") i += 2;
            else return false;
        }
        source = joined;
    }
    // These can introduce tokens absent from the original text.
    for (auto token : {"##", "%:", "??", "include", "import"})
        if (source.find(token) != source.npos) return false;
    for (const auto& d : job.defines) {
        if (d.empty() || !ident_start(d.front()) || !std::all_of(d.begin(), d.end(), ident_char))
            return false;  // e.g. NAME=VALUE may itself reference another define
        for (size_t i = source.find(d); i != source.npos; i = source.find(d, i + d.size())) {
            const size_t end = i + d.size();
            if ((!i || !ident_char(source[i - 1])) && (end == source.size() || !ident_char(source[end]))) {
                used.push_back(d);
                break;
            }
        }
    }
    return true;
}

}  // namespace

std::vector<LaunchGroup> group_launch_jobs(const std::vector<CgCompileJob>& jobs) {
    using Key = std::tuple<Stage, std::string_view, std::vector<std::string_view>>;
    std::map<Key, size_t> seen;
    std::vector<LaunchGroup> groups;
    for (unsigned i = 0; i < jobs.size(); ++i) {
        const auto& job = jobs[i];
        size_t group = groups.size();
        std::vector<std::string_view> used;
        if (launch_defines(job, used))
            group = seen.emplace(Key{job.stage, job.source, std::move(used)}, group).first->second;
        if (group == groups.size()) groups.emplace_back();
        groups[group].jobs.push_back(i);
    }
    return groups;
}

void restore_launch_groups(const std::vector<CgCompileJob>& jobs, std::vector<LaunchGroup>& groups,
                           const std::vector<uint8_t>& pack, const std::string& identity) {
    std::vector<CachePackEntry> index;
    std::string why;
    if (!parse_cache_pack_index(pack.data(), pack.size(), pack.size(), index, why)) return;
    std::vector<uint8_t> entry;
    for (auto& group : groups) {
        if (!group.gxp.empty()) continue;
        for (unsigned i : group.jobs) {
            const auto* e = find_in_cache_pack(index, jobs[i].key);
            if (!e) continue;
            entry.assign(pack.begin() + e->offset, pack.begin() + e->offset + e->size);
            if (unwrap_entry(entry, e->key, identity, true, group.gxp, why)) break;
        }
    }
}

bool valid_launch_pack(const std::vector<CgCompileJob>& jobs, const std::vector<uint8_t>& pack,
                       const std::string& identity, std::string& why) {
    std::vector<CachePackEntry> index;
    if (!parse_cache_pack_index(pack.data(), pack.size(), pack.size(), index, why)) return false;
    if (index.size() != jobs.size()) return why = "shader count changed", false;
    std::vector<uint8_t> entry, gxp;
    for (const auto& job : jobs) {
        const auto* e = find_in_cache_pack(index, job.key);
        if (!e) return why = "shader keys changed", false;
        entry.assign(pack.begin() + e->offset, pack.begin() + e->offset + e->size);
        if (!unwrap_entry(entry, job.key, identity, true, gxp, why)) return false;
    }
    return true;
}

}  // namespace radical::gfx::gxm
