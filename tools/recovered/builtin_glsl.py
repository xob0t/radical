"""Clean-room GLSL 450 equivalents of Radical's built-in and internal PS Vita shaders.

Mirrors `runtime/render/builtin_cg.cpp` and `runtime/gfx/gxm/shader_cache.cpp` 1:1 for compiling with
`vita-shaderc` (MIT, zero Sony SDK / `libshacccg.suprx` dependency) while preserving Radical's
exact uniform names, `#ifdef` keyword/HAS_ defines, precision choices, and GXM cache keys.

Global varying location table (shared across all built-in and internal GXM shaders so cross-paired
replay stages such as `<sprite-alpha>`, `<sprite-grid>`, and `<sprite-grid-base>` always match):
  location 0: TEXCOORD0 (uv / texcoord)
  location 1: TEXCOORD1 (world_normal / aux / grid_uv / mask / sdf / screen / uv_stereo)
  location 2: TEXCOORD2 (indirect / to_light / light_coord / mask / lm_uv / ambient)
  location 3: TEXCOORD3 (light_coord / textures / world_normal)
  location 4: COLOR0    (vertex color)
"""

from dataclasses import dataclass
import hashlib
import importlib.util
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]

_VS_HEAD = "#version 450\n"
_FS_HEAD = "#version 450\nprecision highp float;\nprecision highp int;\n"


@dataclass(frozen=True)
class GlslShader:
    source: str
    flags: tuple[str, ...] = ("--relaxed",)
    label: str = ""


def _vs(*parts: str, defines: tuple[str, ...] = ()) -> str:
    prefix = "".join(f"#define {d} 1\n" for d in defines)
    return _VS_HEAD + prefix + "".join(parts)


def _fs(*parts: str, defines: tuple[str, ...] = ()) -> str:
    prefix = "".join(f"#define {d} 1\n" for d in defines)
    return _FS_HEAD + prefix + "".join(parts)


# ---- Shared GLSL 450 pieces --------------------------------------------------------------------------------------

_OBJECT_TO_CLIP = """
#ifdef HAS_glstate_matrix_mvp
uniform vec4 glstate_matrix_mvp[4];
vec4 object_to_clip(vec3 p) {
    vec4 c = glstate_matrix_mvp[0] * p.x;
    c = glstate_matrix_mvp[1] * p.y + c;
    c = glstate_matrix_mvp[2] * p.z + c;
    return c + glstate_matrix_mvp[3];
}
#else
uniform vec4 unity_ObjectToWorld[4];
uniform vec4 unity_MatrixVP[4];
vec4 object_to_clip(vec3 p) {
    vec4 w = unity_ObjectToWorld[0] * p.x;
    w = unity_ObjectToWorld[1] * p.y + w;
    w = unity_ObjectToWorld[2] * p.z + w;
    w = w + unity_ObjectToWorld[3];
    vec4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    return c;
}
#endif
"""

_PIXEL_SIZE = """
#ifdef HAS_glstate_matrix_projection
uniform vec4 glstate_matrix_projection[4];
#endif
#ifdef HAS__ScreenParams
uniform vec4 _ScreenParams;
#endif
vec2 clip_pixel_size(vec4 clip) {
#if defined(HAS_glstate_matrix_projection) && defined(HAS__ScreenParams)
    vec2 s = glstate_matrix_projection[0].xy * _ScreenParams.x + glstate_matrix_projection[1].xy * _ScreenParams.y;
    return clip.w / abs(s);
#else
    return clip.w * vec2(1.0 / 480.0, 1.0 / 272.0);
#endif
}
"""

# ---- Internal GXM shaders (runtime/gfx/gxm/shader_cache.cpp) -----------------------------------------------------

_CLEAR_VS = _vs("""
layout(location = 0) in vec2 position;
uniform float depth;
void main() {
    gl_Position = vec4(position, depth, 1.0);
}
""")

_CLEAR_FS = _fs("""
uniform vec4 color;
layout(location = 0) out vec4 o_color;
void main() {
    o_color = color;
}
""")

_SPRITE_GRID_FS = _fs("""
uniform mediump sampler2D _MainTex;
uniform mediump sampler2D _Grid;
layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 grid_uv;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = texture(_MainTex, uv) * color;
    mediump vec3 light = texture(_Grid, grid_uv).rgb;
    o_color = vec4(c.rgb * c.a * light * 4.0, c.a);
}
""")

_SPRITE_GRID_BASE_FS = _fs("""
uniform mediump sampler2D _MainTex;
uniform mediump sampler2D _Grid;
layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 grid_uv;
layout(location = 2) in mediump vec3 base_light;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = texture(_MainTex, uv) * color;
    mediump vec3 premul = c.rgb * c.a;
    mediump vec3 grid = texture(_Grid, grid_uv).rgb;
    o_color = vec4(clamp(premul * base_light, 0.0, 1.0) + clamp(premul * (grid * 4.0), 0.0, 1.0), c.a);
}
""")

_SPRITE_ALPHA_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 uv;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    o_color = texture(_MainTex, uv) * color;
}
""")

_LEGACY_PREPASS_VS = _vs("""
layout(location = 0) in vec2 position;
layout(location = 0) out vec2 o_uv;
void main() {
    gl_Position = vec4(position, 0.0, 1.0);
    o_uv = position * vec2(0.5, -0.5) + 0.5;
}
""")

_LEGACY_PREPASS_COPY_FS = _fs("""
uniform mediump sampler2D normals;
uniform vec4 invTargetAndPoint;
uniform vec4 viewport;
uniform vec4 passMeta;
layout(location = 0) in vec2 uv;
layout(location = 0) out mediump vec4 o_color;
void main() {
    vec2 pixel = uv * viewport.zw;
    if (passMeta.z > 0.5) pixel.y = viewport.w - pixel.y;
    vec2 targetUv = (floor(pixel + viewport.xy) + 0.5) * invTargetAndPoint.xy;
    o_color = textureLod(normals, targetUv, 0.0);
}
""")

_LEGACY_PREPASS_UNSHADOWED_FS = _fs("""
uniform highp sampler2D normals;
uniform highp sampler2D depths;
uniform vec4 clipToWorld[4];
uniform vec4 invTargetAndPoint;
uniform vec4 eye;
uniform vec4 viewport;
uniform vec4 luminance;
uniform vec4 passMeta;
uniform vec4 lightSource;
uniform vec4 lightColor;
uniform vec4 lightCone;
layout(location = 0) in vec2 uv;
layout(location = 0) out mediump vec4 o_color;

vec4 mulPos(vec4 c0, vec4 c1, vec4 c2, vec4 c3, vec3 v) {
    return c0 * v.x + c1 * v.y + c2 * v.z + c3;
}

void main() {
    vec2 flipUv = vec2(uv.x, passMeta.z > 0.5 ? 1.0 - uv.y : uv.y);
    vec2 targetUv = (floor(flipUv * viewport.zw + viewport.xy) + 0.5) * invTargetAndPoint.xy;
    mediump vec4 ns = textureLod(normals, targetUv, 0.0);
    mediump vec4 sum = vec4(0.0);
    if (dot(ns.rgb, ns.rgb) > 0.0) {
        mediump vec3 nraw = ns.xyz * 2.0 - 1.0;
        mediump vec3 n = nraw * inversesqrt(max(dot(nraw, nraw), 1e-4));
        vec2 ndc = flipUv * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
        bool haveDepth = passMeta.w > 0.5;
        float z = haveDepth ? textureLod(depths, targetUv, 0.0).x : 1.0;
        vec4 h = mulPos(clipToWorld[0], clipToWorld[1], clipToWorld[2], clipToWorld[3], vec3(ndc, z));
        vec3 world = h.xyz * (1.0 / h.w);
        vec3 viewVec = eye.xyz - world;
        mediump vec3 view = vec3(viewVec * inversesqrt(max(dot(viewVec, viewVec), 1e-12)));

        vec3 l = lightSource.xyz;
        float atten = 1.0;
        bool lightActive = true;
        if (lightSource.w > 0.0) {
            if (!haveDepth) {
                lightActive = false;
            } else {
                l -= world;
                float d2 = dot(l, l) * lightSource.w;
                if (d2 >= 1.0) {
                    lightActive = false;
                } else {
                    atten = clamp((1.0 - d2) * 2.7777778, 0.0, 1.0) / (1.0 + 25.0 * d2);
                    if (lightCone.w > 0.0) {
                        float axial = dot(-l, lightCone.xyz);
                        if (axial <= 0.0) {
                            lightActive = false;
                        } else {
                            float radius = length(l + axial * lightCone.xyz) * lightCone.w / axial;
                            if (radius >= 1.0) {
                                lightActive = false;
                            } else {
                                float t = clamp((1.025 - radius) * 2.5, 0.0, 1.0);
                                atten *= t * t * t * (10.0 + t * (6.0 * t - 15.0));
                            }
                        }
                    }
                    l *= inversesqrt(max(dot(l, l), 1e-12));
                }
            }
        }
        if (lightActive) {
            mediump vec3 lh = l;
            mediump float nl = clamp(dot(n, lh), 0.0, 1.0);
            vec3 hv = vec3(view) + vec3(lh);
            float nh = clamp(dot(vec3(n), hv * inversesqrt(max(dot(hv, hv), 1e-4))), 0.0, 1.0);
            float spec = nh > 0.0 ? pow(nh, max(1e-4, float(ns.a) * 128.0)) : 0.0;
            mediump vec3 color = lightColor.rgb;
            mediump float att = atten;
            sum = vec4(color * (nl * att), dot(color, luminance.xyz) * (spec * atten));
        }
    }
    o_color = passMeta.y > 0.5 ? sum : exp2(-sum);
}
""")

_LEGACY_PREPASS_SHADOWED_FS = _fs("""
uniform highp sampler2D normals;
uniform highp sampler2D depths;
uniform highp sampler2D shadowMap;
uniform highp sampler2D spotMap;
uniform highp sampler2D pointMap;

uniform vec4 clipToWorld[4];
uniform vec4 cascadeW2C[16];
uniform vec4 cascadeBias[4];
uniform vec4 cascadeSplit[4];
uniform vec4 spotW2C[4];
uniform vec4 spotBias;
uniform vec4 pointShadow;
uniform vec4 cascadeFade;
uniform vec4 shadowMeta;
uniform vec4 invMapSizes;
uniform vec4 invTargetAndPoint;
uniform vec4 eye;
uniform vec4 viewport;
uniform vec4 luminance;
uniform vec4 passMeta;
uniform vec4 lightSource;
uniform vec4 lightColor;
uniform vec4 lightCone;
layout(location = 0) in vec2 uv;
layout(location = 0) out mediump vec4 o_color;

vec4 mulPos(vec4 c0, vec4 c1, vec4 c2, vec4 c3, vec3 v) {
    return c0 * v.x + c1 * v.y + c2 * v.z + c3;
}

float shadowCoverage(highp sampler2D map, vec4 clip, vec4 bias, vec2 invSize, float tiled, vec2 tileOff) {
    float cov = 0.0;
    if (clip.w > 0.0 && clip.z >= 0.0 && clip.z <= clip.w) {
        float invW = 1.0 / clip.w;
        vec2 suv = clip.xy * invW * vec2(0.5, -0.5) + 0.5;
        if (suv.x >= 0.0 && suv.y >= 0.0 && suv.x < 1.0 && suv.y < 1.0) {
            float z = clip.z * invW;
            vec2 texel = suv * bias.z;
            if (tiled > 0.5) {
                texel = clamp(texel, vec2(0.5), vec2(bias.z - 0.5)) + tileOff * bias.z;
            }
            if (bias.w == 0.0) {
                cov = textureLod(map, (floor(texel) + 0.5) * invSize, 0.0).x > z ? 1.0 : 0.0;
            } else {
                texel -= 0.5;
                vec2 p = floor(texel);
                vec2 f = fract(texel);
                vec2 uv0 = (p + 0.5) * invSize;
                float c00 = textureLod(map, uv0, 0.0).x > z ? 1.0 : 0.0;
                float c10 = textureLod(map, uv0 + vec2(invSize.x, 0.0), 0.0).x > z ? 1.0 : 0.0;
                float c01 = textureLod(map, uv0 + vec2(0.0, invSize.y), 0.0).x > z ? 1.0 : 0.0;
                float c11 = textureLod(map, uv0 + invSize, 0.0).x > z ? 1.0 : 0.0;
                cov = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
            }
        }
    }
    return cov;
}

float pointShadowCoverage(highp sampler2D map, vec3 world, vec3 lightPos, vec4 params, vec2 invSize, float slot) {
    vec3 d = world - lightPos;
    vec3 ad = abs(d);
    float face;
    vec3 local;
    if (ad.x >= ad.y && ad.x >= ad.z) {
        if (d.x >= 0.0) { face = 0.0; local = vec3(-d.z, d.y,  d.x); }
        else            { face = 1.0; local = vec3( d.z, d.y, -d.x); }
    } else if (ad.y >= ad.z) {
        if (d.y >= 0.0) { face = 2.0; local = vec3( d.x, -d.z,  d.y); }
        else            { face = 3.0; local = vec3( d.x,  d.z, -d.y); }
    } else {
        if (d.z >= 0.0) { face = 4.0; local = vec3( d.x, d.y,  d.z); }
        else            { face = 5.0; local = vec3(-d.x, d.y, -d.z); }
    }
    float cov = 0.0;
    if (local.z > 0.0) {
        float biased = max(1e-5, local.z - params.z) * 0.97;
        float z = params.x / biased + params.y;
        if (z >= 0.0 && z <= 1.0) {
            vec2 suv = local.xy * (0.5 / local.z) + 0.5;
            float fsize = shadowMeta.z;
            vec2 origin = vec2(face, slot) * fsize;
            vec2 maxT = vec2(fsize - 1.0);
            if (params.w == 0.0) {
                vec2 t = clamp(floor(suv * fsize), vec2(0.0), maxT);
                cov = textureLod(map, (origin + t + 0.5) * invSize, 0.0).x > z ? 1.0 : 0.0;
            } else {
                vec2 texel = clamp(suv * fsize, vec2(0.5), vec2(fsize - 0.5)) - 0.5;
                vec2 p = floor(texel);
                vec2 f = fract(texel);
                vec2 uv0 = (origin + p + 0.5) * invSize;
                vec2 uv1 = (origin + min(p + 1.0, maxT) + 0.5) * invSize;
                float c00 = textureLod(map, uv0, 0.0).x > z ? 1.0 : 0.0;
                float c10 = textureLod(map, vec2(uv1.x, uv0.y), 0.0).x > z ? 1.0 : 0.0;
                float c01 = textureLod(map, vec2(uv0.x, uv1.y), 0.0).x > z ? 1.0 : 0.0;
                float c11 = textureLod(map, uv1, 0.0).x > z ? 1.0 : 0.0;
                cov = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
            }
        }
    }
    return cov;
}

void main() {
    vec2 flipUv = vec2(uv.x, passMeta.z > 0.5 ? 1.0 - uv.y : uv.y);
    vec2 targetUv = (floor(flipUv * viewport.zw + viewport.xy) + 0.5) * invTargetAndPoint.xy;
    mediump vec4 ns = textureLod(normals, targetUv, 0.0);
    mediump vec4 sum = vec4(0.0);
    if (dot(ns.rgb, ns.rgb) > 0.0) {
        mediump vec3 nraw = ns.xyz * 2.0 - 1.0;
        mediump vec3 n = nraw * inversesqrt(max(dot(nraw, nraw), 1e-4));
        vec2 ndc = flipUv * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
        bool haveDepth = passMeta.w > 0.5;
        float z = haveDepth ? textureLod(depths, targetUv, 0.0).x : 1.0;
        vec4 h = mulPos(clipToWorld[0], clipToWorld[1], clipToWorld[2], clipToWorld[3], vec3(ndc, z));
        vec3 world = h.xyz * (1.0 / h.w);
        vec3 viewVec = eye.xyz - world;
        float viewDist2 = max(dot(viewVec, viewVec), 1e-12);
        float invViewDist = inversesqrt(viewDist2);
        mediump vec3 view = vec3(viewVec * invViewDist);

        vec3 l = lightSource.xyz;
        float atten = 1.0;
        bool lightActive = true;
        if (lightSource.w > 0.0) {
            if (!haveDepth) {
                lightActive = false;
            } else {
                l -= world;
                float d2 = dot(l, l) * lightSource.w;
                if (d2 >= 1.0) {
                    lightActive = false;
                } else {
                    atten = clamp((1.0 - d2) * 2.7777778, 0.0, 1.0) / (1.0 + 25.0 * d2);
                    if (lightCone.w > 0.0) {
                        float axial = dot(-l, lightCone.xyz);
                        if (axial <= 0.0) {
                            lightActive = false;
                        } else {
                            float radius = length(l + axial * lightCone.xyz) * lightCone.w / axial;
                            if (radius >= 1.0) {
                                lightActive = false;
                            } else {
                                float t = clamp((1.025 - radius) * 2.5, 0.0, 1.0);
                                atten *= t * t * t * (10.0 + t * (6.0 * t - 15.0));
                            }
                        }
                    }
                    l *= inversesqrt(max(dot(l, l), 1e-12));
                }
            }
        }
        if (lightActive) {
            mediump vec3 lh = l;
            mediump float nl = clamp(dot(n, lh), 0.0, 1.0);
            if (haveDepth && lightColor.w > 0.0) {
                float fade = clamp(10.0 - (viewDist2 * invViewDist) * eye.w, 0.0, 1.0);
                float cov = 0.0;
                if (lightSource.w == 0.0) {
                    vec4 sclip = vec4(0.0);
                    vec4 sbias = cascadeBias[0];
                    float tiled = 0.0;
                    vec2 tileOff = vec2(0.0);
                    if (shadowMeta.x > 1.5) {
                        tiled = 1.0;
                        bool stable = shadowMeta.y > 0.5;
                        float d = stable ? distance(cascadeFade.xyz, world) + cascadeFade.w
                                         : dot(cascadeFade, vec4(world, 1.0));
                        fade = clamp(5.0 - d * (0.5 * eye.w), 0.0, 1.0);
                        vec3 dc = world - cascadeSplit[0].xyz;
                        float vc = stable ? dot(dc, dc) : dot(cascadeSplit[0].xyz, world);
                        if (vc < cascadeSplit[0].w) {
                            sclip = mulPos(cascadeW2C[0], cascadeW2C[1], cascadeW2C[2], cascadeW2C[3], world);
                            sbias = cascadeBias[0];
                            tileOff = vec2(0.0, 0.0);
                        } else {
                            dc = world - cascadeSplit[1].xyz;
                            vc = stable ? dot(dc, dc) : dot(cascadeSplit[1].xyz, world);
                            if (vc < cascadeSplit[1].w) {
                                sclip = mulPos(cascadeW2C[4], cascadeW2C[5], cascadeW2C[6], cascadeW2C[7], world);
                                sbias = cascadeBias[1];
                                tileOff = vec2(1.0, 0.0);
                            } else if (shadowMeta.x > 2.5) {
                                dc = world - cascadeSplit[2].xyz;
                                vc = stable ? dot(dc, dc) : dot(cascadeSplit[2].xyz, world);
                                if (vc < cascadeSplit[2].w) {
                                    sclip = mulPos(cascadeW2C[8], cascadeW2C[9], cascadeW2C[10], cascadeW2C[11], world);
                                    sbias = cascadeBias[2];
                                    tileOff = vec2(0.0, 1.0);
                                } else if (shadowMeta.x > 3.5) {
                                    dc = world - cascadeSplit[3].xyz;
                                    vc = stable ? dot(dc, dc) : dot(cascadeSplit[3].xyz, world);
                                    if (vc < cascadeSplit[3].w) {
                                        sclip = mulPos(cascadeW2C[12], cascadeW2C[13], cascadeW2C[14], cascadeW2C[15], world);
                                        sbias = cascadeBias[3];
                                        tileOff = vec2(1.0, 1.0);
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
                    vec4 sclip = mulPos(spotW2C[0], spotW2C[1], spotW2C[2], spotW2C[3], world);
                    cov = shadowCoverage(spotMap, sclip, spotBias, invMapSizes.zw, 0.0, vec2(0.0));
                } else {
                    float slot = clamp(floor(lightCone.x + 0.5), 0.0, 7.0);
                    cov = pointShadowCoverage(pointMap, world, lightSource.xyz,
                                              pointShadow, invTargetAndPoint.zw, slot);
                }
                atten *= 1.0 - lightColor.w * fade * cov;
            }
            vec3 hv = vec3(view) + vec3(lh);
            float nh = clamp(dot(vec3(n), hv * inversesqrt(max(dot(hv, hv), 1e-4))), 0.0, 1.0);
            float spec = nh > 0.0 ? pow(nh, max(1e-4, float(ns.a) * 128.0)) : 0.0;
            mediump vec3 color = lightColor.rgb;
            mediump float att = atten;
            sum = vec4(color * (nl * att), dot(color, luminance.xyz) * (spec * atten));
        }
    }
    o_color = passMeta.y > 0.5 ? sum : exp2(-sum);
}
""")

_SHADOW_CASTER_COMMON = """
uniform vec4 objectToWorld[4];
uniform vec4 worldToObject[4];
uniform vec4 worldToClip[4];
uniform vec4 lightPos;
uniform vec4 lightFwd;
uniform vec4 shadowBias;

vec4 casterPos(vec3 position, vec3 normal) {
    vec4 clipPos;
    if (shadowBias.w > 0.5) {
        clipPos = worldToClip[0] * position.x + worldToClip[1] * position.y +
                  worldToClip[2] * position.z + worldToClip[3];
    } else {
        vec3 wPos = (objectToWorld[0] * position.x + objectToWorld[1] * position.y +
                     objectToWorld[2] * position.z + objectToWorld[3]).xyz;
        if (shadowBias.z != 0.0) {
            vec3 wNormal = vec3(dot(normal, worldToObject[0].xyz),
                                dot(normal, worldToObject[1].xyz),
                                dot(normal, worldToObject[2].xyz));
            float n2 = dot(wNormal, wNormal);
            if (n2 > 1e-12) {
                wNormal *= inversesqrt(n2);
                vec3 toLight = lightPos.xyz - wPos * lightPos.w;
                float l2 = dot(toLight, toLight);
                if (l2 > 1e-12) {
                    float shadowCos = dot(wNormal, toLight * inversesqrt(l2));
                    float shadowSine = sqrt(clamp(1.0 - shadowCos * shadowCos, 0.0, 1.0));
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
    clipPos.z = mix(clipPos.z, clamped, shadowBias.y);
    return clipPos;
}
"""

_LEGACY_SHADOW_CASTER_VS = _vs(_SHADOW_CASTER_COMMON, """
layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
void main() {
    gl_Position = casterPos(position, normal);
}
""")

_LEGACY_SHADOW_DEPTH_FS = _fs("""
layout(location = 0) out mediump vec4 o_color;
void main() {
    o_color = vec4(0.0);
}
""")

_LEGACY_SHADOW_CUTOUT_VS = _vs(_SHADOW_CASTER_COMMON, """
uniform vec4 cutoutSt;
layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 texcoord;
layout(location = 0) out vec2 o_uv;
void main() {
    o_uv = texcoord * cutoutSt.xy + cutoutSt.zw;
    gl_Position = casterPos(position, normal);
}
""")

_LEGACY_SHADOW_CUTOUT_FS = _fs("""
uniform mediump sampler2D mainTex;
uniform mediump vec4 cutoutParams;
layout(location = 0) in vec2 uv;
layout(location = 0) out mediump vec4 o_color;
void main() {
    if (texture(mainTex, uv).a * cutoutParams.x - cutoutParams.y < 0.0) discard;
    o_color = vec4(0.0);
}
""")

# ---- Built-in Unity shaders (runtime/render/builtin_cg.cpp) ------------------------------------------------------

_TEXTURED_VS = _vs("""
uniform vec4 unity_ObjectToWorld[4];
uniform vec4 unity_MatrixVP[4];
#ifdef HAS__MainTex_ST
uniform vec4 _MainTex_ST;
#endif
layout(location = 0) in vec3 position;
layout(location = 1) in vec2 texcoord;
layout(location = 0) out vec2 o_texcoord;
void main() {
    vec4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    vec4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    gl_Position = c;
#ifdef HAS__MainTex_ST
    o_texcoord = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_texcoord = texcoord;
#endif
}
""")

_BLIT_FS = _fs("""
uniform highp sampler2D _MainTex;
#ifdef HAS__Color
uniform vec4 _Color;
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 o_color;
void main() {
#ifdef HAS__Color
    o_color = texture(_MainTex, texcoord) * _Color;
#else
    o_color = texture(_MainTex, texcoord);
#endif
}
""")

_UNLIT_TEXTURE_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 texcoord;
layout(location = 0) out mediump vec4 o_color;
void main() {
    o_color = texture(_MainTex, texcoord);
}
""")

_UNLIT_CUTOUT_FS = _fs("""
uniform mediump sampler2D _MainTex;
#ifdef HAS__Cutoff
uniform mediump float _Cutoff;
#else
#define _Cutoff 0.5
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = texture(_MainTex, texcoord);
    if (c.a - _Cutoff < 0.0) discard;
    o_color = c;
}
""")

_POSITION_VS = _vs("""
uniform vec4 unity_ObjectToWorld[4];
uniform vec4 unity_MatrixVP[4];
layout(location = 0) in vec3 position;
void main() {
    vec4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    vec4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    gl_Position = c;
}
""")

_UNLIT_COLOR_FS = _fs("""
#ifdef HAS__Color
uniform mediump vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
layout(location = 0) out mediump vec4 o_color;
void main() {
    o_color = _Color;
}
""")

_COLORED_VS = _vs("""
uniform vec4 unity_ObjectToWorld[4];
uniform vec4 unity_MatrixVP[4];
#ifdef HAS__Color
uniform vec4 _Color;
#endif
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 color;
layout(location = 4) out vec4 o_color;
void main() {
    vec4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    vec4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    gl_Position = c;
#ifdef HAS__Color
    o_color = color * _Color;
#else
    o_color = color;
#endif
}
""")

_COLORED_FS = _fs("""
layout(location = 4) in vec4 color;
layout(location = 0) out vec4 o_color;
void main() {
    o_color = color;
}
""")

_TINTED_VS_BODY = """
#ifdef HAS__MainTex_ST
uniform vec4 _MainTex_ST;
#endif
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 color;
layout(location = 2) in vec2 texcoord;
layout(location = 0) out vec2 o_texcoord;
layout(location = 4) out vec4 o_color;
void main() {
    gl_Position = object_to_clip(position);
    o_color = color * TINT;
#ifdef HAS__MainTex_ST
    o_texcoord = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_texcoord = texcoord;
#endif
}
"""

_COLOR_TINT = """
#ifdef HAS__Color
uniform vec4 _Color;
#define TINT _Color
#else
#define TINT vec4(1.0, 1.0, 1.0, 1.0)
#endif
"""

_PARTICLE_TINT = """
#ifdef HAS__TintColor
uniform vec4 _TintColor;
#define TINT _TintColor
#else
#define TINT vec4(0.5, 0.5, 0.5, 0.5)
#endif
"""

_NO_TINT = """
#define TINT vec4(1.0, 1.0, 1.0, 1.0)
"""

_GUI_TEXT_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = color;
    c.a *= texture(_MainTex, texcoord).a;
    o_color = c;
}
""")

_PARTICLE_ALPHA_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = 2.0 * color * texture(_MainTex, texcoord);
    c.a = clamp(c.a, 0.0, 1.0);
    o_color = c;
}
""")

_PARTICLE_ADDITIVE_FS = _fs("""
uniform mediump sampler2D _MainTex;
#ifdef HAS__TintColor
uniform mediump vec4 _TintColor;
#else
#define _TintColor vec4(0.5, 0.5, 0.5, 0.5)
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = 2.0 * color * _TintColor * texture(_MainTex, texcoord);
    c.a = clamp(c.a, 0.0, 1.0);
    o_color = c;
}
""")

_TEX_TIMES_COLOR_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    o_color = texture(_MainTex, texcoord) * color;
}
""")

_PARTICLE_PREMUL_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    o_color = color * texture(_MainTex, texcoord) * color.a;
}
""")

_PARTICLE_ADDITIVE_SOFT_FS = _fs("""
uniform mediump sampler2D _MainTex;
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = texture(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    o_color = c;
}
""")

_SPRITE_VS_BODY = """
#ifdef HAS__Color
uniform vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__RendererColor
uniform vec4 _RendererColor;
#else
#define _RendererColor vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Flip
uniform vec2 _Flip;
#else
#define _Flip vec2(1.0, 1.0)
#endif
#if defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
uniform vec4 _ScreenParams;
#endif
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 color;
layout(location = 2) in vec2 texcoord;
layout(location = 0) out vec2 o_texcoord;
layout(location = 4) out vec4 o_color;
void main() {
    vec4 c = object_to_clip(vec3(position.xy * _Flip, position.z));
#if defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
    vec2 half_size = _ScreenParams.xy * 0.5;
    c.xy = round(c.xy / c.w * half_size) / half_size * c.w;
#endif
    gl_Position = c;
    o_color = color * _Color * _RendererColor;
    o_texcoord = texcoord;
}
"""

_SPRITE_FS = _fs("""
uniform mediump sampler2D _MainTex;
#ifdef ETC1_EXTERNAL_ALPHA
uniform mediump sampler2D _AlphaTex;
#ifdef HAS__EnableExternalAlpha
uniform mediump float _EnableExternalAlpha;
#else
#define _EnableExternalAlpha 0.0
#endif
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 t = texture(_MainTex, texcoord);
#ifdef ETC1_EXTERNAL_ALPHA
    t.a = mix(t.a, texture(_AlphaTex, texcoord).r, _EnableExternalAlpha);
#endif
    mediump vec4 c = t * color;
    c.rgb *= c.a;
    o_color = c;
}
""")

_SPRITE_MASK_FS = _fs("""
uniform mediump sampler2D _MainTex;
#ifdef HAS__Color
uniform mediump vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 0.2)
#endif
#ifdef HAS__Cutoff
uniform mediump float _Cutoff;
#else
#define _Cutoff 0.0
#endif
#ifdef ETC1_EXTERNAL_ALPHA
uniform mediump sampler2D _AlphaTex;
#ifdef HAS__EnableExternalAlpha
uniform mediump float _EnableExternalAlpha;
#else
#define _EnableExternalAlpha 0.0
#endif
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 t = texture(_MainTex, texcoord);
#ifdef ETC1_EXTERNAL_ALPHA
    t.a = mix(t.a, texture(_AlphaTex, texcoord).r, _EnableExternalAlpha);
#endif
    if (t.a - _Cutoff < 0.0) discard;
    o_color = _Color;
}
""")

_DIFFUSE_VS_BODY = """
uniform vec4 unity_ObjectToWorld[4];
#ifdef HAS_glstate_matrix_mvp
uniform vec4 glstate_matrix_mvp[4];
#else
uniform vec4 unity_MatrixVP[4];
#endif
#ifdef HAS_unity_WorldToObject
uniform vec4 unity_WorldToObject[4];
#endif
#ifdef HAS__MainTex_ST
uniform vec4 _MainTex_ST;
#endif
#ifdef RADICAL_DIFFUSE_SPRITE
#ifdef HAS__Color
uniform vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__RendererColor
uniform vec4 _RendererColor;
#else
#define _RendererColor vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Flip
uniform vec2 _Flip;
#else
#define _Flip vec2(1.0, 1.0)
#endif
#if defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
uniform vec4 _ScreenParams;
#endif
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
#ifdef HAS__LightMatrix0
uniform vec4 _LightMatrix0[4];
#define RADICAL_VS_WORLD_TO_LIGHT _LightMatrix0
#else
uniform vec4 unity_WorldToLight[4];
#define RADICAL_VS_WORLD_TO_LIGHT unity_WorldToLight
#endif
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
uniform vec4 _WorldSpaceLightPos0;
#endif
#else
#ifdef HAS_unity_SHAr
uniform vec4 unity_SHAr;
uniform vec4 unity_SHAg;
uniform vec4 unity_SHAb;
#endif
#ifdef HAS_unity_SHBr
uniform vec4 unity_SHBr;
uniform vec4 unity_SHBg;
uniform vec4 unity_SHBb;
#endif
#ifdef HAS_unity_SHC
uniform vec4 unity_SHC;
#endif
#if defined(VERTEXLIGHT_ON) && defined(HAS_unity_4LightPosX0)
uniform vec4 unity_4LightPosX0;
uniform vec4 unity_4LightPosY0;
uniform vec4 unity_4LightPosZ0;
uniform vec4 unity_4LightAtten0;
uniform vec4 unity_LightColor[4];
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(RADICAL_SPRITE_GRID)
uniform vec4 _GridST;
uniform vec4 _WorldSpaceLightPos0;
uniform vec4 _LightColor0;
#endif
#endif

layout(location = 0) in vec3 position;
#ifndef RADICAL_DIFFUSE_SPRITE
layout(location = 1) in vec3 normal;
#else
layout(location = 1) in vec4 color;
#endif
layout(location = 2) in vec2 texcoord;

layout(location = 0) out vec2 o_uv;
#ifdef RADICAL_DIFFUSE_SPRITE
layout(location = 4) out vec4 o_color;
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && !defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_SPRITE_GRID)
layout(location = 1) out vec2 o_grid_uv;
#elif !defined(RADICAL_DIFFUSE_ADD) || !defined(RADICAL_DIFFUSE_SPRITE) || (!defined(POINT) && !defined(SPOT))
layout(location = 1) out vec3 o_world_normal;
#else
layout(location = 1) out vec4 o_aux;
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_DIFFUSE_SPRITE) && (defined(POINT) || defined(SPOT))
layout(location = 2) out vec3 o_light_coord;
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
layout(location = 2) out vec3 o_to_light;
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
layout(location = 3) out vec3 o_light_coord;
#endif
#endif
#else
layout(location = 2) out vec3 o_indirect;
#endif

void main() {
#ifdef RADICAL_DIFFUSE_SPRITE
    vec3 p = vec3(position.xy * _Flip, position.z);
    vec3 obj_n = vec3(0.0, 0.0, -1.0);
#else
    vec3 p = position;
    vec3 obj_n = normal;
#endif
    vec4 w = unity_ObjectToWorld[0] * p.x;
    w = unity_ObjectToWorld[1] * p.y + w;
    w = unity_ObjectToWorld[2] * p.z + w;
    w = w + unity_ObjectToWorld[3];
#ifdef HAS_glstate_matrix_mvp
    vec4 c = glstate_matrix_mvp[0] * p.x;
    c = glstate_matrix_mvp[1] * p.y + c;
    c = glstate_matrix_mvp[2] * p.z + c;
    c = c + glstate_matrix_mvp[3];
#else
    vec4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
    vec2 half_size = _ScreenParams.xy * 0.5;
    c.xy = round(c.xy / c.w * half_size) / half_size * c.w;
#endif
    gl_Position = c;
#ifdef HAS__MainTex_ST
    o_uv = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_uv = texcoord;
#endif
#ifdef RADICAL_DIFFUSE_SPRITE
    o_color = color * _Color * _RendererColor;
#endif
#ifdef HAS_unity_WorldToObject
    vec3 wn = vec3(dot(obj_n, unity_WorldToObject[0].xyz),
                   dot(obj_n, unity_WorldToObject[1].xyz),
                   dot(obj_n, unity_WorldToObject[2].xyz));
    wn *= inversesqrt(max(dot(wn, wn), 1e-12));
#else
    vec3 wn = obj_n;
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(POINT)
    float inv_r = length(RADICAL_VS_WORLD_TO_LIGHT[0].xyz);
    o_aux = vec4(dot(wn, _WorldSpaceLightPos0.xyz - w.xyz) * inv_r, 0.0, 0.0, 0.0);
    o_light_coord = RADICAL_VS_WORLD_TO_LIGHT[0].xyz * w.x +
                    RADICAL_VS_WORLD_TO_LIGHT[1].xyz * w.y +
                    RADICAL_VS_WORLD_TO_LIGHT[2].xyz * w.z +
                    RADICAL_VS_WORLD_TO_LIGHT[3].xyz;
#elif defined(RADICAL_DIFFUSE_SPRITE) && defined(SPOT)
    float inv_r = length(vec3(RADICAL_VS_WORLD_TO_LIGHT[0].z,
                              RADICAL_VS_WORLD_TO_LIGHT[1].z,
                              RADICAL_VS_WORLD_TO_LIGHT[2].z));
    vec3 tl = (_WorldSpaceLightPos0.xyz - w.xyz) * inv_r;
    o_aux = vec4(tl, dot(wn, tl));
    o_light_coord = RADICAL_VS_WORLD_TO_LIGHT[0].xyz * w.x +
                    RADICAL_VS_WORLD_TO_LIGHT[1].xyz * w.y +
                    RADICAL_VS_WORLD_TO_LIGHT[2].xyz * w.z +
                    RADICAL_VS_WORLD_TO_LIGHT[3].xyz;
#else
    o_world_normal = wn;
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
    o_to_light = _WorldSpaceLightPos0.xyz - w.xyz;
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
    o_light_coord = RADICAL_VS_WORLD_TO_LIGHT[0].xyz * w.x +
                    RADICAL_VS_WORLD_TO_LIGHT[1].xyz * w.y +
                    RADICAL_VS_WORLD_TO_LIGHT[2].xyz * w.z +
                    RADICAL_VS_WORLD_TO_LIGHT[3].xyz;
#endif
#endif
#else
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(RADICAL_SPRITE_GRID)
    o_grid_uv = c.xy * _GridST.xy + _GridST.zw;
#else
    o_world_normal = wn;
#endif
    vec3 indirect = vec3(0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr) || defined(HAS_unity_SHC)
    vec3 sh_sum = vec3(0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr)
    vec4 n4 = vec4(wn, 1.0);
#endif
#ifdef HAS_unity_SHAr
    sh_sum += vec3(dot(unity_SHAr, n4), dot(unity_SHAg, n4), dot(unity_SHAb, n4));
#endif
#ifdef HAS_unity_SHBr
    vec4 vB = n4.xyzz * n4.yzzx;
    sh_sum += vec3(dot(unity_SHBr, vB), dot(unity_SHBg, vB), dot(unity_SHBb, vB));
#endif
#ifdef HAS_unity_SHC
    sh_sum += unity_SHC.rgb * (wn.x * wn.x - wn.y * wn.y);
#endif
    vec3 sh_lin = max(sh_sum, vec3(1e-6));
    indirect += max(1.055 * pow(sh_lin, vec3(0.416666667)) - 0.055, vec3(0.0));
#endif
#if defined(VERTEXLIGHT_ON) && defined(HAS_unity_4LightPosX0)
    vec4 toX = unity_4LightPosX0 - w.x;
    vec4 toY = unity_4LightPosY0 - w.y;
    vec4 toZ = unity_4LightPosZ0 - w.z;
    vec4 lenSq = max(toX * toX + toY * toY + toZ * toZ, 1e-6);
    vec4 ndl = max(vec4(0.0), toX * wn.x + toY * wn.y + toZ * wn.z) * inversesqrt(lenSq);
    vec4 d2n = lenSq * unity_4LightAtten0 * 0.04;
    vec4 fade = clamp((1.0 - d2n) * 2.7777778, 0.0, 1.0);
    vec4 diff = (ndl * fade) / (1.0 + lenSq * unity_4LightAtten0);
    indirect += unity_LightColor[0].rgb * diff.x + unity_LightColor[1].rgb * diff.y +
                unity_LightColor[2].rgb * diff.z + unity_LightColor[3].rgb * diff.w;
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(RADICAL_SPRITE_GRID)
    o_indirect = _LightColor0.rgb * max(0.0, dot(wn, _WorldSpaceLightPos0.xyz)) + indirect;
#else
    o_indirect = indirect;
#endif
#endif
}
"""

_DIFFUSE_FS_BODY = """
uniform mediump sampler2D _MainTex;
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(ETC1_EXTERNAL_ALPHA)
uniform mediump sampler2D _AlphaTex;
#ifdef HAS__EnableExternalAlpha
uniform mediump float _EnableExternalAlpha;
#else
#define _EnableExternalAlpha 0.0
#endif
#endif
#ifndef RADICAL_DIFFUSE_SPRITE
#ifdef HAS__Color
uniform mediump vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#endif
#if !defined(RADICAL_DIFFUSE_ADD) || (!defined(SPOT) && !defined(POINT) && !defined(POINT_COOKIE))
#ifdef HAS__WorldSpaceLightPos0
uniform vec4 _WorldSpaceLightPos0;
#else
#define _WorldSpaceLightPos0 vec4(0.0, 0.0, 1.0, 0.0)
#endif
#endif
#ifdef HAS__LightColor0
uniform mediump vec4 _LightColor0;
#else
#define _LightColor0 vec4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_SPOT_COOKIE) || defined(DIRECTIONAL_COOKIE)
uniform mediump sampler2D _LightTexture0;
#endif
#if defined(POINT_COOKIE)
uniform mediump sampler2D _LightTextureB0;
#endif
#if defined(SPOT) || defined(POINT)
mediump float analytic_atten(mediump float d2) {
    mediump float hd2 = min(d2, 1.0);
    return clamp((1.0 - hd2) * 2.7777778, 0.0, 1.0) / (1.0 + 25.0 * hd2);
}
#endif
#endif

layout(location = 0) in vec2 uv;
#ifdef RADICAL_DIFFUSE_SPRITE
layout(location = 4) in mediump vec4 color;
#endif
#if !defined(RADICAL_DIFFUSE_ADD) || !defined(RADICAL_DIFFUSE_SPRITE) || (!defined(POINT) && !defined(SPOT))
layout(location = 1) in vec3 world_normal;
#else
layout(location = 1) in vec4 aux;
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_DIFFUSE_SPRITE) && (defined(POINT) || defined(SPOT))
layout(location = 2) in vec3 light_coord;
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
layout(location = 2) in vec3 to_light;
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
layout(location = 3) in vec3 light_coord;
#endif
#endif
#else
layout(location = 2) in mediump vec3 indirect;
#endif
layout(location = 0) out mediump vec4 o_color;

void main() {
    mediump vec4 t = texture(_MainTex, uv);
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(ETC1_EXTERNAL_ALPHA)
    t.a = mix(t.a, texture(_AlphaTex, uv).r, _EnableExternalAlpha);
#endif
#if defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_DIFFUSE_SPRITE) && defined(POINT)
    mediump vec4 c = t * color;
    float d2f = dot(light_coord, light_coord);
    mediump float atten = analytic_atten(min(d2f, 1.0));
    mediump float ndotl = clamp(aux.x * inversesqrt(max(d2f, 1e-12)), 0.0, 1.0);
    mediump vec3 lit = c.rgb * (c.a * ndotl * atten) * _LightColor0.rgb;
    o_color = vec4(lit, c.a);
#elif defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_DIFFUSE_SPRITE) && defined(SPOT) && !defined(RADICAL_SPOT_COOKIE)
    mediump vec4 c = t * color;
    float d2f = dot(light_coord, light_coord);
    mediump float atten = analytic_atten(min(d2f, 1.0));
    float inv_z = 2.0 / max(light_coord.z, 1e-4);
    mediump vec2 cxy = clamp(abs(light_coord.xy * inv_z), 0.0, 1.0);
    mediump float u = clamp((1.0 - dot(cxy, cxy)) * 1.3333333, 0.0, 1.0);
    mediump float cookie = u * u * (3.0 - 2.0 * u) * (light_coord.z > 0.0 ? 1.0 : 0.0);
    mediump float ndotl = clamp(aux.w * inversesqrt(max(dot(aux.xyz, aux.xyz), 1e-12)), 0.0, 1.0);
    mediump vec3 lit = c.rgb * (c.a * ndotl * atten * cookie) * _LightColor0.rgb;
    o_color = vec4(lit, c.a);
#elif defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_DIFFUSE_SPRITE) && defined(RADICAL_SPOT_COOKIE)
    mediump vec4 c = t * color;
    float d2f = dot(light_coord, light_coord);
    vec2 cookie_uv = light_coord.xy / max(light_coord.z, 1e-4) + 0.5;
    mediump float cookie = (light_coord.z > 0.0) ? textureLod(_LightTexture0, cookie_uv, 0.0).a : 0.0;
    mediump float atten = cookie * analytic_atten(min(d2f, 1.0));
    mediump float ndotl = clamp(aux.w * inversesqrt(max(dot(aux.xyz, aux.xyz), 1e-12)), 0.0, 1.0);
    mediump vec3 lit = c.rgb * (c.a * ndotl * atten) * _LightColor0.rgb;
    o_color = vec4(lit, c.a);
#else
#ifdef RADICAL_DIFFUSE_SPRITE
    mediump vec4 c = t * color;
    mediump vec3 albedo = c.rgb * c.a;
    mediump float alpha = c.a;
    mediump vec3 wn = world_normal;
#else
    mediump vec4 c = t * _Color;
    mediump vec3 albedo = c.rgb;
    mediump float alpha = c.a;
    mediump vec3 wn = world_normal * inversesqrt(max(dot(world_normal, world_normal), 1e-12));
#endif
#ifndef RADICAL_DIFFUSE_ADD
    mediump float ndotl = max(0.0, dot(wn, vec3(_WorldSpaceLightPos0.xyz)));
    mediump vec3 lit = albedo * (_LightColor0.rgb * ndotl + indirect);
    o_color = vec4(lit, alpha);
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
    mediump vec3 ldir = to_light * inversesqrt(max(dot(to_light, to_light), 1e-12));
#else
    mediump vec3 ldir = _WorldSpaceLightPos0.xyz *
                        inversesqrt(max(dot(_WorldSpaceLightPos0.xyz, _WorldSpaceLightPos0.xyz), 1e-12));
#endif
#if defined(SPOT) && !defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    mediump float atten = analytic_atten(min(d2f, 1.0));
    float inv_z = 2.0 / max(light_coord.z, 1e-4);
    mediump vec2 cxy = clamp(abs(light_coord.xy * inv_z), 0.0, 1.0);
    mediump float u = clamp((1.0 - dot(cxy, cxy)) * 1.3333333, 0.0, 1.0);
    mediump float cookie = u * u * (3.0 - 2.0 * u) * (light_coord.z > 0.0 ? 1.0 : 0.0);
    atten *= cookie;
#elif defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    vec2 cookie_uv = light_coord.xy / max(light_coord.z, 1e-4) + 0.5;
    mediump float cookie = (light_coord.z > 0.0) ? textureLod(_LightTexture0, cookie_uv, 0.0).a : 0.0;
    mediump float atten = cookie * analytic_atten(min(d2f, 1.0));
#elif defined(POINT)
    float d2f = dot(light_coord, light_coord);
    mediump float atten = analytic_atten(min(d2f, 1.0));
#elif defined(POINT_COOKIE)
    float d2 = dot(light_coord, light_coord);
    mediump float atten = texture(_LightTextureB0, vec2(d2, d2)).a;
#elif defined(DIRECTIONAL_COOKIE)
    mediump float atten = texture(_LightTexture0, light_coord.xy).a;
#else
    mediump float atten = 1.0;
#endif
    mediump float ndotl = max(0.0, dot(wn, ldir));
    mediump vec3 lit = albedo * _LightColor0.rgb * (ndotl * atten);
    o_color = vec4(lit, alpha);
#endif
#endif
}
"""

_DIFFUSE_CUTOUT_FS_BODY = """
uniform mediump sampler2D _MainTex;
#ifdef HAS__Color
uniform mediump vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Cutoff
uniform mediump float _Cutoff;
#else
#define _Cutoff 0.5
#endif
#if !defined(RADICAL_DIFFUSE_ADD) || (!defined(SPOT) && !defined(POINT) && !defined(POINT_COOKIE))
#ifdef HAS__WorldSpaceLightPos0
uniform vec4 _WorldSpaceLightPos0;
#else
#define _WorldSpaceLightPos0 vec4(0.0, 0.0, 1.0, 0.0)
#endif
#endif
#ifdef HAS__LightColor0
uniform mediump vec4 _LightColor0;
#else
#define _LightColor0 vec4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_SPOT_COOKIE) || defined(DIRECTIONAL_COOKIE)
uniform mediump sampler2D _LightTexture0;
#endif
#if defined(POINT_COOKIE)
uniform mediump sampler2D _LightTextureB0;
#endif
#if defined(SPOT) || defined(POINT)
mediump float analytic_atten(mediump float d2) {
    mediump float hd2 = min(d2, 1.0);
    return clamp((1.0 - hd2) * 2.7777778, 0.0, 1.0) / (1.0 + 25.0 * hd2);
}
#endif
#endif

layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 world_normal;
#ifdef RADICAL_DIFFUSE_ADD
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
layout(location = 2) in vec3 to_light;
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
layout(location = 3) in vec3 light_coord;
#endif
#else
layout(location = 2) in mediump vec3 indirect;
#endif
layout(location = 0) out mediump vec4 o_color;

void main() {
    mediump vec4 c = texture(_MainTex, uv) * _Color;
    if (c.a - _Cutoff < 0.0) discard;
    mediump vec3 wn = world_normal * inversesqrt(max(dot(world_normal, world_normal), 1e-12));
#ifndef RADICAL_DIFFUSE_ADD
    mediump float ndotl = max(0.0, dot(wn, vec3(_WorldSpaceLightPos0.xyz)));
    mediump vec3 lit = c.rgb * (_LightColor0.rgb * ndotl + indirect);
    o_color = vec4(lit, c.a);
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
    mediump vec3 ldir = to_light * inversesqrt(max(dot(to_light, to_light), 1e-12));
#else
    mediump vec3 ldir = _WorldSpaceLightPos0.xyz *
                        inversesqrt(max(dot(_WorldSpaceLightPos0.xyz, _WorldSpaceLightPos0.xyz), 1e-12));
#endif
#if defined(SPOT) && !defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    mediump float atten = analytic_atten(min(d2f, 1.0));
    float inv_z = 2.0 / max(light_coord.z, 1e-4);
    mediump vec2 cxy = clamp(abs(light_coord.xy * inv_z), 0.0, 1.0);
    mediump float u = clamp((1.0 - dot(cxy, cxy)) * 1.3333333, 0.0, 1.0);
    mediump float cookie = u * u * (3.0 - 2.0 * u) * (light_coord.z > 0.0 ? 1.0 : 0.0);
    atten *= cookie;
#elif defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    vec2 cookie_uv = light_coord.xy / max(light_coord.z, 1e-4) + 0.5;
    mediump float cookie = (light_coord.z > 0.0) ? textureLod(_LightTexture0, cookie_uv, 0.0).a : 0.0;
    mediump float atten = cookie * analytic_atten(min(d2f, 1.0));
#elif defined(POINT)
    float d2f = dot(light_coord, light_coord);
    mediump float atten = analytic_atten(min(d2f, 1.0));
#elif defined(POINT_COOKIE)
    float d2 = dot(light_coord, light_coord);
    mediump float atten = textureLod(_LightTextureB0, vec2(d2, d2), 0.0).a;
#elif defined(DIRECTIONAL_COOKIE)
    mediump float atten = textureLod(_LightTexture0, light_coord.xy, 0.0).a;
#else
    mediump float atten = 1.0;
#endif
    mediump float ndotl = max(0.0, dot(wn, ldir));
    mediump vec3 lit = c.rgb * _LightColor0.rgb * (ndotl * atten);
    o_color = vec4(lit, c.a);
#endif
}
"""

_PREPASS_BASE_VS_BODY = """
#ifdef HAS_unity_WorldToObject
uniform vec4 unity_WorldToObject[4];
#endif
#if defined(RADICAL_PREPASS_CUTOUT) && defined(HAS__MainTex_ST)
uniform vec4 _MainTex_ST;
#endif
layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
#ifdef RADICAL_PREPASS_CUTOUT
layout(location = 2) in vec2 texcoord;
layout(location = 0) out vec2 o_uv;
#endif
layout(location = 1) out vec3 o_world_normal;
void main() {
    gl_Position = object_to_clip(position);
#ifdef RADICAL_PREPASS_CUTOUT
#ifdef HAS__MainTex_ST
    o_uv = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_uv = texcoord;
#endif
#endif
#ifdef HAS_unity_WorldToObject
    vec3 wn = vec3(dot(normal, unity_WorldToObject[0].xyz),
                   dot(normal, unity_WorldToObject[1].xyz),
                   dot(normal, unity_WorldToObject[2].xyz));
    o_world_normal = wn * inversesqrt(max(dot(wn, wn), 1e-12));
#else
    o_world_normal = normal;
#endif
}
"""

_PREPASS_BASE_FS_BODY = """
#ifdef RADICAL_PREPASS_CUTOUT
uniform mediump sampler2D _MainTex;
#ifdef HAS__Color
uniform mediump vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Cutoff
uniform mediump float _Cutoff;
#else
#define _Cutoff 0.5
#endif
layout(location = 0) in vec2 uv;
#endif
layout(location = 1) in mediump vec3 world_normal;
layout(location = 0) out mediump vec4 o_color;
void main() {
#ifdef RADICAL_PREPASS_CUTOUT
    mediump float alpha = texture(_MainTex, uv).a * _Color.a;
    if (alpha - _Cutoff < 0.0) discard;
#endif
    mediump vec3 wn = world_normal * inversesqrt(max(dot(world_normal, world_normal), 1e-4));
    o_color = vec4(wn * 0.5 + 0.5, 0.0);
}
"""

_PREPASS_FINAL_VS_BODY = """
#ifdef HAS__MainTex_ST
uniform vec4 _MainTex_ST;
#endif
#ifdef HAS__ProjectionParams
uniform vec4 _ProjectionParams;
#else
#define _ProjectionParams vec4(1.0, 0.0, 0.0, 0.0)
#endif
#ifdef HAS_unity_WorldToObject
uniform vec4 unity_WorldToObject[4];
#endif
#ifdef LIGHTMAP_ON
#ifdef HAS_unity_LightmapST
uniform vec4 unity_LightmapST;
#endif
#else
#ifdef HAS_unity_SHAr
uniform vec4 unity_SHAr;
uniform vec4 unity_SHAg;
uniform vec4 unity_SHAb;
#endif
#ifdef HAS_unity_SHBr
uniform vec4 unity_SHBr;
uniform vec4 unity_SHBg;
uniform vec4 unity_SHBb;
#endif
#ifdef HAS_unity_SHC
uniform vec4 unity_SHC;
#endif
#ifdef HAS_unity_Ambient
uniform vec4 unity_Ambient;
#endif
#ifdef HAS_glstate_lightmodel_ambient
uniform vec4 glstate_lightmodel_ambient;
#endif
#endif

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 texcoord0;
#ifdef LIGHTMAP_ON
layout(location = 3) in vec2 texcoord1;
#endif
layout(location = 0) out vec2 o_uv;
layout(location = 1) out vec3 o_screen;
#ifdef LIGHTMAP_ON
layout(location = 2) out vec2 o_lm_uv;
#ifdef DIRLIGHTMAP_COMBINED
layout(location = 3) out vec3 o_world_normal;
#endif
#else
layout(location = 2) out vec3 o_ambient;
#endif

void main() {
    vec4 c = object_to_clip(position);
    gl_Position = c;
#ifdef HAS__MainTex_ST
    o_uv = texcoord0 * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_uv = texcoord0;
#endif
    o_screen = vec3(c.x * 0.5 + c.w * 0.5, c.y * _ProjectionParams.x * 0.5 + c.w * 0.5, c.w);
#if !defined(LIGHTMAP_ON) || defined(DIRLIGHTMAP_COMBINED)
#ifdef HAS_unity_WorldToObject
    vec3 wn = vec3(dot(normal, unity_WorldToObject[0].xyz),
                   dot(normal, unity_WorldToObject[1].xyz),
                   dot(normal, unity_WorldToObject[2].xyz));
    wn *= inversesqrt(max(dot(wn, wn), 1e-12));
#else
    vec3 wn = normal;
#endif
#endif
#ifdef LIGHTMAP_ON
#ifdef HAS_unity_LightmapST
    o_lm_uv = texcoord1 * unity_LightmapST.xy + unity_LightmapST.zw;
#else
    o_lm_uv = texcoord1;
#endif
#ifdef DIRLIGHTMAP_COMBINED
    o_world_normal = wn;
#endif
#else
    vec3 ambient = vec3(0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr) || defined(HAS_unity_SHC)
    vec3 sh_sum = vec3(0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr)
    vec4 n4 = vec4(wn, 1.0);
#endif
#ifdef HAS_unity_SHAr
    sh_sum += vec3(dot(unity_SHAr, n4), dot(unity_SHAg, n4), dot(unity_SHAb, n4));
#endif
#ifdef HAS_unity_SHBr
    vec4 vB = n4.xyzz * n4.yzzx;
    sh_sum += vec3(dot(unity_SHBr, vB), dot(unity_SHBg, vB), dot(unity_SHBb, vB));
#endif
#ifdef HAS_unity_SHC
    sh_sum += unity_SHC.rgb * (wn.x * wn.x - wn.y * wn.y);
#endif
    vec3 sh_lin = max(sh_sum, vec3(1e-6));
    ambient += max(1.055 * pow(sh_lin, vec3(0.416666667)) - 0.055, vec3(0.0));
#elif defined(HAS_unity_Ambient)
    ambient = unity_Ambient.rgb;
#elif defined(HAS_glstate_lightmodel_ambient)
    ambient = glstate_lightmodel_ambient.rgb * 2.0;
#endif
    o_ambient = ambient;
#endif
}
"""

_PREPASS_FINAL_FS_BODY = """
uniform mediump sampler2D _MainTex;
uniform mediump sampler2D _LightBuffer;
#ifdef HAS__Color
uniform mediump vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef RADICAL_PREPASS_CUTOUT
#ifdef HAS__Cutoff
uniform mediump float _Cutoff;
#else
#define _Cutoff 0.5
#endif
#endif
#ifdef LIGHTMAP_ON
uniform mediump sampler2D unity_Lightmap;
#ifdef HAS_unity_Lightmap_HDR
uniform vec4 unity_Lightmap_HDR;
#endif
#ifdef DIRLIGHTMAP_COMBINED
uniform mediump sampler2D unity_LightmapInd;
#endif
#endif

layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 screen;
#ifdef LIGHTMAP_ON
layout(location = 2) in vec2 lm_uv;
#ifdef DIRLIGHTMAP_COMBINED
layout(location = 3) in mediump vec3 world_normal;
#endif
#else
layout(location = 2) in mediump vec3 ambient;
#endif
layout(location = 0) out mediump vec4 o_color;

void main() {
    mediump vec4 c = texture(_MainTex, uv) * _Color;
#ifdef RADICAL_PREPASS_CUTOUT
    if (c.a - _Cutoff < 0.0) discard;
#endif
    mediump vec3 light = textureProj(_LightBuffer, screen).rgb;
#ifndef UNITY_HDR_ON
    light = -log2(max(light, vec3(0.001)));
#endif
#ifdef LIGHTMAP_ON
    mediump vec4 lm = texture(unity_Lightmap, lm_uv);
#ifdef HAS_unity_Lightmap_HDR
    mediump vec3 lm_rgb = (unity_Lightmap_HDR.x * pow(max(float(lm.a), 1e-6), unity_Lightmap_HDR.y)) * lm.rgb;
#else
    mediump vec3 lm_rgb = lm.rgb * 2.0;
#endif
#ifdef DIRLIGHTMAP_COMBINED
    mediump vec4 lmdir = texture(unity_LightmapInd, lm_uv);
    mediump vec3 wn = world_normal * inversesqrt(max(dot(world_normal, world_normal), 1e-4));
    mediump float hl = dot(wn, lmdir.xyz - 0.5) + 0.5;
    lm_rgb *= hl / max(lmdir.w, 1e-4);
#endif
    light += lm_rgb;
#else
    light += ambient;
#endif
    o_color = vec4(c.rgb * light, c.a);
}
"""

_UI_VS_BODY = """
#ifdef HAS__Color
uniform vec4 _Color;
#else
#define _Color vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__MainTex_ST
uniform vec4 _MainTex_ST;
#endif
#ifdef HAS__ClipRect
uniform vec4 _ClipRect;
#else
#define _ClipRect vec4(-32767.0, -32767.0, 32767.0, 32767.0)
#endif
#ifdef HAS__UIMaskSoftnessX
uniform float _UIMaskSoftnessX;
#else
#define _UIMaskSoftnessX 0.0
#endif
#ifdef HAS__UIMaskSoftnessY
uniform float _UIMaskSoftnessY;
#else
#define _UIMaskSoftnessY 0.0
#endif
layout(location = 0) in vec3 position;
layout(location = 1) in vec4 color;
layout(location = 2) in vec2 texcoord;
layout(location = 0) out vec2 o_texcoord;
layout(location = 1) out vec4 o_mask;
layout(location = 4) out vec4 o_color;
void main() {
    vec4 c = object_to_clip(position);
    gl_Position = c;
    vec2 pixel = clip_pixel_size(c);
    vec4 rect = clamp(_ClipRect, -2e10, 2e10);
    o_mask = vec4(position.xy * 2.0 - rect.xy - rect.zw,
                  0.25 / (0.25 * vec2(_UIMaskSoftnessX, _UIMaskSoftnessY) + abs(pixel)));
#ifdef HAS__MainTex_ST
    o_texcoord = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_texcoord = texcoord;
#endif
    o_color = color * _Color;
}
"""

_UI_FS_BODY = """
uniform mediump sampler2D _MainTex;
#ifdef RADICAL_UI_ETC1
uniform mediump sampler2D _AlphaTex;
#endif
#ifdef HAS__TextureSampleAdd
uniform mediump vec4 _TextureSampleAdd;
#else
#define _TextureSampleAdd vec4(0.0, 0.0, 0.0, 0.0)
#endif
#ifdef HAS__ClipRect
uniform vec4 _ClipRect;
#else
#define _ClipRect vec4(-32767.0, -32767.0, 32767.0, 32767.0)
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 1) in vec4 mask;
layout(location = 4) in mediump vec4 color_in;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 color = color_in;
    color.a = round(color.a * 255.0) * (1.0 / 255.0);
#ifdef RADICAL_UI_ETC1
    color *= vec4(texture(_MainTex, texcoord).rgb, texture(_AlphaTex, texcoord).r) + _TextureSampleAdd;
#else
    color *= texture(_MainTex, texcoord) + _TextureSampleAdd;
#endif
#ifdef UNITY_UI_CLIP_RECT
    vec2 m = clamp((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw, 0.0, 1.0);
    color.a *= (m.x * m.y);
#endif
#ifdef UNITY_UI_ALPHACLIP
    if (color.a - 0.001 < 0.0) discard;
#endif
#ifndef RADICAL_UI_STRAIGHT
    color.rgb *= color.a;
#endif
    o_color = color;
}
"""

_TMP_PROPERTIES = """
#ifdef HAS__FaceColor
uniform mediump vec4 _FaceColor;
#else
#define _FaceColor vec4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__FaceDilate
uniform float _FaceDilate;
#else
#define _FaceDilate 0.0
#endif
#ifdef HAS__OutlineColor
uniform mediump vec4 _OutlineColor;
#else
#define _OutlineColor vec4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef HAS__OutlineWidth
uniform float _OutlineWidth;
#else
#define _OutlineWidth 0.0
#endif
#ifdef HAS__OutlineSoftness
uniform float _OutlineSoftness;
#else
#define _OutlineSoftness 0.0
#endif
#ifdef HAS__UnderlayColor
uniform mediump vec4 _UnderlayColor;
#else
#define _UnderlayColor vec4(0.0, 0.0, 0.0, 0.5)
#endif
#ifdef HAS__UnderlayOffsetX
uniform float _UnderlayOffsetX;
#else
#define _UnderlayOffsetX 0.0
#endif
#ifdef HAS__UnderlayOffsetY
uniform float _UnderlayOffsetY;
#else
#define _UnderlayOffsetY 0.0
#endif
#ifdef HAS__UnderlayDilate
uniform float _UnderlayDilate;
#else
#define _UnderlayDilate 0.0
#endif
#ifdef HAS__UnderlaySoftness
uniform float _UnderlaySoftness;
#else
#define _UnderlaySoftness 0.0
#endif
#ifdef HAS__GlowColor
uniform mediump vec4 _GlowColor;
#else
#define _GlowColor vec4(0.0, 1.0, 0.0, 0.5)
#endif
#ifdef HAS__GlowOffset
uniform float _GlowOffset;
#else
#define _GlowOffset 0.0
#endif
#ifdef HAS__GlowInner
uniform float _GlowInner;
#else
#define _GlowInner 0.05
#endif
#ifdef HAS__GlowOuter
uniform float _GlowOuter;
#else
#define _GlowOuter 0.05
#endif
#ifdef HAS__GlowPower
uniform float _GlowPower;
#else
#define _GlowPower 0.75
#endif
#ifdef HAS__WeightNormal
uniform float _WeightNormal;
#else
#define _WeightNormal 0.0
#endif
#ifdef HAS__WeightBold
uniform float _WeightBold;
#else
#define _WeightBold 0.5
#endif
#ifdef HAS__ScaleRatioA
uniform float _ScaleRatioA;
#else
#define _ScaleRatioA 1.0
#endif
#ifdef HAS__ScaleRatioB
uniform float _ScaleRatioB;
#else
#define _ScaleRatioB 1.0
#endif
#ifdef HAS__ScaleRatioC
uniform float _ScaleRatioC;
#else
#define _ScaleRatioC 1.0
#endif
#ifdef HAS__TextureWidth
uniform float _TextureWidth;
#else
#define _TextureWidth 512.0
#endif
#ifdef HAS__TextureHeight
uniform float _TextureHeight;
#else
#define _TextureHeight 512.0
#endif
#ifdef HAS__GradientScale
uniform float _GradientScale;
#else
#define _GradientScale 5.0
#endif
#ifdef HAS__ScaleX
uniform float _ScaleX;
#else
#define _ScaleX 1.0
#endif
#ifdef HAS__ScaleY
uniform float _ScaleY;
#else
#define _ScaleY 1.0
#endif
#ifdef HAS__PerspectiveFilter
uniform float _PerspectiveFilter;
#else
#define _PerspectiveFilter 0.875
#endif
#ifdef HAS__Sharpness
uniform float _Sharpness;
#else
#define _Sharpness 0.0
#endif
#ifdef HAS__VertexOffsetX
uniform float _VertexOffsetX;
#else
#define _VertexOffsetX 0.0
#endif
#ifdef HAS__VertexOffsetY
uniform float _VertexOffsetY;
#else
#define _VertexOffsetY 0.0
#endif
#ifdef HAS__ClipRect
uniform vec4 _ClipRect;
#else
#define _ClipRect vec4(-32767.0, -32767.0, 32767.0, 32767.0)
#endif
#ifdef HAS__MaskSoftnessX
uniform float _MaskSoftnessX;
#else
#define _MaskSoftnessX 0.0
#endif
#ifdef HAS__MaskSoftnessY
uniform float _MaskSoftnessY;
#else
#define _MaskSoftnessY 0.0
#endif
#ifdef HAS__UIMaskSoftnessX
uniform float _UIMaskSoftnessX;
#else
#define _UIMaskSoftnessX 0.0
#endif
#ifdef HAS__UIMaskSoftnessY
uniform float _UIMaskSoftnessY;
#else
#define _UIMaskSoftnessY 0.0
#endif
#ifdef HAS__FaceUVSpeedX
uniform float _FaceUVSpeedX;
#else
#define _FaceUVSpeedX 0.0
#endif
#ifdef HAS__FaceUVSpeedY
uniform float _FaceUVSpeedY;
#else
#define _FaceUVSpeedY 0.0
#endif
#ifdef HAS__OutlineUVSpeedX
uniform float _OutlineUVSpeedX;
#else
#define _OutlineUVSpeedX 0.0
#endif
#ifdef HAS__OutlineUVSpeedY
uniform float _OutlineUVSpeedY;
#else
#define _OutlineUVSpeedY 0.0
#endif
#ifdef HAS__FaceTex_ST
uniform vec4 _FaceTex_ST;
#else
#define _FaceTex_ST vec4(1.0, 1.0, 0.0, 0.0)
#endif
#ifdef HAS__OutlineTex_ST
uniform vec4 _OutlineTex_ST;
#else
#define _OutlineTex_ST vec4(1.0, 1.0, 0.0, 0.0)
#endif
#ifdef HAS__Time
uniform vec4 _Time;
#else
#define _Time vec4(0.0, 0.0, 0.0, 0.0)
#endif
"""

_TMP_VS_BODY = """
#if defined(HAS_glstate_matrix_mvp) && defined(HAS_unity_ObjectToWorld)
uniform vec4 unity_ObjectToWorld[4];
#endif
#ifdef HAS_unity_WorldToObject
uniform vec4 unity_WorldToObject[4];
#endif
#ifdef HAS__WorldSpaceCameraPos
uniform vec3 _WorldSpaceCameraPos;
#endif

float pixels_per_unit(vec4 clip_pos, vec3 vert, vec3 normal, float glyph_scale) {
    vec2 pixel = clip_pixel_size(clip_pos) / vec2(_ScaleX, _ScaleY);
    float ppu = abs(glyph_scale) * _GradientScale * (1.0 + _Sharpness) / length(pixel);
#if defined(HAS_glstate_matrix_projection) && defined(HAS_unity_WorldToObject) && defined(HAS__WorldSpaceCameraPos) && (!defined(HAS_glstate_matrix_mvp) || defined(HAS_unity_ObjectToWorld))
    if (glstate_matrix_projection[3].w == 0.0) {
        vec3 world_normal = vec3(dot(normal, unity_WorldToObject[0].xyz), dot(normal, unity_WorldToObject[1].xyz),
                                 dot(normal, unity_WorldToObject[2].xyz));
        vec4 world = unity_ObjectToWorld[0] * vert.x + unity_ObjectToWorld[1] * vert.y +
                     unity_ObjectToWorld[2] * vert.z + unity_ObjectToWorld[3];
        float facing = abs(dot(normalize(world_normal), normalize(_WorldSpaceCameraPos - world.xyz)));
        ppu *= mix(1.0 - _PerspectiveFilter, 1.0, facing);
    }
#endif
    return ppu;
}

float face_dilation(float glyph_scale) {
    float weight = glyph_scale < 0.0 ? _WeightBold : _WeightNormal;
    return (_FaceDilate + weight * 0.25) * _ScaleRatioA * 0.5;
}

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec4 color;
layout(location = 3) in vec4 texcoord0;
#ifdef RADICAL_TMP_TEXTURED
layout(location = 4) in vec2 texcoord1;
#endif
layout(location = 0) out vec4 o_uv;
layout(location = 1) out vec2 o_sdf;
layout(location = 2) out vec4 o_mask;
#ifdef RADICAL_TMP_TEXTURED
layout(location = 3) out vec4 o_textures;
#endif
layout(location = 4) out vec4 o_color;

void main() {
    vec3 vert = vec3(position.xy + vec2(_VertexOffsetX, _VertexOffsetY), position.z);
    vec4 clip_pos = object_to_clip(vert);
    gl_Position = clip_pos;
    o_color = color;
    vec2 underlay_shift = -vec2(_UnderlayOffsetX / _TextureWidth, _UnderlayOffsetY / _TextureHeight) *
                          (_ScaleRatioC * _GradientScale);
    o_uv = vec4(texcoord0.xy, texcoord0.xy + underlay_shift);
#ifdef RADICAL_TMP_SSD
    o_sdf = vec2(0.0, face_dilation(texcoord0.w));
#else
    o_sdf = vec2(pixels_per_unit(clip_pos, vert, normal, texcoord0.w), face_dilation(texcoord0.w));
#endif
    vec4 rect = clamp(_ClipRect, -2e10, 2e10);
    vec2 softness = vec2(_UIMaskSoftnessX + _MaskSoftnessX, _UIMaskSoftnessY + _MaskSoftnessY);
    o_mask = vec4(vert.xy * 2.0 - rect.xy - rect.zw, 0.25 / (0.25 * softness + abs(clip_pixel_size(clip_pos))));
#ifdef RADICAL_TMP_TEXTURED
    o_textures = vec4(texcoord1 * _FaceTex_ST.xy + _FaceTex_ST.zw, texcoord1 * _OutlineTex_ST.xy + _OutlineTex_ST.zw);
#endif
}
"""

_TMP_FS_BODY = """
uniform mediump sampler2D _MainTex;
#ifdef RADICAL_TMP_TEXTURED
uniform mediump sampler2D _FaceTex;
uniform mediump sampler2D _OutlineTex;
#endif

float coverage(float depth, float blur) {
    return clamp(depth / (1.0 + blur) + 0.5, 0.0, 1.0);
}

#ifdef RADICAL_TMP_SSD
float ssd_pixels_per_unit(vec2 uv) {
    float texels = (abs(dFdx(uv.y)) + abs(dFdy(uv.y))) * _TextureHeight;
    return _GradientScale * (1.0 + _Sharpness) / max(texels, 1e-6);
}
#endif

layout(location = 0) in vec4 uv;
layout(location = 1) in vec2 sdf;
layout(location = 2) in vec4 mask;
#ifdef RADICAL_TMP_TEXTURED
layout(location = 3) in vec4 textures;
#endif
layout(location = 4) in mediump vec4 color;
layout(location = 0) out mediump vec4 o_color;

void main() {
#ifdef RADICAL_TMP_SSD
    float ppu = ssd_pixels_per_unit(uv.xy);
#else
    float ppu = sdf.x;
#endif
    float face_edge = 0.5 - sdf.y;
    float depth = (float(texture(_MainTex, uv.xy).a) - face_edge) * ppu;

    mediump vec4 face = _FaceColor;
    face.rgb *= color.rgb;
    mediump vec4 rim = _OutlineColor;
#ifdef RADICAL_TMP_TEXTURED
#if defined(HAS__Time) && (defined(HAS__FaceUVSpeedX) || defined(HAS__FaceUVSpeedY))
    face *= texture(_FaceTex, textures.xy + vec2(_FaceUVSpeedX, _FaceUVSpeedY) * _Time.y);
#else
    face *= texture(_FaceTex, textures.xy);
#endif
#if defined(HAS__Time) && (defined(HAS__OutlineUVSpeedX) || defined(HAS__OutlineUVSpeedY))
    rim *= texture(_OutlineTex, textures.zw + vec2(_OutlineUVSpeedX, _OutlineUVSpeedY) * _Time.y);
#else
    rim *= texture(_OutlineTex, textures.zw);
#endif
#endif
    face.rgb *= face.a;
    rim.rgb *= rim.a;

#if defined(RADICAL_TMP_TEXTURED) || defined(OUTLINE_ON)
    float band = _OutlineWidth * _ScaleRatioA * ppu;
#else
    float band = 0.0;
#endif
    mediump vec4 c = mix(mix(face, rim, clamp(band, 0.0, 1.0)), face, coverage(depth - band * 0.5, 0.0));
    c *= coverage(depth + band * 0.5, _OutlineSoftness * _ScaleRatioA * ppu);

#if defined(UNDERLAY_ON) || defined(UNDERLAY_INNER)
    mediump vec4 under = vec4(_UnderlayColor.rgb * _UnderlayColor.a, _UnderlayColor.a);
    float under_edge = face_edge - _UnderlayDilate * _ScaleRatioC * 0.5;
    float under_depth = (float(texture(_MainTex, uv.zw).a) - under_edge) * ppu;
    mediump float under_cover = coverage(under_depth, _UnderlaySoftness * _ScaleRatioC * ppu);
#ifdef UNDERLAY_ON
    c += under * (under_cover * (1.0 - c.a));
#else
    c += under * ((1.0 - under_cover) * coverage(depth, 0.0) * (1.0 - c.a));
#endif
#endif

#if defined(RADICAL_TMP_TEXTURED) && defined(GLOW_ON)
    float glow_depth = depth + _GlowOffset * _ScaleRatioB * 0.5 * ppu;
    float reach = (glow_depth > 0.0 ? _GlowInner : _GlowOuter * _ScaleRatioB) * 0.5 * ppu;
    float t = clamp(abs(glow_depth) / max(reach, 1.0), 0.0, 1.0);
    mediump float glow = (1.0 - pow(max(t, 1e-4), _GlowPower)) * clamp(reach, 0.0, 1.0) * _GlowColor.a;
    c.rgb += _GlowColor.rgb * glow;
#endif

#ifdef UNITY_UI_CLIP_RECT
    vec2 m = clamp((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw, 0.0, 1.0);
    c *= (m.x * m.y);
#endif
    c *= color.a;
#ifdef UNITY_UI_ALPHACLIP
    if (c.a - 0.001 < 0.0) discard;
#endif
    o_color = c;
}
"""

_POSTPROCESS_UBER_VS = _vs("""
#ifdef HAS__UVTransform
uniform vec4 _UVTransform;
#else
#define _UVTransform vec4(1.0, -1.0, 0.0, 1.0)
#endif
#ifdef HAS__RenderViewportScaleFactor
uniform float _RenderViewportScaleFactor;
#else
#define _RenderViewportScaleFactor 1.0
#endif
layout(location = 0) in vec3 position;
layout(location = 0) out vec2 o_uv;
layout(location = 1) out vec2 o_uv_stereo;
void main() {
    gl_Position = vec4(position.xy, 0.0, 1.0);
    vec2 uv = (position.xy + 1.0) * _UVTransform.xy * 0.5 + _UVTransform.zw;
    o_uv = uv;
    o_uv_stereo = uv * _RenderViewportScaleFactor;
}
""")

_POSTPROCESS_UBER_FS = _fs("""
uniform mediump sampler2D _MainTex;
#ifdef VIGNETTE
#ifdef HAS__ScreenParams
uniform vec4 _ScreenParams;
#else
#define _ScreenParams vec4(960.0, 544.0, 1.0, 1.0)
#endif
#ifdef HAS__Vignette_Color
uniform mediump vec4 _Vignette_Color;
#else
#define _Vignette_Color vec4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef HAS__Vignette_Center
uniform vec2 _Vignette_Center;
#else
#define _Vignette_Center vec2(0.5, 0.5)
#endif
#ifdef HAS__Vignette_Settings
uniform vec4 _Vignette_Settings;
#else
#define _Vignette_Settings vec4(0.0, 1.0, 1.0, 0.0)
#endif
#ifdef HAS__Vignette_Mode
uniform float _Vignette_Mode;
#else
#define _Vignette_Mode 0.0
#endif
#ifdef HAS__Vignette_Opacity
uniform mediump float _Vignette_Opacity;
#else
#define _Vignette_Opacity 1.0
#endif
uniform mediump sampler2D _Vignette_Mask;
#endif
layout(location = 0) in vec2 uv;
layout(location = 1) in vec2 uv_stereo;
layout(location = 0) out mediump vec4 o_color;
void main() {
    mediump vec4 c = texture(_MainTex, uv_stereo);
#ifdef VIGNETTE
    float aspectScale = mix(1.0, _ScreenParams.x / _ScreenParams.y, _Vignette_Settings.w);
    mediump float vfactor;
    if (_Vignette_Mode < 0.5) {
        vec2 d = abs(uv - _Vignette_Center) * _Vignette_Settings.x;
        d.x *= aspectScale;
        d = pow(max(clamp(d, 0.0, 1.0), vec2(1e-6)), _Vignette_Settings.zz);
        vfactor = pow(max(clamp(1.0 - dot(d, d), 0.0, 1.0), 1e-6), _Vignette_Settings.y);
    } else {
        vfactor = mix(1.0, texture(_Vignette_Mask, uv).a, _Vignette_Opacity);
    }
    mediump vec3 m = mix(_Vignette_Color.rgb, vec3(1.0), vfactor);
    c.rgb *= min(m * 152.0, exp2(log2(max(m, vec3(1e-4))) * 0.45454545));
    c.a = mix(1.0, c.a, vfactor);
#endif
    o_color = c;
}
""")

# ---- Catalog assembly --------------------------------------------------------------------------------------------

INTERNAL_GLSL: dict[tuple[int, str], GlslShader] = {
    (0, "<gxm-clear> vertex"): GlslShader(_CLEAR_VS, ("--relaxed",), "<gxm-clear> vertex"),
    (1, "<gxm-clear> fragment"): GlslShader(_CLEAR_FS, ("--relaxed",), "<gxm-clear> fragment"),
    (1, "<sprite-grid> fragment"): GlslShader(_SPRITE_GRID_FS, ("--relaxed",), "<sprite-grid> fragment"),
    (1, "<sprite-grid-base> fragment"): GlslShader(_SPRITE_GRID_BASE_FS, ("--relaxed",), "<sprite-grid-base> fragment"),
    (1, "<sprite-alpha> fragment"): GlslShader(_SPRITE_ALPHA_FS, ("--relaxed",), "<sprite-alpha> fragment"),
    (0, "<legacy-prepass> vertex"): GlslShader(_LEGACY_PREPASS_VS, ("--relaxed",), "<legacy-prepass> vertex"),
    (1, "<legacy-prepass> fragment"): GlslShader(
        _LEGACY_PREPASS_SHADOWED_FS, ("--relaxed", "--no-half"), "<legacy-prepass> fragment"
    ),
    (1, "<legacy-prepass-copy> fragment"): GlslShader(
        _LEGACY_PREPASS_COPY_FS, ("--relaxed",), "<legacy-prepass-copy> fragment"
    ),
    (1, "<legacy-prepass-unshadowed> fragment"): GlslShader(
        _LEGACY_PREPASS_UNSHADOWED_FS, ("--relaxed", "--no-half"), "<legacy-prepass-unshadowed> fragment"
    ),
    (0, "<legacy-shadow-caster> vertex"): GlslShader(
        _LEGACY_SHADOW_CASTER_VS, ("--relaxed",), "<legacy-shadow-caster> vertex"
    ),
    (1, "<legacy-shadow-depth> fragment"): GlslShader(
        _LEGACY_SHADOW_DEPTH_FS, ("--relaxed",), "<legacy-shadow-depth> fragment"
    ),
    (0, "<legacy-shadow-cutout> vertex"): GlslShader(
        _LEGACY_SHADOW_CUTOUT_VS, ("--relaxed",), "<legacy-shadow-cutout> vertex"
    ),
    (1, "<legacy-shadow-cutout> fragment"): GlslShader(
        _LEGACY_SHADOW_CUTOUT_FS, ("--relaxed",), "<legacy-shadow-cutout> fragment"
    ),
}


def builtin_glsl_programs() -> dict[tuple[str, int], tuple[GlslShader, GlslShader]]:
    """Returns `{(shader_name, pass_index): (vs_glsl, fs_glsl)}` matching `builtin_cg_programs()`."""
    sprite_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _SPRITE_VS_BODY))
    ui_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PIXEL_SIZE, _UI_VS_BODY))
    particle_tinted_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PARTICLE_TINT, _TINTED_VS_BODY))
    untinted_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _NO_TINT, _TINTED_VS_BODY))
    gui_text_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _COLOR_TINT, _TINTED_VS_BODY))
    textured_vs = GlslShader(_TEXTURED_VS)
    position_vs = GlslShader(_POSITION_VS)

    prepass_base_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PREPASS_BASE_VS_BODY))
    prepass_base_cutout_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PREPASS_BASE_VS_BODY, defines=("RADICAL_PREPASS_CUTOUT",)))
    prepass_final_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PREPASS_FINAL_VS_BODY))
    prepass_final_cutout_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PREPASS_FINAL_VS_BODY, defines=("RADICAL_PREPASS_CUTOUT",)))

    diffuse_vs = GlslShader(_vs(_DIFFUSE_VS_BODY))
    diffuse_add_vs = GlslShader(_vs(_DIFFUSE_VS_BODY, defines=("RADICAL_DIFFUSE_ADD",)))
    sprite_diff_vs = GlslShader(_vs(_DIFFUSE_VS_BODY, defines=("RADICAL_DIFFUSE_SPRITE",)))
    sprite_diff_add_vs = GlslShader(_vs(_DIFFUSE_VS_BODY, defines=("RADICAL_DIFFUSE_SPRITE", "RADICAL_DIFFUSE_ADD")))

    tmp_mobile_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PIXEL_SIZE, _TMP_PROPERTIES, _TMP_VS_BODY))
    tmp_mobile_fs = GlslShader(_fs(_TMP_PROPERTIES, _TMP_FS_BODY))
    tmp_mobile_ssd_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PIXEL_SIZE, _TMP_PROPERTIES, _TMP_VS_BODY, defines=("RADICAL_TMP_SSD",)))
    tmp_mobile_ssd_fs = GlslShader(_fs(_TMP_PROPERTIES, _TMP_FS_BODY, defines=("RADICAL_TMP_SSD",)))
    tmp_tex_vs = GlslShader(_vs(_OBJECT_TO_CLIP, _PIXEL_SIZE, _TMP_PROPERTIES, _TMP_VS_BODY, defines=("RADICAL_TMP_TEXTURED",)))
    tmp_tex_fs = GlslShader(_fs(_TMP_PROPERTIES, _TMP_FS_BODY, defines=("RADICAL_TMP_TEXTURED",)))
    tmp_tex_ssd_vs = GlslShader(
        _vs(_OBJECT_TO_CLIP, _PIXEL_SIZE, _TMP_PROPERTIES, _TMP_VS_BODY, defines=("RADICAL_TMP_SSD", "RADICAL_TMP_TEXTURED"))
    )
    tmp_tex_ssd_fs = GlslShader(_fs(_TMP_PROPERTIES, _TMP_FS_BODY, defines=("RADICAL_TMP_SSD", "RADICAL_TMP_TEXTURED")))

    out: dict[tuple[str, int], tuple[GlslShader, GlslShader]] = {
        ("Hidden/BlitCopy", 0): (textured_vs, GlslShader(_BLIT_FS)),
        ("Hidden/Internal-Colored", 0): (GlslShader(_COLORED_VS), GlslShader(_COLORED_FS)),
        ("Sprites/Default", 0): (sprite_vs, GlslShader(_SPRITE_FS)),
        ("Sprites/Mask", 0): (sprite_vs, GlslShader(_SPRITE_MASK_FS)),
        ("Sprites/Diffuse", 0): (sprite_diff_vs, GlslShader(_fs(_DIFFUSE_FS_BODY, defines=("RADICAL_DIFFUSE_SPRITE",)))),
        ("Sprites/Diffuse", 1): (
            sprite_diff_add_vs,
            GlslShader(_fs(_DIFFUSE_FS_BODY, defines=("RADICAL_DIFFUSE_SPRITE", "RADICAL_DIFFUSE_ADD"))),
        ),
        ("Legacy Shaders/Diffuse", 0): (diffuse_vs, GlslShader(_fs(_DIFFUSE_FS_BODY))),
        ("Legacy Shaders/Diffuse", 1): (diffuse_add_vs, GlslShader(_fs(_DIFFUSE_FS_BODY, defines=("RADICAL_DIFFUSE_ADD",)))),
        ("Legacy Shaders/Diffuse", 2): (prepass_base_vs, GlslShader(_fs(_PREPASS_BASE_FS_BODY))),
        ("Legacy Shaders/Diffuse", 3): (prepass_final_vs, GlslShader(_fs(_PREPASS_FINAL_FS_BODY))),
        ("Legacy Shaders/Transparent/Cutout/Diffuse", 0): (diffuse_vs, GlslShader(_fs(_DIFFUSE_CUTOUT_FS_BODY))),
        ("Legacy Shaders/Transparent/Cutout/Diffuse", 1): (
            diffuse_add_vs,
            GlslShader(_fs(_DIFFUSE_CUTOUT_FS_BODY, defines=("RADICAL_DIFFUSE_ADD",))),
        ),
        ("Legacy Shaders/Transparent/Cutout/Diffuse", 2): (
            prepass_base_cutout_vs,
            GlslShader(_fs(_PREPASS_BASE_FS_BODY, defines=("RADICAL_PREPASS_CUTOUT",))),
        ),
        ("Legacy Shaders/Transparent/Cutout/Diffuse", 3): (
            prepass_final_cutout_vs,
            GlslShader(_fs(_PREPASS_FINAL_FS_BODY, defines=("RADICAL_PREPASS_CUTOUT",))),
        ),
        ("UI/Default", 0): (ui_vs, GlslShader(_fs(_UI_FS_BODY))),
        ("UI/DefaultETC1", 0): (ui_vs, GlslShader(_fs(_UI_FS_BODY, defines=("RADICAL_UI_ETC1",)))),
        ("TextMeshPro/Sprite", 0): (ui_vs, GlslShader(_fs(_UI_FS_BODY, defines=("RADICAL_UI_STRAIGHT",)))),
        ("TextMeshPro/Mobile/Distance Field", 0): (tmp_mobile_vs, tmp_mobile_fs),
        ("TextMeshPro/Mobile/Distance Field SSD", 0): (tmp_mobile_ssd_vs, tmp_mobile_ssd_fs),
        ("TextMeshPro/Distance Field", 0): (tmp_tex_vs, tmp_tex_fs),
        ("TextMeshPro/Distance Field SSD", 0): (tmp_tex_ssd_vs, tmp_tex_ssd_fs),
        ("Mobile/Particles/Additive", 0): (untinted_vs, GlslShader(_TEX_TIMES_COLOR_FS)),
        ("Mobile/Particles/Alpha Blended", 0): (untinted_vs, GlslShader(_TEX_TIMES_COLOR_FS)),
        ("GUI/Text Shader", 0): (gui_text_vs, GlslShader(_GUI_TEXT_FS)),
        ("Unlit/Texture", 0): (textured_vs, GlslShader(_UNLIT_TEXTURE_FS)),
        ("Unlit/Transparent", 0): (textured_vs, GlslShader(_UNLIT_TEXTURE_FS)),
        ("Unlit/Transparent ZWrite", 0): (textured_vs, GlslShader(_UNLIT_TEXTURE_FS)),
        ("Unlit/Transparent Cutout", 0): (textured_vs, GlslShader(_UNLIT_CUTOUT_FS)),
        ("Unlit/Color", 0): (position_vs, GlslShader(_UNLIT_COLOR_FS)),
        ("Hidden/PostProcessing/Uber", 0): (GlslShader(_POSTPROCESS_UBER_VS), GlslShader(_POSTPROCESS_UBER_FS)),
    }
    for prefix in ("Legacy Shaders/", ""):
        out[(f"{prefix}Particles/Alpha Blended", 0)] = (particle_tinted_vs, GlslShader(_PARTICLE_ALPHA_FS))
        out[(f"{prefix}Particles/Additive", 0)] = (untinted_vs, GlslShader(_PARTICLE_ADDITIVE_FS))
        out[(f"{prefix}Particles/Additive (Soft)", 0)] = (untinted_vs, GlslShader(_PARTICLE_ADDITIVE_SOFT_FS))
        out[(f"{prefix}Particles/Alpha Blended Premultiply", 0)] = (untinted_vs, GlslShader(_PARTICLE_PREMUL_FS))
    return out


def _load_export_builtin_cg(repo: Path):
    path = Path(repo) / "tools" / "web-builder" / "export_builtin_cg.py"
    spec = importlib.util.spec_from_file_location("radical_export_builtin_cg", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _source_sha(source: str | bytes) -> str:
    data = source.encode("utf-8") if isinstance(source, str) else bytes(source)
    return hashlib.sha256(data).hexdigest()


def build_cg_to_glsl_map(repo: Path = REPO) -> dict[tuple[int, str], GlslShader]:
    """Builds `{(stage, cg_source_sha256): GlslShader}` covering every built-in and internal Cg shader.

    Raises KeyError / ValueError if any shader in `builtin_cg.cpp` or `shader_cache.cpp` lacks a
    GLSL 450 counterpart or maps inconsistently, keeping both catalogs strictly in sync.
    """
    exporter = _load_export_builtin_cg(repo)
    doc = exporter.extract_builtin_cg(repo)
    glsl_progs = builtin_glsl_programs()

    mapping: dict[tuple[int, str], GlslShader] = {}

    def register(stage: int, cg_src: str, glsl: GlslShader, desc: str) -> None:
        key = (stage, _source_sha(cg_src))
        prev = mapping.get(key)
        if prev is not None and (prev.source != glsl.source or prev.flags != glsl.flags):
            raise ValueError(f"conflicting GLSL mapping for {desc} vs {prev.label}")
        mapping[key] = GlslShader(glsl.source, glsl.flags, glsl.label or desc)

    seen_internal: set[tuple[int, str]] = set()
    for grp, items in doc["internal_jobs"].items():
        for it in items:
            ikey = (int(it["stage"]), str(it["label"]))
            if ikey not in INTERNAL_GLSL:
                raise KeyError(f"missing GLSL 450 shader for internal job {grp}:{ikey}")
            seen_internal.add(ikey)
            register(ikey[0], it["source"], INTERNAL_GLSL[ikey], ikey[1])
    extra_internal = set(INTERNAL_GLSL) - seen_internal
    if extra_internal:
        raise ValueError(f"stale INTERNAL_GLSL entries not in shader_cache.cpp: {sorted(extra_internal)}")

    seen_progs: set[tuple[str, int]] = set()
    for prog in doc["programs"]:
        pkey = (str(prog["shader"]), int(prog["pass"]))
        if pkey not in glsl_progs:
            raise KeyError(f"missing GLSL 450 shader for built-in program {pkey[0]} pass {pkey[1]}")
        seen_progs.add(pkey)
        vs_glsl, fs_glsl = glsl_progs[pkey]
        register(0, prog["vertex"], vs_glsl, f"{pkey[0]} pass {pkey[1]} vs")
        register(1, prog["fragment"], fs_glsl, f"{pkey[0]} pass {pkey[1]} fs")
    extra_progs = set(glsl_progs) - seen_progs
    if extra_progs:
        raise ValueError(f"stale builtin_glsl_programs entries not in builtin_cg.cpp: {sorted(extra_progs)}")

    return mapping


def is_glsl_source(source: str | bytes) -> bool:
    """True when `source` is already GLSL (starts with `#version`, ignoring leading whitespace/comments)."""
    text = source.decode("utf-8", "replace") if isinstance(source, (bytes, bytearray)) else str(source)
    for line in text.splitlines():
        s = line.strip()
        if not s or s.startswith("//"):
            continue
        return s.startswith("#version")
    return False
