// Radical's Cg programs for Unity's built-in shaders, compiled to GXP at run time on the Vita (render/program_source.h,
// docs/vita-shaders.md). A game's own shaders come from its port (load_cg_programs), never from here.
//
// Where each program's semantics come from:
//
// - Unity's built-in shader source (the "builtin_shaders" download, MIT): Sprites/Default and Sprites/Mask
//   (DefaultResourcesExtra/Sprites-Default.shader, Sprites-Mask.shader, CGIncludes/UnitySprites.cginc), UI/Default and
//   UI/DefaultETC1 (DefaultResourcesExtra/UI/UI-Default.shader, UI-DefaultETC1.shader), the Unlit shaders
//   (DefaultResourcesExtra/Unlit/*.shader), the legacy and mobile particles (DefaultResourcesExtra/Particle Alpha
//   Blend.shader, Particle Add.shader, Particle Premultiply Blend.shader, Mobile/Particle-Add.shader,
//   Particle-AlphaBlend.shader), GUI/Text Shader (DefaultResources/Font.shader) and Hidden/Internal-Colored. They are
//   written again from those programs' behaviour; no line is copied.
// - TextMeshPro/Sprite: UI/Default's program above, under TMP's name, with the straight alpha its pass's blend wants.
// - The TextMeshPro SDF shaders: Radical's own, written from the documented behaviour of TMP's atlas, mesh and
//   material properties (see "TextMeshPro SDF" below). The TMP package's shader code is under the Unity Companion
//   License, not MIT, and none of it is used.
//
// All are standalone Cg with no UnityCG.cginc, in these conventions:
//
// - Constants have the names of the game's reflection data, so the renderer's constant buffers reach them by name.
//   Matrices are declared as four float4 columns (a constant buffer's column_major registers), and the object
//   transform is written as Unity's FXC output computes it: c0 * x + c1 * y + c2 * z + c3 (render/dxbc_scan.h), so the
//   batcher's CPU transform matches it.
// - HAS_<name> is defined for each constant the game's program has. A program reads an optional one only then, and
//   otherwise uses the property's default from the shader's Properties block.
// - Keywords are defined as the variant has them (UNITY_UI_CLIP_RECT, UNITY_UI_ALPHACLIP, PIXELSNAP_ON,
//   ETC1_EXTERNAL_ALPHA, OUTLINE_ON, UNDERLAY_ON, UNDERLAY_INNER, GLOW_ON).
// - Colour arithmetic in fragment programs is half precision, as Unity's own sources write it (fixed4 and half4, which
//   Unity's PS Vita compiler made half): texture results, vertex colours and what is computed from them. Texture
//   coordinates, clip-rect pixel distances and the SDF math stay float. On the Vita's GPU a float4 texture result
//   costs about twice the half one: a 960x544 Sprites/Default pass 0.79 ms against 0.63 ms, two textures 1.25 against
//   0.81 (hosts/vita/gpu_bench.cpp). Uniforms stay float; the programs convert them.
// - Radical renders in gamma space, so UI/Default's _UIVertexColorAlwaysGammaSpace changes nothing.
// - Blending, depth and colour masks are the pass's render state, which the renderer applies from the game's own
//   shader data; a program writes the colour that state expects (premultiplied for Sprites/Default, UI/Default, the
//   TMP SDF shaders and Particles/Alpha Blended Premultiply; straight for TextMeshPro/Sprite and the others).
//
// Not done: fog (the legacy particle and unlit shaders' multi_compile_fog), soft particles (SOFTPARTICLES_ON: no depth
// texture), instancing (INSTANCING_ON), TMP's BEVEL_ON (drawn without the bevel's lighting), and a linear colour space.
#include "render/program_source.h"

namespace radical::render {

namespace {

// --- shared pieces -------------------------------------------------------------------------------------------------

// The object transform: glstate_matrix_mvp for Unity 5.3-origin shaders that bind it directly, else
// unity_ObjectToWorld and unity_MatrixVP as Unity 6's UnityObjectToClipPos compiles.
const char* kObjectToClip = R"(
#ifdef HAS_glstate_matrix_mvp
uniform float4 glstate_matrix_mvp[4];
float4 object_to_clip(float3 p) {
    float4 c = glstate_matrix_mvp[0] * p.x;
    c = glstate_matrix_mvp[1] * p.y + c;
    c = glstate_matrix_mvp[2] * p.z + c;
    return c + glstate_matrix_mvp[3];
}
#else
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
float4 object_to_clip(float3 p) {
    float4 w = unity_ObjectToWorld[0] * p.x;
    w = unity_ObjectToWorld[1] * p.y + w;
    w = unity_ObjectToWorld[2] * p.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    return c;
}
#endif
)";

// The size of a screen pixel in clip space over w, per axis, as UI/Default (UI-Default.shader) computes it:
// w / abs(mul((float2x2)UNITY_MATRIX_P, _ScreenParams.xy)). Without the projection or the screen size (a program that
// doesn't have them), the Vita's screen in an orthographic projection.
const char* kPixelSize = R"(
#ifdef HAS_glstate_matrix_projection
uniform float4 glstate_matrix_projection[4];
#endif
#ifdef HAS__ScreenParams
uniform float4 _ScreenParams;
#endif
float2 clip_pixel_size(float4 clip) {
#if defined(HAS_glstate_matrix_projection) && defined(HAS__ScreenParams)
    float2 s = glstate_matrix_projection[0].xy * _ScreenParams.x + glstate_matrix_projection[1].xy * _ScreenParams.y;
    return clip.w / abs(s);
#else
    return clip.w * float2(1.0 / 480.0, 1.0 / 272.0);
#endif
}
)";

// --- Hidden/BlitCopy and the textured unlit shaders ----------------------------------------------------------------

// The position through unity_ObjectToWorld and unity_MatrixVP, the UV passed on (transformed by _MainTex_ST when the
// program has it). Hidden/BlitCopy's vertex program; its text is kept as it was when T2D's texture pack pinned its
// digest (t2d-radical tools/atlas-repack/programs.py).
const char* kTexturedVertex = R"(
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
#ifdef HAS__MainTex_ST
uniform float4 _MainTex_ST;
#endif
void main(float3 position : POSITION, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float2 o_texcoord : TEXCOORD0) {
    float4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    o_position = c;
#ifdef HAS__MainTex_ST
    o_texcoord = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_texcoord = texcoord;
#endif
}
)";

// Hidden/BlitCopy: the texture times _Color when the program has it. Pinned like kTexturedVertex.
const char* kBlitFragment = R"(
uniform sampler2D _MainTex;
#ifdef HAS__Color
uniform float4 _Color;
#endif
float4 main(float2 texcoord : TEXCOORD0) : COLOR {
#ifdef HAS__Color
    return tex2D(_MainTex, texcoord) * _Color;
#else
    return tex2D(_MainTex, texcoord);
#endif
}
)";

// Unlit/Texture and Unlit/Transparent: the texture.
const char* kUnlitTextureFragment = R"(
uniform sampler2D _MainTex;
half4 main(float2 texcoord : TEXCOORD0) : COLOR {
    return (half4)tex2D(_MainTex, texcoord);
}
)";

// Unlit/Transparent Cutout: the texture, discarded below _Cutoff.
const char* kUnlitCutoutFragment = R"(
uniform sampler2D _MainTex;
#ifdef HAS__Cutoff
uniform float _Cutoff;
#else
#define _Cutoff 0.5
#endif
half4 main(float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = (half4)tex2D(_MainTex, texcoord);
    clip(c.a - (half)_Cutoff);
    return c;
}
)";

// Unlit/Color: the position only, and _Color.
const char* kPositionVertex = R"(
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
void main(float3 position : POSITION, out float4 o_position : POSITION) {
    float4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    o_position = c;
}
)";

const char* kUnlitColorFragment = R"(
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
half4 main() : COLOR {
    return (half4)_Color;
}
)";

// --- Hidden/Internal-Colored ---------------------------------------------------------------------------------------

// The vertex colour times _Color.
const char* kColoredVertex = R"(
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
#ifdef HAS__Color
uniform float4 _Color;
#endif
void main(float3 position : POSITION, float4 color : COLOR,
          out float4 o_position : POSITION, out float4 o_color : COLOR0) {
    float4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    o_position = c;
#ifdef HAS__Color
    o_color = color * _Color;
#else
    o_color = color;
#endif
}
)";

const char* kColoredFragment = R"(
float4 main(float4 color : COLOR0) : COLOR {
    return color;
}
)";

// --- vertex colour and texture: GUI/Text Shader and the legacy particles ---------------------------------------------

// The vertex colour times a tint (TINT: a uniform name or a constant), and the UV through _MainTex_ST.
const char* kTintedVertexBody = R"(
#ifdef HAS__MainTex_ST
uniform float4 _MainTex_ST;
#endif
void main(float3 position : POSITION, float4 color : COLOR, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float2 o_texcoord : TEXCOORD0) {
    o_position = object_to_clip(position);
    o_color = color * TINT;
#ifdef HAS__MainTex_ST
    o_texcoord = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_texcoord = texcoord;
#endif
}
)";

const char* kColorTint = R"(
#ifdef HAS__Color
uniform float4 _Color;
#define TINT _Color
#else
#define TINT float4(1.0, 1.0, 1.0, 1.0)
#endif
)";

const char* kParticleTint = R"(
#ifdef HAS__TintColor
uniform float4 _TintColor;
#define TINT _TintColor
#else
#define TINT float4(0.5, 0.5, 0.5, 0.5)
#endif
)";

const char* kNoTint = R"(
#define TINT float4(1.0, 1.0, 1.0, 1.0)
)";

// GUI/Text Shader: the colour, with the font texture's alpha.
const char* kGuiTextFragment = R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = color;
    c.a *= (half)tex2D(_MainTex, texcoord).a;
    return c;
}
)";

// Particles/Alpha Blended: twice the tinted colour times the texture, alpha clamped (Unity's fix for HDR targets).
const char* kParticleAlphaFragment = R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = half(2.0) * color * (half4)tex2D(_MainTex, texcoord);
    c.a = saturate(c.a);
    return c;
}
)";

// Particles/Additive: the tint applies here, not in the vertex program.
const char* kParticleAdditiveFragment = R"(
uniform sampler2D _MainTex;
#ifdef HAS__TintColor
uniform float4 _TintColor;
#else
#define _TintColor float4(0.5, 0.5, 0.5, 0.5)
#endif
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = half(2.0) * color * (half4)_TintColor * (half4)tex2D(_MainTex, texcoord);
    c.a = saturate(c.a);
    return c;
}
)";

// Mobile/Particles/Additive and Alpha Blended (fixed function: "combine texture * primary"): texture times colour.
const char* kTextureTimesColorFragment = R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    return (half4)tex2D(_MainTex, texcoord) * color;
}
)";

// Particles/Alpha Blended Premultiply: colour times texture, premultiplied by the vertex alpha.
const char* kParticlePremultiplyFragment = R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    return color * (half4)tex2D(_MainTex, texcoord) * color.a;
}
)";

// Particles/Additive (Soft): texture times vertex colour, premultiplied by its own alpha (Blend One OneMinusSrcColor).
const char* kParticleAdditiveSoftFragment = R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = (half4)tex2D(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    return c;
}
)";

// --- Sprites/Default -----------------------------------------------------------------------------------------------

// The vertex colour times _Color and _RendererColor, the position flipped by _Flip, snapped to pixels with
// PIXELSNAP_ON. The UV is passed as it is (Sprites/Default has no _MainTex_ST).
const char* kSpriteVertexBody = R"(
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__RendererColor
uniform float4 _RendererColor;
#else
#define _RendererColor float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Flip
uniform float2 _Flip;
#else
#define _Flip float2(1.0, 1.0)
#endif
#if defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
uniform float4 _ScreenParams;
#endif
void main(float3 position : POSITION, float4 color : COLOR, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float2 o_texcoord : TEXCOORD0) {
    float4 c = object_to_clip(float3(position.xy * _Flip, position.z));
#if defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
    float2 half_size = _ScreenParams.xy * 0.5;
    c.xy = round(c.xy / c.w * half_size) / half_size * c.w;
#endif
    o_position = c;
    o_color = color * _Color * _RendererColor;
    o_texcoord = texcoord;
}
)";

// The texture (with ETC1_EXTERNAL_ALPHA, its alpha from _AlphaTex) times the colour, premultiplied.
const char* kSpriteFragment = R"(
uniform sampler2D _MainTex;
#ifdef ETC1_EXTERNAL_ALPHA
uniform sampler2D _AlphaTex;
#ifdef HAS__EnableExternalAlpha
uniform float _EnableExternalAlpha;
#else
#define _EnableExternalAlpha 0.0
#endif
#endif
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 t = (half4)tex2D(_MainTex, texcoord);
#ifdef ETC1_EXTERNAL_ALPHA
    t.a = lerp(t.a, (half)tex2D(_AlphaTex, texcoord).r, (half)_EnableExternalAlpha);
#endif
    half4 c = t * color;
    c.rgb *= c.a;
    return c;
}
)";

// Sprites/Mask: the sprite's texture discarded below _Cutoff, and _Color where it stays (the pass writes the stencil).
const char* kSpriteMaskFragment = R"(
uniform sampler2D _MainTex;
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 0.2)
#endif
#ifdef HAS__Cutoff
uniform float _Cutoff;
#else
#define _Cutoff 0.0
#endif
#ifdef ETC1_EXTERNAL_ALPHA
uniform sampler2D _AlphaTex;
#ifdef HAS__EnableExternalAlpha
uniform float _EnableExternalAlpha;
#else
#define _EnableExternalAlpha 0.0
#endif
#endif
half4 main(float2 texcoord : TEXCOORD0) : COLOR {
    half4 t = (half4)tex2D(_MainTex, texcoord);
#ifdef ETC1_EXTERNAL_ALPHA
    t.a = lerp(t.a, (half)tex2D(_AlphaTex, texcoord).r, (half)_EnableExternalAlpha);
#endif
    clip(t.a - (half)_Cutoff);
    return (half4)_Color;
}
)";

// --- Sprites/Diffuse and Legacy Shaders/Diffuse (ForwardBase pass 0, ForwardAdd pass 1) ----------------------------
//
// Written from the behaviour of Unity's built-in Sprites-Diffuse.shader and Normal-Diffuse.shader (MIT):
// - Pass 0 (ForwardBase): main directional light (_WorldSpaceLightPos0, _LightColor0), spherical harmonics ambient
//   (unity_SHAr..C, evaluated in linear space and converted to gamma), and optional 4 vertex point lights
//   (VERTEXLIGHT_ON: unity_4LightPos*, unity_4LightAtten0, unity_LightColor) with range fade matching Unity's LUT.
// - Pass 1 (ForwardAdd): one additive per-pixel light (POINT, SPOT, POINT_COOKIE, DIRECTIONAL_COOKIE, DIRECTIONAL).
//   Affine unity_WorldToLight * world_pos and range-normalized light vectors run in the vertex shader (via GXM
//   cross-stage uniforms when only in FS reflection), and non-cookie POINT/SPOT use pure-half analytic falloff
//   matching Unity's 1/(1+25*d^2) + fade and soft spot cone (zero dependent texture reads, zero sqrt on SGX543).
// RADICAL_DIFFUSE_SPRITE enables sprite colour/flip/PIXELSNAP_ON/ETC1_EXTERNAL_ALPHA, fixed (0, 0, -1) object normal,
// and premultiplied albedo; without it (Legacy Shaders/Diffuse) the mesh normal and straight albedo with fragment
// _Color are used. RADICAL_DIFFUSE_ADD selects ForwardAdd (pass 1) instead of ForwardBase (pass 0).
const char* kDiffuseVertex = R"(
uniform float4 unity_ObjectToWorld[4];
#ifdef HAS_glstate_matrix_mvp
uniform float4 glstate_matrix_mvp[4];
#else
uniform float4 unity_MatrixVP[4];
#endif
#ifdef HAS_unity_WorldToObject
uniform float4 unity_WorldToObject[4];
#endif
#ifdef HAS__MainTex_ST
uniform float4 _MainTex_ST;
#endif
#ifdef RADICAL_DIFFUSE_SPRITE
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__RendererColor
uniform float4 _RendererColor;
#else
#define _RendererColor float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Flip
uniform float2 _Flip;
#else
#define _Flip float2(1.0, 1.0)
#endif
#if defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
uniform float4 _ScreenParams;
#endif
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
#ifdef HAS__LightMatrix0
uniform float4 _LightMatrix0[4];
#define RADICAL_VS_WORLD_TO_LIGHT _LightMatrix0
#else
uniform float4 unity_WorldToLight[4];
#define RADICAL_VS_WORLD_TO_LIGHT unity_WorldToLight
#endif
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
uniform float4 _WorldSpaceLightPos0;
#endif
#else
#ifdef HAS_unity_SHAr
uniform float4 unity_SHAr;
uniform float4 unity_SHAg;
uniform float4 unity_SHAb;
#endif
#ifdef HAS_unity_SHBr
uniform float4 unity_SHBr;
uniform float4 unity_SHBg;
uniform float4 unity_SHBb;
#endif
#ifdef HAS_unity_SHC
uniform float4 unity_SHC;
#endif
#if defined(VERTEXLIGHT_ON) && defined(HAS_unity_4LightPosX0)
uniform float4 unity_4LightPosX0;
uniform float4 unity_4LightPosY0;
uniform float4 unity_4LightPosZ0;
uniform float4 unity_4LightAtten0;
uniform float4 unity_LightColor[4];
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(RADICAL_SPRITE_GRID)
uniform float4 _GridST;
uniform float4 _WorldSpaceLightPos0;
uniform float4 _LightColor0;
#endif
#endif

void main(float3 position : POSITION,
#ifndef RADICAL_DIFFUSE_SPRITE
          float3 normal : NORMAL,
#else
          float4 color : COLOR,
#endif
          float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION,
          out float2 o_uv : TEXCOORD0,
#ifdef RADICAL_DIFFUSE_SPRITE
          out float4 o_color : COLOR0,
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && !defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_SPRITE_GRID)
          out float2 o_grid_uv : TEXCOORD1
#elif !defined(RADICAL_DIFFUSE_ADD) || !defined(RADICAL_DIFFUSE_SPRITE) || (!defined(POINT) && !defined(SPOT))
          out float3 o_world_normal : TEXCOORD1
#else
          out float4 o_aux : TEXCOORD1
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(POINT)
          , out float3 o_light_coord : TEXCOORD2
#elif defined(RADICAL_DIFFUSE_SPRITE) && defined(SPOT)
          , out float3 o_light_coord : TEXCOORD2
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
          , out float3 o_to_light : TEXCOORD2
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
          , out float3 o_light_coord : TEXCOORD3
#endif
#endif
#else
          , out float3 o_indirect : TEXCOORD2
#endif
          ) {
#ifdef RADICAL_DIFFUSE_SPRITE
    float3 p = float3(position.xy * _Flip, position.z);
    float3 obj_n = float3(0.0, 0.0, -1.0);
#else
    float3 p = position;
    float3 obj_n = normal;
#endif
    float4 w = unity_ObjectToWorld[0] * p.x;
    w = unity_ObjectToWorld[1] * p.y + w;
    w = unity_ObjectToWorld[2] * p.z + w;
    w = w + unity_ObjectToWorld[3];
#ifdef HAS_glstate_matrix_mvp
    float4 c = glstate_matrix_mvp[0] * p.x;
    c = glstate_matrix_mvp[1] * p.y + c;
    c = glstate_matrix_mvp[2] * p.z + c;
    c = c + glstate_matrix_mvp[3];
#else
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
#endif
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(PIXELSNAP_ON) && defined(HAS__ScreenParams)
    float2 half_size = _ScreenParams.xy * 0.5;
    c.xy = round(c.xy / c.w * half_size) / half_size * c.w;
#endif
    o_position = c;
#ifdef HAS__MainTex_ST
    o_uv = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_uv = texcoord;
#endif
#ifdef RADICAL_DIFFUSE_SPRITE
    o_color = color * _Color * _RendererColor;
#endif
#ifdef HAS_unity_WorldToObject
    float3 wn = float3(dot(obj_n, unity_WorldToObject[0].xyz),
                       dot(obj_n, unity_WorldToObject[1].xyz),
                       dot(obj_n, unity_WorldToObject[2].xyz));
    wn *= rsqrt(max(dot(wn, wn), 1e-12));
#else
    float3 wn = obj_n;
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(POINT)
    float inv_r = length(RADICAL_VS_WORLD_TO_LIGHT[0].xyz);
    o_aux = float4(dot(wn, _WorldSpaceLightPos0.xyz - w.xyz) * inv_r, 0.0, 0.0, 0.0);
    o_light_coord = RADICAL_VS_WORLD_TO_LIGHT[0].xyz * w.x +
                    RADICAL_VS_WORLD_TO_LIGHT[1].xyz * w.y +
                    RADICAL_VS_WORLD_TO_LIGHT[2].xyz * w.z +
                    RADICAL_VS_WORLD_TO_LIGHT[3].xyz;
#elif defined(RADICAL_DIFFUSE_SPRITE) && defined(SPOT)
    float inv_r = length(float3(RADICAL_VS_WORLD_TO_LIGHT[0].z,
                                RADICAL_VS_WORLD_TO_LIGHT[1].z,
                                RADICAL_VS_WORLD_TO_LIGHT[2].z));
    float3 tl = (_WorldSpaceLightPos0.xyz - w.xyz) * inv_r;
    o_aux = float4(tl, dot(wn, tl));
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
    float3 indirect = float3(0.0, 0.0, 0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr) || defined(HAS_unity_SHC)
    float3 sh_sum = float3(0.0, 0.0, 0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr)
    float4 n4 = float4(wn, 1.0);
#endif
#ifdef HAS_unity_SHAr
    sh_sum += float3(dot(unity_SHAr, n4), dot(unity_SHAg, n4), dot(unity_SHAb, n4));
#endif
#ifdef HAS_unity_SHBr
    float4 vB = n4.xyzz * n4.yzzx;
    sh_sum += float3(dot(unity_SHBr, vB), dot(unity_SHBg, vB), dot(unity_SHBb, vB));
#endif
#ifdef HAS_unity_SHC
    sh_sum += unity_SHC.rgb * (wn.x * wn.x - wn.y * wn.y);
#endif
    float3 sh_lin = max(sh_sum, float3(1e-6, 1e-6, 1e-6));
    indirect += max(1.055 * pow(sh_lin, float3(0.416666667, 0.416666667, 0.416666667)) - 0.055, float3(0.0, 0.0, 0.0));
#endif
#if defined(VERTEXLIGHT_ON) && defined(HAS_unity_4LightPosX0)
    float4 toX = unity_4LightPosX0 - w.x;
    float4 toY = unity_4LightPosY0 - w.y;
    float4 toZ = unity_4LightPosZ0 - w.z;
    float4 lenSq = max(toX * toX + toY * toY + toZ * toZ, 1e-6);
    float4 ndl = max(0.0, toX * wn.x + toY * wn.y + toZ * wn.z) * rsqrt(lenSq);
    float4 d2n = lenSq * unity_4LightAtten0 * 0.04;
    float4 fade = saturate((1.0 - d2n) * 2.7777778);
    float4 diff = (ndl * fade) / (1.0 + lenSq * unity_4LightAtten0);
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
)";

const char* kDiffuseFragment = R"(
uniform sampler2D _MainTex;
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(ETC1_EXTERNAL_ALPHA)
uniform sampler2D _AlphaTex;
#ifdef HAS__EnableExternalAlpha
uniform float _EnableExternalAlpha;
#else
#define _EnableExternalAlpha 0.0
#endif
#endif
#ifndef RADICAL_DIFFUSE_SPRITE
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#endif
#if !defined(RADICAL_DIFFUSE_ADD) || (!defined(SPOT) && !defined(POINT) && !defined(POINT_COOKIE))
#ifdef HAS__WorldSpaceLightPos0
uniform float4 _WorldSpaceLightPos0;
#else
#define _WorldSpaceLightPos0 float4(0.0, 0.0, 1.0, 0.0)
#endif
#endif
#ifdef HAS__LightColor0
uniform float4 _LightColor0;
#else
#define _LightColor0 float4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_SPOT_COOKIE) || defined(DIRECTIONAL_COOKIE)
uniform sampler2D _LightTexture0;
#endif
#if defined(POINT_COOKIE)
uniform sampler2D _LightTextureB0;
#endif
#if defined(SPOT) || defined(POINT)
half analytic_atten(half d2) {
    half hd2 = min(d2, half(1.0));
    return saturate((half(1.0) - hd2) * half(2.7777778)) / (half(1.0) + half(25.0) * hd2);
}
#endif
#endif

half4 main(float2 uv : TEXCOORD0,
#ifdef RADICAL_DIFFUSE_SPRITE
           half4 color : COLOR0,
#endif
#if !defined(RADICAL_DIFFUSE_ADD) || !defined(RADICAL_DIFFUSE_SPRITE) || (!defined(POINT) && !defined(SPOT))
           float3 world_normal : TEXCOORD1
#else
           float4 aux : TEXCOORD1
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_DIFFUSE_SPRITE) && (defined(POINT) || defined(SPOT))
           , float3 light_coord : TEXCOORD2
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
           , float3 to_light : TEXCOORD2
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
           , float3 light_coord : TEXCOORD3
#endif
#endif
#else
           , half3 indirect : TEXCOORD2
#endif
           ) : COLOR {
    half4 t = (half4)tex2D(_MainTex, uv);
#if defined(RADICAL_DIFFUSE_SPRITE) && defined(ETC1_EXTERNAL_ALPHA)
    t.a = lerp(t.a, (half)tex2D(_AlphaTex, uv).r, (half)_EnableExternalAlpha);
#endif
#if defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_DIFFUSE_SPRITE) && defined(POINT)
    half4 c = t * color;
    float d2f = dot(light_coord, light_coord);
    half atten = analytic_atten((half)min(d2f, 1.0));
    half ndotl = (half)saturate(aux.x * rsqrt(max(d2f, 1e-12)));
    half3 lit = c.rgb * (c.a * ndotl * atten) * (half3)_LightColor0.rgb;
    return half4(lit, c.a);
#elif defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_DIFFUSE_SPRITE) && defined(SPOT) && !defined(RADICAL_SPOT_COOKIE)
    half4 c = t * color;
    float d2f = dot(light_coord, light_coord);
    half atten = analytic_atten((half)min(d2f, 1.0));
    float inv_z = 2.0 / max(light_coord.z, 1e-4);
    half2 cxy = (half2)saturate(abs(light_coord.xy * inv_z));
    half u = saturate((half(1.0) - dot(cxy, cxy)) * half(1.3333333));
    half cookie = u * u * (half(3.0) - half(2.0) * u) * (light_coord.z > 0.0 ? half(1.0) : half(0.0));
    half ndotl = (half)saturate(aux.w * rsqrt(max(dot(aux.xyz, aux.xyz), 1e-12)));
    half3 lit = c.rgb * (c.a * ndotl * atten * cookie) * (half3)_LightColor0.rgb;
    return half4(lit, c.a);
#elif defined(RADICAL_DIFFUSE_ADD) && defined(RADICAL_DIFFUSE_SPRITE) && defined(RADICAL_SPOT_COOKIE)
    half4 c = t * color;
    float d2f = dot(light_coord, light_coord);
    half cookie = (light_coord.z > 0.0) ? (half)tex2D(_LightTexture0, light_coord.xy / light_coord.z + 0.5).a : half(0.0);
    half atten = cookie * analytic_atten((half)min(d2f, 1.0));
    half ndotl = (half)saturate(aux.w * rsqrt(max(dot(aux.xyz, aux.xyz), 1e-12)));
    half3 lit = c.rgb * (c.a * ndotl * atten) * (half3)_LightColor0.rgb;
    return half4(lit, c.a);
#else
#ifdef RADICAL_DIFFUSE_SPRITE
    half4 c = t * color;
    half3 albedo = c.rgb * c.a;
    half alpha = c.a;
    half3 wn = (half3)world_normal;
#else
    half4 c = t * (half4)_Color;
    half3 albedo = c.rgb;
    half alpha = c.a;
    half3 wn = (half3)(world_normal * rsqrt(max(dot(world_normal, world_normal), 1e-12)));
#endif
#ifndef RADICAL_DIFFUSE_ADD
    half ndotl = max(half(0.0), dot(wn, (half3)_WorldSpaceLightPos0.xyz));
    half3 lit = albedo * ((half3)_LightColor0.rgb * ndotl + indirect);
    return half4(lit, alpha);
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
    half3 ldir = (half3)(to_light * rsqrt(max(dot(to_light, to_light), 1e-12)));
#else
    half3 ldir = (half3)(_WorldSpaceLightPos0.xyz *
                         rsqrt(max(dot(_WorldSpaceLightPos0.xyz, _WorldSpaceLightPos0.xyz), 1e-12)));
#endif
#if defined(SPOT) && !defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    half atten = analytic_atten((half)min(d2f, 1.0));
    float inv_z = 2.0 / max(light_coord.z, 1e-4);
    half2 cxy = (half2)saturate(abs(light_coord.xy * inv_z));
    half u = saturate((half(1.0) - dot(cxy, cxy)) * half(1.3333333));
    half cookie = u * u * (half(3.0) - half(2.0) * u) * (light_coord.z > 0.0 ? half(1.0) : half(0.0));
    atten *= cookie;
#elif defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    half cookie = (light_coord.z > 0.0) ? (half)tex2D(_LightTexture0, light_coord.xy / light_coord.z + 0.5).a : half(0.0);
    half atten = cookie * analytic_atten((half)min(d2f, 1.0));
#elif defined(POINT)
    float d2f = dot(light_coord, light_coord);
    half atten = analytic_atten((half)min(d2f, 1.0));
#elif defined(POINT_COOKIE)
    float d2 = dot(light_coord, light_coord);
    half atten = (half)tex2D(_LightTextureB0, float2(d2, d2)).a;
#elif defined(DIRECTIONAL_COOKIE)
    half atten = (half)tex2D(_LightTexture0, light_coord.xy).a;
#else
    half atten = half(1.0);
#endif
    half ndotl = max(half(0.0), dot(wn, ldir));
    half3 lit = albedo * (half3)_LightColor0.rgb * (ndotl * atten);
    return half4(lit, alpha);
#endif
#endif
}
)";

// --- Legacy Shaders/Transparent/Cutout/Diffuse (ForwardBase/Add) and Legacy Deferred PrePassBase/Final -------------

const char* kDiffuseCutoutFragment = R"(
uniform sampler2D _MainTex;
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Cutoff
uniform float _Cutoff;
#else
#define _Cutoff 0.5
#endif
#if !defined(RADICAL_DIFFUSE_ADD) || (!defined(SPOT) && !defined(POINT) && !defined(POINT_COOKIE))
#ifdef HAS__WorldSpaceLightPos0
uniform float4 _WorldSpaceLightPos0;
#else
#define _WorldSpaceLightPos0 float4(0.0, 0.0, 1.0, 0.0)
#endif
#endif
#ifdef HAS__LightColor0
uniform float4 _LightColor0;
#else
#define _LightColor0 float4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef RADICAL_DIFFUSE_ADD
#if defined(RADICAL_SPOT_COOKIE) || defined(DIRECTIONAL_COOKIE)
uniform sampler2D _LightTexture0;
#endif
#if defined(POINT_COOKIE)
uniform sampler2D _LightTextureB0;
#endif
#if defined(SPOT) || defined(POINT)
half analytic_atten(half d2) {
    half hd2 = min(d2, half(1.0));
    return saturate((half(1.0) - hd2) * half(2.7777778)) / (half(1.0) + half(25.0) * hd2);
}
#endif
#endif

half4 main(float2 uv : TEXCOORD0,
           float3 world_normal : TEXCOORD1
#ifdef RADICAL_DIFFUSE_ADD
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
           , float3 to_light : TEXCOORD2
#endif
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE) || defined(DIRECTIONAL_COOKIE)
           , float3 light_coord : TEXCOORD3
#endif
#else
           , half3 indirect : TEXCOORD2
#endif
           ) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv) * (half4)_Color;
    clip(c.a - (half)_Cutoff);
    half3 wn = (half3)(world_normal * rsqrt(max(dot(world_normal, world_normal), 1e-12)));
#ifndef RADICAL_DIFFUSE_ADD
    half ndotl = max(half(0.0), dot(wn, (half3)_WorldSpaceLightPos0.xyz));
    half3 lit = c.rgb * ((half3)_LightColor0.rgb * ndotl + indirect);
    return half4(lit, c.a);
#else
#if defined(SPOT) || defined(POINT) || defined(POINT_COOKIE)
    half3 ldir = (half3)(to_light * rsqrt(max(dot(to_light, to_light), 1e-12)));
#else
    half3 ldir = (half3)(_WorldSpaceLightPos0.xyz *
                         rsqrt(max(dot(_WorldSpaceLightPos0.xyz, _WorldSpaceLightPos0.xyz), 1e-12)));
#endif
#if defined(SPOT) && !defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    half atten = analytic_atten((half)min(d2f, 1.0));
    float inv_z = 2.0 / max(light_coord.z, 1e-4);
    half2 cxy = (half2)saturate(abs(light_coord.xy * inv_z));
    half u = saturate((half(1.0) - dot(cxy, cxy)) * half(1.3333333));
    half cookie = u * u * (half(3.0) - half(2.0) * u) * (light_coord.z > 0.0 ? half(1.0) : half(0.0));
    atten *= cookie;
#elif defined(RADICAL_SPOT_COOKIE)
    float d2f = dot(light_coord, light_coord);
    half cookie = (light_coord.z > 0.0) ? (half)tex2D(_LightTexture0, light_coord.xy / light_coord.z + 0.5).a : half(0.0);
    half atten = cookie * analytic_atten((half)min(d2f, 1.0));
#elif defined(POINT)
    float d2f = dot(light_coord, light_coord);
    half atten = analytic_atten((half)min(d2f, 1.0));
#elif defined(POINT_COOKIE)
    float d2 = dot(light_coord, light_coord);
    half atten = (half)tex2D(_LightTextureB0, float2(d2, d2)).a;
#elif defined(DIRECTIONAL_COOKIE)
    half atten = (half)tex2D(_LightTexture0, light_coord.xy).a;
#else
    half atten = half(1.0);
#endif
    half ndotl = max(half(0.0), dot(wn, ldir));
    half3 lit = c.rgb * (half3)_LightColor0.rgb * (ndotl * atten);
    return half4(lit, c.a);
#endif
}
)";

// Legacy Deferred PrePassBase (pass 2): writes world-space normal encoded to [0, 1] in RGB and specular power 0 in A.
// RADICAL_PREPASS_CUTOUT samples _MainTex and clips alpha against _Cutoff.
const char* kPrePassBaseVertexBody = R"(
#ifdef HAS_unity_WorldToObject
uniform float4 unity_WorldToObject[4];
#endif
#if defined(RADICAL_PREPASS_CUTOUT) && defined(HAS__MainTex_ST)
uniform float4 _MainTex_ST;
#endif
void main(float3 position : POSITION, float3 normal : NORMAL
#ifdef RADICAL_PREPASS_CUTOUT
          , float2 texcoord : TEXCOORD0
#endif
          , out float4 o_position : POSITION
#ifdef RADICAL_PREPASS_CUTOUT
          , out float2 o_uv : TEXCOORD0
#endif
          , out float3 o_world_normal : TEXCOORD1) {
    o_position = object_to_clip(position);
#ifdef RADICAL_PREPASS_CUTOUT
#ifdef HAS__MainTex_ST
    o_uv = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_uv = texcoord;
#endif
#endif
#ifdef HAS_unity_WorldToObject
    float3 wn = float3(dot(normal, unity_WorldToObject[0].xyz),
                       dot(normal, unity_WorldToObject[1].xyz),
                       dot(normal, unity_WorldToObject[2].xyz));
    o_world_normal = wn * rsqrt(max(dot(wn, wn), 1e-12));
#else
    o_world_normal = normal;
#endif
}
)";

const char* kPrePassBaseFragment = R"(
#ifdef RADICAL_PREPASS_CUTOUT
uniform sampler2D _MainTex;
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__Cutoff
uniform float _Cutoff;
#else
#define _Cutoff 0.5
#endif
#endif
half4 main(
#ifdef RADICAL_PREPASS_CUTOUT
           float2 uv : TEXCOORD0,
#endif
           half3 world_normal : TEXCOORD1) : COLOR {
#ifdef RADICAL_PREPASS_CUTOUT
    half alpha = (half)tex2D(_MainTex, uv).a * (half)_Color.a;
    clip(alpha - (half)_Cutoff);
#endif
    half3 wn = world_normal * rsqrt(max(dot(world_normal, world_normal), half(1e-4)));
    return half4(wn * half(0.5) + half(0.5), half(0.0));
}
)";

// Legacy Deferred PrePassFinal (pass 3): samples _LightBuffer (decoding LDR exp2 when !UNITY_HDR_ON), adds
// LIGHTMAP_ON (including optional DIRLIGHTMAP_COMBINED) or SH/ambient indirect light, and modulates by albedo.
const char* kPrePassFinalVertexBody = R"(
#ifdef HAS__MainTex_ST
uniform float4 _MainTex_ST;
#endif
#ifdef HAS__ProjectionParams
uniform float4 _ProjectionParams;
#else
#define _ProjectionParams float4(1.0, 0.0, 0.0, 0.0)
#endif
#ifdef HAS_unity_WorldToObject
uniform float4 unity_WorldToObject[4];
#endif
#ifdef LIGHTMAP_ON
#ifdef HAS_unity_LightmapST
uniform float4 unity_LightmapST;
#endif
#else
#ifdef HAS_unity_SHAr
uniform float4 unity_SHAr;
uniform float4 unity_SHAg;
uniform float4 unity_SHAb;
#endif
#ifdef HAS_unity_SHBr
uniform float4 unity_SHBr;
uniform float4 unity_SHBg;
uniform float4 unity_SHBb;
#endif
#ifdef HAS_unity_SHC
uniform float4 unity_SHC;
#endif
#ifdef HAS_unity_Ambient
uniform float4 unity_Ambient;
#endif
#ifdef HAS_glstate_lightmodel_ambient
uniform float4 glstate_lightmodel_ambient;
#endif
#endif
void main(float3 position : POSITION, float3 normal : NORMAL, float2 texcoord0 : TEXCOORD0
#ifdef LIGHTMAP_ON
          , float2 texcoord1 : TEXCOORD1
#endif
          , out float4 o_position : POSITION, out float2 o_uv : TEXCOORD0, out float3 o_screen : TEXCOORD1
#ifdef LIGHTMAP_ON
          , out float2 o_lm_uv : TEXCOORD2
#ifdef DIRLIGHTMAP_COMBINED
          , out float3 o_world_normal : TEXCOORD3
#endif
#else
          , out float3 o_ambient : TEXCOORD2
#endif
          ) {
    float4 c = object_to_clip(position);
    o_position = c;
#ifdef HAS__MainTex_ST
    o_uv = texcoord0 * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_uv = texcoord0;
#endif
    o_screen = float3(c.x * 0.5 + c.w * 0.5, c.y * _ProjectionParams.x * 0.5 + c.w * 0.5, c.w);
#if !defined(LIGHTMAP_ON) || defined(DIRLIGHTMAP_COMBINED)
#ifdef HAS_unity_WorldToObject
    float3 wn = float3(dot(normal, unity_WorldToObject[0].xyz),
                       dot(normal, unity_WorldToObject[1].xyz),
                       dot(normal, unity_WorldToObject[2].xyz));
    wn *= rsqrt(max(dot(wn, wn), 1e-12));
#else
    float3 wn = normal;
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
    float3 ambient = float3(0.0, 0.0, 0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr) || defined(HAS_unity_SHC)
    float3 sh_sum = float3(0.0, 0.0, 0.0);
#if defined(HAS_unity_SHAr) || defined(HAS_unity_SHBr)
    float4 n4 = float4(wn, 1.0);
#endif
#ifdef HAS_unity_SHAr
    sh_sum += float3(dot(unity_SHAr, n4), dot(unity_SHAg, n4), dot(unity_SHAb, n4));
#endif
#ifdef HAS_unity_SHBr
    float4 vB = n4.xyzz * n4.yzzx;
    sh_sum += float3(dot(unity_SHBr, vB), dot(unity_SHBg, vB), dot(unity_SHBb, vB));
#endif
#ifdef HAS_unity_SHC
    sh_sum += unity_SHC.rgb * (wn.x * wn.x - wn.y * wn.y);
#endif
    float3 sh_lin = max(sh_sum, float3(1e-6, 1e-6, 1e-6));
    ambient += max(1.055 * pow(sh_lin, float3(0.416666667, 0.416666667, 0.416666667)) - 0.055, float3(0.0, 0.0, 0.0));
#elif defined(HAS_unity_Ambient)
    ambient = unity_Ambient.rgb;
#elif defined(HAS_glstate_lightmodel_ambient)
    ambient = glstate_lightmodel_ambient.rgb * 2.0;
#endif
    o_ambient = ambient;
#endif
}
)";

const char* kPrePassFinalFragment = R"(
uniform sampler2D _MainTex;
uniform sampler2D _LightBuffer;
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef RADICAL_PREPASS_CUTOUT
#ifdef HAS__Cutoff
uniform float _Cutoff;
#else
#define _Cutoff 0.5
#endif
#endif
#ifdef LIGHTMAP_ON
uniform sampler2D unity_Lightmap;
#ifdef HAS_unity_Lightmap_HDR
uniform float4 unity_Lightmap_HDR;
#endif
#ifdef DIRLIGHTMAP_COMBINED
uniform sampler2D unity_LightmapInd;
#endif
#endif
half4 main(float2 uv : TEXCOORD0, float3 screen : TEXCOORD1
#ifdef LIGHTMAP_ON
           , float2 lm_uv : TEXCOORD2
#ifdef DIRLIGHTMAP_COMBINED
           , half3 world_normal : TEXCOORD3
#endif
#else
           , half3 ambient : TEXCOORD2
#endif
           ) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv) * (half4)_Color;
#ifdef RADICAL_PREPASS_CUTOUT
    clip(c.a - (half)_Cutoff);
#endif
    half3 light = (half3)tex2Dproj(_LightBuffer, screen).rgb;
#ifndef UNITY_HDR_ON
    light = -log2(max(light, half3(half(0.001), half(0.001), half(0.001))));
#endif
#ifdef LIGHTMAP_ON
    half4 lm = (half4)tex2D(unity_Lightmap, lm_uv);
#ifdef HAS_unity_Lightmap_HDR
    half3 lm_rgb = (half)(unity_Lightmap_HDR.x * pow(max((float)lm.a, 1e-6), unity_Lightmap_HDR.y)) * lm.rgb;
#else
    half3 lm_rgb = lm.rgb * half(2.0);
#endif
#ifdef DIRLIGHTMAP_COMBINED
    half4 lmdir = (half4)tex2D(unity_LightmapInd, lm_uv);
    half3 wn = world_normal * rsqrt(max(dot(world_normal, world_normal), half(1e-4)));
    half hl = dot(wn, lmdir.xyz - half(0.5)) + half(0.5);
    lm_rgb *= hl / max(lmdir.w, half(1e-4));
#endif
    light += lm_rgb;
#else
    light += ambient;
#endif
    return half4(c.rgb * light, c.a);
}
)";

// --- UI/Default ----------------------------------------------------------------------------------------------------

// The vertex colour times _Color, the UV through _MainTex_ST, and for the clip rect the position's offset from the
// rect's centre (times two) and the edge's softness in pixels.
const char* kUiVertexBody = R"(
#ifdef HAS__Color
uniform float4 _Color;
#else
#define _Color float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__MainTex_ST
uniform float4 _MainTex_ST;
#endif
#ifdef HAS__ClipRect
uniform float4 _ClipRect;
#else
#define _ClipRect float4(-32767.0, -32767.0, 32767.0, 32767.0)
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
void main(float3 position : POSITION, float4 color : COLOR, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float2 o_texcoord : TEXCOORD0,
          out float4 o_mask : TEXCOORD1) {
    float4 c = object_to_clip(position);
    o_position = c;
    float2 pixel = clip_pixel_size(c);
    float4 rect = clamp(_ClipRect, -2e10, 2e10);
    o_mask = float4(position.xy * 2.0 - rect.xy - rect.zw,
                    0.25 / (0.25 * float2(_UIMaskSoftnessX, _UIMaskSoftnessY) + abs(pixel)));
#ifdef HAS__MainTex_ST
    o_texcoord = texcoord * _MainTex_ST.xy + _MainTex_ST.zw;
#else
    o_texcoord = texcoord;
#endif
    o_color = color * _Color;
}
)";

// The colour (its alpha rounded to 1/255 steps, as Unity's) times the texture plus _TextureSampleAdd, cut by the clip
// rect with UNITY_UI_CLIP_RECT, discarded when clear with UNITY_UI_ALPHACLIP, premultiplied by default (Unity 2020+
// UI/Default blends One OneMinusSrcAlpha). With RADICAL_UI_ETC1 (UI/DefaultETC1) the texture's alpha is _AlphaTex's
// red; with RADICAL_UI_STRAIGHT (TextMeshPro/Sprite, and Unity 5.x-2019.x UI/Default whose pass blends SrcAlpha
// OneMinusSrcAlpha) the colour stays straight so the hardware blend does not double-premultiply it.
const char* kUiFragment = R"(
uniform sampler2D _MainTex;
#ifdef RADICAL_UI_ETC1
uniform sampler2D _AlphaTex;
#endif
#ifdef HAS__TextureSampleAdd
uniform float4 _TextureSampleAdd;
#else
#define _TextureSampleAdd float4(0.0, 0.0, 0.0, 0.0)
#endif
#ifdef HAS__ClipRect
uniform float4 _ClipRect;
#else
#define _ClipRect float4(-32767.0, -32767.0, 32767.0, 32767.0)
#endif
half4 main(half4 color_in : COLOR0, float2 texcoord : TEXCOORD0, float4 mask : TEXCOORD1) : COLOR {
    half4 color = color_in;
    color.a = round(color.a * half(255.0)) * half(1.0 / 255.0);
#ifdef RADICAL_UI_ETC1
    color *= half4((half3)tex2D(_MainTex, texcoord).rgb, (half)tex2D(_AlphaTex, texcoord).r) + (half4)_TextureSampleAdd;
#else
    color *= (half4)tex2D(_MainTex, texcoord) + (half4)_TextureSampleAdd;
#endif
#ifdef UNITY_UI_CLIP_RECT
    float2 m = saturate((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw);
    color.a *= (half)(m.x * m.y);
#endif
#ifdef UNITY_UI_ALPHACLIP
    clip(color.a - half(0.001));
#endif
#ifndef RADICAL_UI_STRAIGHT
    color.rgb *= color.a;
#endif
    return color;
}
)";

// --- TextMeshPro SDF -----------------------------------------------------------------------------------------------
//
// Radical's own SDF text programs, written from what the TMP shaders are documented to draw rather than from their
// source (the TMP package's shaders are under the Unity Companion License, not MIT, and none of their code is used).
// What they rely on:
//
// - The atlas (TMP's font asset documentation): a glyph's signed distance field in the alpha channel, 0.5 on the
//   glyph's outline, rising inward and falling outward linearly. Alpha 0 to 1 spans _GradientScale texels (the
//   padding the atlas was generated with, plus one), so one unit of alpha is _GradientScale texels: the "distance
//   unit" below. A program turns it into screen pixels and ramps coverage over one pixel at each edge.
// - The mesh (Unity 6's com.unity.ugui 2.0, the vertex data a TMP text component writes): TEXCOORD0 is (u, v, 0,
//   glyph scale), the glyph scale negative for bold glyphs, and TEXCOORD1 the UV of the face and outline textures.
// - The material properties, as the TMP manual's SDF shader pages describe them. Face: _FaceColor tints the glyph and
//   the vertex colour tints it again; _FaceDilate (-1 to 1) moves the edge in or out by up to half the distance
//   range. Outline: a band _OutlineWidth thick (0 to 1, of the distance range) straddling the edge, in _OutlineColor;
//   _OutlineSoftness blurs the glyph's outer edge. Underlay: a copy of the glyph drawn under it, moved by
//   _UnderlayOffsetX/Y, grown by _UnderlayDilate and blurred by _UnderlaySoftness (UNDERLAY_ON), or seen through the
//   face where the moved copy is not (UNDERLAY_INNER). Glow (GLOW_ON): light added around a line _GlowOffset out from
//   the edge, reaching _GlowInner inward and _GlowOuter outward, its falloff shaped by _GlowPower, its colour and
//   strength _GlowColor. _ScaleRatioA, B and C are the factors TMP's material editor computes so that the face and
//   outline (A), the glow (B) and the underlay (C) stay inside the atlas's padding; _WeightNormal and _WeightBold
//   are the font's dilation for normal and bold glyphs, in quarters of _FaceDilate's unit; _Sharpness sharpens the
//   edges (the ramp gets 1 + _Sharpness times steeper); _PerspectiveFilter softens text seen at a glancing angle.
//
// Every effect is composed in the fragment program, premultiplied (TMP's SDF passes blend One OneMinusSrcAlpha). The
// vertex program passes the screen pixels per distance unit (the SSD variants work that out per pixel instead, from
// screen-space derivatives) and the face's dilation. The shapes of the glow's falloff and of a sub-pixel outline's
// fade are Radical's choice; no pixel of these programs has yet been compared with Unity's.

// The properties the programs read: a uniform when the game's program has the constant, else the property's default
// (the value a material that doesn't set it draws with).
const char* kTmpProperties = R"(
#ifdef HAS__FaceColor
uniform float4 _FaceColor;
#else
#define _FaceColor float4(1.0, 1.0, 1.0, 1.0)
#endif
#ifdef HAS__FaceDilate
uniform float _FaceDilate;
#else
#define _FaceDilate 0.0
#endif
#ifdef HAS__OutlineColor
uniform float4 _OutlineColor;
#else
#define _OutlineColor float4(0.0, 0.0, 0.0, 1.0)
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
uniform float4 _UnderlayColor;
#else
#define _UnderlayColor float4(0.0, 0.0, 0.0, 0.5)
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
uniform float4 _GlowColor;
#else
#define _GlowColor float4(0.0, 1.0, 0.0, 0.5)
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
uniform float4 _ClipRect;
#else
#define _ClipRect float4(-32767.0, -32767.0, 32767.0, 32767.0)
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
uniform float4 _FaceTex_ST;
#else
#define _FaceTex_ST float4(1.0, 1.0, 0.0, 0.0)
#endif
#ifdef HAS__OutlineTex_ST
uniform float4 _OutlineTex_ST;
#else
#define _OutlineTex_ST float4(1.0, 1.0, 0.0, 0.0)
#endif
#ifdef HAS__Time
uniform float4 _Time;
#else
#define _Time float4(0.0, 0.0, 0.0, 0.0)
#endif
)";

// The vertex program of all four TMP SDF shaders. RADICAL_TMP_TEXTURED (TextMeshPro/Distance Field and its SSD
// variant) adds the face and outline textures' UV.
const char* kTmpVertexBody = R"(
#if defined(HAS_glstate_matrix_mvp) && defined(HAS_unity_ObjectToWorld)
uniform float4 unity_ObjectToWorld[4];
#endif
#ifdef HAS_unity_WorldToObject
uniform float4 unity_WorldToObject[4];
#endif
#ifdef HAS__WorldSpaceCameraPos
uniform float3 _WorldSpaceCameraPos;
#endif

// Screen pixels per distance unit at this vertex: the atlas texels per object unit (the glyph scale, the mesh's) over
// the object units one screen pixel covers (clip_pixel_size, through _ScaleX/Y), times _GradientScale texels per unit
// and the sharpness. Under a perspective projection it drops toward (1 - _PerspectiveFilter) of that as the text
// turns edge-on to the camera, so the edges of slanted text soften instead of aliasing.
float pixels_per_unit(float4 clip_pos, float3 vert, float3 normal, float glyph_scale) {
    float2 pixel = clip_pixel_size(clip_pos) / float2(_ScaleX, _ScaleY);
    float ppu = abs(glyph_scale) * _GradientScale * (1.0 + _Sharpness) / length(pixel);
#if defined(HAS_glstate_matrix_projection) && defined(HAS_unity_WorldToObject) && defined(HAS__WorldSpaceCameraPos) && (!defined(HAS_glstate_matrix_mvp) || defined(HAS_unity_ObjectToWorld))
    if (glstate_matrix_projection[3].w == 0.0) {
        float3 world_normal = float3(dot(normal, unity_WorldToObject[0].xyz), dot(normal, unity_WorldToObject[1].xyz),
                                     dot(normal, unity_WorldToObject[2].xyz));
        float4 world = unity_ObjectToWorld[0] * vert.x + unity_ObjectToWorld[1] * vert.y +
                       unity_ObjectToWorld[2] * vert.z + unity_ObjectToWorld[3];
        float facing = abs(dot(normalize(world_normal), normalize(_WorldSpaceCameraPos - world.xyz)));
        ppu *= lerp(1.0 - _PerspectiveFilter, 1.0, facing);
    }
#endif
    return ppu;
}

// How far the face's edge moves outward, in distance units: _FaceDilate plus the font's weight for this glyph (bold
// glyphs have a negative glyph scale), within the ratio that keeps it inside the padding. Dilation 1 is half the range.
float face_dilation(float glyph_scale) {
    float weight = glyph_scale < 0.0 ? _WeightBold : _WeightNormal;
    return (_FaceDilate + weight * 0.25) * _ScaleRatioA * 0.5;
}

void main(float3 position : POSITION, float3 normal : NORMAL, float4 color : COLOR, float4 texcoord0 : TEXCOORD0
#ifdef RADICAL_TMP_TEXTURED
          , float2 texcoord1 : TEXCOORD1
#endif
          , out float4 o_position : POSITION, out float4 o_color : COLOR0, out float4 o_uv : TEXCOORD0,
          out float2 o_sdf : TEXCOORD1, out float4 o_mask : TEXCOORD2
#ifdef RADICAL_TMP_TEXTURED
          , out float4 o_textures : TEXCOORD3
#endif
          ) {
    float3 vert = float3(position.xy + float2(_VertexOffsetX, _VertexOffsetY), position.z);
    float4 clip_pos = object_to_clip(vert);
    o_position = clip_pos;
    o_color = color;
    // The underlay samples the atlas where the glyph would be without the offset: against it, by the offset in
    // distance units (_GradientScale texels each) over the atlas's size in texels.
    float2 underlay_shift = -float2(_UnderlayOffsetX / _TextureWidth, _UnderlayOffsetY / _TextureHeight) *
                            (_ScaleRatioC * _GradientScale);
    o_uv = float4(texcoord0.xy, texcoord0.xy + underlay_shift);
#ifdef RADICAL_TMP_SSD
    o_sdf = float2(0.0, face_dilation(texcoord0.w));
#else
    o_sdf = float2(pixels_per_unit(clip_pos, vert, normal, texcoord0.w), face_dilation(texcoord0.w));
#endif
    // The clip rect, as UI/Default's: the offset from the rect's centre (times two), and how sharply coverage falls
    // off past the edge, one pixel plus the material's softness (TMP's own and the RectMask2D's added).
    float4 rect = clamp(_ClipRect, -2e10, 2e10);
    float2 softness = float2(_UIMaskSoftnessX + _MaskSoftnessX, _UIMaskSoftnessY + _MaskSoftnessY);
    o_mask = float4(vert.xy * 2.0 - rect.xy - rect.zw, 0.25 / (0.25 * softness + abs(clip_pixel_size(clip_pos))));
#ifdef RADICAL_TMP_TEXTURED
    o_textures = float4(texcoord1 * _FaceTex_ST.xy + _FaceTex_ST.zw, texcoord1 * _OutlineTex_ST.xy + _OutlineTex_ST.zw);
#endif
}
)";

// The fragment program of all four. Without RADICAL_TMP_TEXTURED (the Mobile shaders) there are no face and outline
// textures and no glow, and the outline is drawn only with OUTLINE_ON.
const char* kTmpFragmentBody = R"(
uniform sampler2D _MainTex;
#ifdef RADICAL_TMP_TEXTURED
uniform sampler2D _FaceTex;
uniform sampler2D _OutlineTex;
#endif

// The share of a pixel inside an edge whose centre is `depth` screen pixels inside it: a ramp one pixel wide, and
// `blur` pixels wider, centred on the edge.
float coverage(float depth, float blur) {
    return saturate(depth / (1.0 + blur) + 0.5);
}

#ifdef RADICAL_TMP_SSD
// Screen pixels per distance unit from the screen-space derivatives of the atlas's V: the texels of the atlas one
// screen pixel spans are |dV/dx| + |dV/dy| times _TextureHeight.
float ssd_pixels_per_unit(float2 uv) {
    float texels = (abs(ddx(uv.y)) + abs(ddy(uv.y))) * _TextureHeight;
    return _GradientScale * (1.0 + _Sharpness) / max(texels, 1e-6);
}
#endif

half4 main(half4 color : COLOR0, float4 uv : TEXCOORD0, float2 sdf : TEXCOORD1, float4 mask : TEXCOORD2
#ifdef RADICAL_TMP_TEXTURED
           , float4 textures : TEXCOORD3
#endif
           ) : COLOR {
#ifdef RADICAL_TMP_SSD
    float ppu = ssd_pixels_per_unit(uv.xy);
#else
    float ppu = sdf.x;
#endif
    // The face's edge as an atlas alpha, and this pixel's depth inside it in screen pixels.
    float face_edge = 0.5 - sdf.y;
    float depth = ((float)(half)tex2D(_MainTex, uv.xy).a - face_edge) * ppu;

    // The layers' colours, premultiplied. The vertex colour tints the face; its alpha fades all of the text, last.
    half4 face = (half4)_FaceColor;
    face.rgb *= color.rgb;
    half4 rim = (half4)_OutlineColor;
#ifdef RADICAL_TMP_TEXTURED
#if defined(HAS__Time) && (defined(HAS__FaceUVSpeedX) || defined(HAS__FaceUVSpeedY))
    face *= (half4)tex2D(_FaceTex, textures.xy + float2(_FaceUVSpeedX, _FaceUVSpeedY) * _Time.y);
#else
    face *= (half4)tex2D(_FaceTex, textures.xy);
#endif
#if defined(HAS__Time) && (defined(HAS__OutlineUVSpeedX) || defined(HAS__OutlineUVSpeedY))
    rim *= (half4)tex2D(_OutlineTex, textures.zw + float2(_OutlineUVSpeedX, _OutlineUVSpeedY) * _Time.y);
#else
    rim *= (half4)tex2D(_OutlineTex, textures.zw);
#endif
#endif
    face.rgb *= face.a;
    rim.rgb *= rim.a;

    // Face and outline: the outline's band, in pixels, straddles the face's edge. A band under a pixel wide shows as
    // much of its colour as it covers. The glyph's outer edge (the band's, or the face's without one) is blurred by
    // the softness.
#if defined(RADICAL_TMP_TEXTURED) || defined(OUTLINE_ON)
    float band = _OutlineWidth * _ScaleRatioA * ppu;
#else
    float band = 0.0;
#endif
    half4 c = lerp(lerp(face, rim, (half)saturate(band)), face, (half)coverage(depth - band * 0.5, 0.0));
    c *= (half)coverage(depth + band * 0.5, _OutlineSoftness * _ScaleRatioA * ppu);

#if defined(UNDERLAY_ON) || defined(UNDERLAY_INNER)
    // The underlay: the moved copy's edge is the face's, grown by _UnderlayDilate; it goes under what is drawn so far.
    half4 under = half4((half3)_UnderlayColor.rgb * (half)_UnderlayColor.a, (half)_UnderlayColor.a);
    float under_edge = face_edge - _UnderlayDilate * _ScaleRatioC * 0.5;
    float under_depth = ((float)(half)tex2D(_MainTex, uv.zw).a - under_edge) * ppu;
    half under_cover = (half)coverage(under_depth, _UnderlaySoftness * _ScaleRatioC * ppu);
#ifdef UNDERLAY_ON
    c += under * (under_cover * (half(1.0) - c.a));
#else
    c += under * ((half(1.0) - under_cover) * (half)coverage(depth, 0.0) * (half(1.0) - c.a));
#endif
#endif

#if defined(RADICAL_TMP_TEXTURED) && defined(GLOW_ON)
    // The glow: added light, strongest on its line and gone at _GlowInner inside it and _GlowOuter outside it (the
    // outer reach and the offset within the ratio that keeps them inside the padding), with a falloff of
    // 1 - t^_GlowPower over the reach. A reach under a pixel shows as much as it covers.
    float glow_depth = depth + _GlowOffset * _ScaleRatioB * 0.5 * ppu;
    float reach = (glow_depth > 0.0 ? _GlowInner : _GlowOuter * _ScaleRatioB) * 0.5 * ppu;
    float t = saturate(abs(glow_depth) / max(reach, 1.0));
    half glow = (half)((1.0 - pow(max(t, 1e-4), _GlowPower)) * saturate(reach) * _GlowColor.a);
    c.rgb += (half3)_GlowColor.rgb * glow;
#endif

#ifdef UNITY_UI_CLIP_RECT
    float2 m = saturate((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw);
    c *= (half)(m.x * m.y);
#endif
    c *= color.a;
#ifdef UNITY_UI_ALPHACLIP
    clip(c.a - half(0.001));
#endif
    return c;
}
)";

// --- Hidden/PostProcessing/Uber (PPv2 lightweight Vita subset: passthrough + VIGNETTE) -----------------------------
// Written from Unity Post Processing Stack v2's documented fullscreen-triangle Uber pass (MIT): supports classic and
// masked VIGNETTE plus passthrough (ignoring FINALPASS dithering). Expensive PPv2 keywords (BLOOM, COLOR_GRADING_*,
// GRAIN, DISTORT, CHROMATIC_ABERRATION*) are intentionally excluded via allowed_keywords so pre-compilation only
// emits the lightweight variants and ports can opt into vignette-only post-processing on Vita.
const char* kPostProcessUberVertex = R"(
#ifdef HAS__UVTransform
uniform float4 _UVTransform;
#else
#define _UVTransform float4(1.0, -1.0, 0.0, 1.0)
#endif
#ifdef HAS__RenderViewportScaleFactor
uniform float _RenderViewportScaleFactor;
#else
#define _RenderViewportScaleFactor 1.0
#endif
void main(float3 position : POSITION,
          out float4 o_position : POSITION,
          out float2 o_uv : TEXCOORD0,
          out float2 o_uv_stereo : TEXCOORD1) {
    o_position = float4(position.xy, 0.0, 1.0);
    float2 uv = (position.xy + 1.0) * _UVTransform.xy * 0.5 + _UVTransform.zw;
    o_uv = uv;
    o_uv_stereo = uv * _RenderViewportScaleFactor;
}
)";

const char* kPostProcessUberFragment = R"(
uniform sampler2D _MainTex;
#ifdef VIGNETTE
#ifdef HAS__ScreenParams
uniform float4 _ScreenParams;
#else
#define _ScreenParams float4(960.0, 544.0, 1.0, 1.0)
#endif
#ifdef HAS__Vignette_Color
uniform float4 _Vignette_Color;
#else
#define _Vignette_Color float4(0.0, 0.0, 0.0, 1.0)
#endif
#ifdef HAS__Vignette_Center
uniform float2 _Vignette_Center;
#else
#define _Vignette_Center float2(0.5, 0.5)
#endif
#ifdef HAS__Vignette_Settings
uniform float4 _Vignette_Settings;
#else
#define _Vignette_Settings float4(0.0, 1.0, 1.0, 0.0)
#endif
#ifdef HAS__Vignette_Mode
uniform float _Vignette_Mode;
#else
#define _Vignette_Mode 0.0
#endif
#ifdef HAS__Vignette_Opacity
uniform float _Vignette_Opacity;
#else
#define _Vignette_Opacity 1.0
#endif
uniform sampler2D _Vignette_Mask;
#endif
half4 main(float2 uv : TEXCOORD0, float2 uv_stereo : TEXCOORD1) : COLOR {
    half4 c = (half4)tex2D(_MainTex, uv_stereo);
#ifdef VIGNETTE
    float aspectScale = lerp(1.0, _ScreenParams.x / _ScreenParams.y, _Vignette_Settings.w);
    half vfactor;
    if (_Vignette_Mode < 0.5) {
        float2 d = abs(uv - _Vignette_Center) * _Vignette_Settings.x;
        d.x *= aspectScale;
        d = pow(max(saturate(d), float2(1e-6, 1e-6)), _Vignette_Settings.zz);
        vfactor = (half)pow(max(saturate(1.0 - dot(d, d)), 1e-6), _Vignette_Settings.y);
    } else {
        // Masked mode lerps in linear space: c_lin * lerp(1, lerp(col, 1, mask), op) == c_lin * lerp(col, 1, lerp(1, mask, op)).
        vfactor = lerp(half(1.0), (half)tex2D(_Vignette_Mask, uv).a, (half)_Vignette_Opacity);
    }
    // Built-in Cg programs assume Radical's gamma rendering path (see header note: "Radical renders in gamma space",
    // linear colour space not done). PPv2 applies vignette in linear space and converts back to sRGB:
    // LinearToSRGB(SRGBToLinear(c) * m) ~= c * m^(1/2.2), avoiding 6 per-pixel sRGB pows.
    half3 m = lerp((half3)_Vignette_Color.rgb, half3(half(1.0), half(1.0), half(1.0)), vfactor);
    c.rgb *= min(m * half(152.0), exp2(log2(max(m, half3(half(1e-4), half(1e-4), half(1e-4)))) * half(0.45454545)));
    c.a = lerp(half(1.0), c.a, vfactor);
#endif
    return c;
}
)";

std::string cat(std::initializer_list<const char*> parts) {
    std::string s;
    for (const char* p : parts) s += p;
    return s;
}

// The SSD variants (screen-space derivatives), and the textured TMP shaders (not the Mobile ones).
const std::string kSsd = "\n#define RADICAL_TMP_SSD 1\n";
const std::string kTextured = "\n#define RADICAL_TMP_TEXTURED 1\n";

CgProgram builtin(const char* shader, std::string vertex, std::string fragment, int pass = 0) {
    CgProgram p;
    p.shader = shader;
    p.pass = pass;
    p.vertex = std::move(vertex);
    p.fragment = std::move(fragment);
    return p;
}

const std::string kDiffuseSprite = "\n#define RADICAL_DIFFUSE_SPRITE 1\n";
const std::string kDiffuseAdd = "\n#define RADICAL_DIFFUSE_ADD 1\n";
const std::string kPrePassCutout = "\n#define RADICAL_PREPASS_CUTOUT 1\n";

}  // namespace

const std::vector<CgProgram>& builtin_cg_programs() {
    static const std::vector<CgProgram> programs = [] {
        std::vector<CgProgram> v;
        v.push_back(builtin("Hidden/BlitCopy", kTexturedVertex, kBlitFragment));
        v.push_back(builtin("Hidden/Internal-Colored", kColoredVertex, kColoredFragment));

        const std::string sprite_vs = cat({kObjectToClip, kSpriteVertexBody});
        {
            CgProgram sd = builtin("Sprites/Default", sprite_vs, kSpriteFragment);
            sd.zero_alpha_sprite_cull = true;
            v.push_back(std::move(sd));
        }
        v.push_back(builtin("Sprites/Mask", sprite_vs, kSpriteMaskFragment));
        {
            CgProgram sd0 = builtin("Sprites/Diffuse", kDiffuseSprite + kDiffuseVertex, kDiffuseSprite + kDiffuseFragment, 0);
            sd0.allows_lit_sprite_batch = true;
            sd0.sprite_spot_scissor = true;
            v.push_back(std::move(sd0));
        }
        {
            CgProgram sd1 = builtin("Sprites/Diffuse", kDiffuseSprite + kDiffuseAdd + kDiffuseVertex,
                                    kDiffuseSprite + kDiffuseAdd + kDiffuseFragment, 1);
            sd1.has_spot_cookie_variant = true;
            sd1.cross_stage_light_defines = true;
            sd1.sprite_spot_scissor = true;
            v.push_back(std::move(sd1));
        }
        const std::string prepass_base_vs = cat({kObjectToClip, kPrePassBaseVertexBody});
        const std::string prepass_final_vs = cat({kObjectToClip, kPrePassFinalVertexBody});
        v.push_back(builtin("Legacy Shaders/Diffuse", kDiffuseVertex, kDiffuseFragment, 0));
        {
            CgProgram ld1 = builtin("Legacy Shaders/Diffuse", kDiffuseAdd + kDiffuseVertex,
                                    kDiffuseAdd + kDiffuseFragment, 1);
            ld1.has_spot_cookie_variant = true;
            ld1.cross_stage_light_defines = true;
            v.push_back(std::move(ld1));
        }
        v.push_back(builtin("Legacy Shaders/Diffuse", prepass_base_vs, kPrePassBaseFragment, 2));
        v.push_back(builtin("Legacy Shaders/Diffuse", prepass_final_vs, kPrePassFinalFragment, 3));

        v.push_back(builtin("Legacy Shaders/Transparent/Cutout/Diffuse", kDiffuseVertex, kDiffuseCutoutFragment, 0));
        {
            CgProgram cd1 = builtin("Legacy Shaders/Transparent/Cutout/Diffuse", kDiffuseAdd + kDiffuseVertex,
                                    kDiffuseAdd + kDiffuseCutoutFragment, 1);
            cd1.has_spot_cookie_variant = true;
            cd1.cross_stage_light_defines = true;
            v.push_back(std::move(cd1));
        }
        v.push_back(builtin("Legacy Shaders/Transparent/Cutout/Diffuse", kPrePassCutout + prepass_base_vs,
                            kPrePassCutout + kPrePassBaseFragment, 2));
        v.push_back(builtin("Legacy Shaders/Transparent/Cutout/Diffuse", kPrePassCutout + prepass_final_vs,
                            kPrePassCutout + kPrePassFinalFragment, 3));

        const std::string ui_vs = cat({kObjectToClip, kPixelSize, kUiVertexBody});
        {
            CgProgram ui = builtin("UI/Default", ui_vs, kUiFragment);
            ui.match_pass_alpha_mode = true;
            v.push_back(std::move(ui));
        }
        {
            CgProgram ui_etc1 = builtin("UI/DefaultETC1", ui_vs, std::string("\n#define RADICAL_UI_ETC1 1\n") + kUiFragment);
            ui_etc1.match_pass_alpha_mode = true;
            v.push_back(std::move(ui_etc1));
        }
        // TMP's sprite shader (inline sprites in text) draws as UI/Default does, but its pass blends SrcAlpha
        // OneMinusSrcAlpha (the game's shader data), so its colour is not premultiplied.
        v.push_back(builtin("TextMeshPro/Sprite", ui_vs, std::string("\n#define RADICAL_UI_STRAIGHT 1\n") + kUiFragment));

        const std::string tmp_vs = cat({kObjectToClip, kPixelSize, kTmpProperties, kTmpVertexBody});
        const std::string tmp_fs = cat({kTmpProperties, kTmpFragmentBody});
        v.push_back(builtin("TextMeshPro/Mobile/Distance Field", tmp_vs, tmp_fs));
        v.push_back(builtin("TextMeshPro/Mobile/Distance Field SSD", kSsd + tmp_vs, kSsd + tmp_fs));
        v.push_back(builtin("TextMeshPro/Distance Field", kTextured + tmp_vs, kTextured + tmp_fs));
        v.push_back(builtin("TextMeshPro/Distance Field SSD", kSsd + (kTextured + tmp_vs), kSsd + (kTextured + tmp_fs)));

        const std::string particle_tinted_vs = cat({kObjectToClip, kParticleTint, kTintedVertexBody});
        const std::string untinted_vs = cat({kObjectToClip, kNoTint, kTintedVertexBody});
        for (const char* prefix : {"Legacy Shaders/", ""}) {
            const std::string p = prefix;
            v.push_back(builtin((p + "Particles/Alpha Blended").c_str(), particle_tinted_vs, kParticleAlphaFragment));
            v.push_back(builtin((p + "Particles/Additive").c_str(), untinted_vs, kParticleAdditiveFragment));
            v.push_back(builtin((p + "Particles/Additive (Soft)").c_str(), untinted_vs, kParticleAdditiveSoftFragment));
            v.push_back(builtin((p + "Particles/Alpha Blended Premultiply").c_str(), untinted_vs, kParticlePremultiplyFragment));
        }

        v.push_back(builtin("Mobile/Particles/Additive", untinted_vs, kTextureTimesColorFragment));
        v.push_back(builtin("Mobile/Particles/Alpha Blended", untinted_vs, kTextureTimesColorFragment));
        v.push_back(builtin("GUI/Text Shader", cat({kObjectToClip, kColorTint, kTintedVertexBody}), kGuiTextFragment));
        v.push_back(builtin("Unlit/Texture", kTexturedVertex, kUnlitTextureFragment));
        v.push_back(builtin("Unlit/Transparent", kTexturedVertex, kUnlitTextureFragment));
        v.push_back(builtin("Unlit/Transparent ZWrite", kTexturedVertex, kUnlitTextureFragment));
        v.push_back(builtin("Unlit/Transparent Cutout", kTexturedVertex, kUnlitCutoutFragment));
        v.push_back(builtin("Unlit/Color", kPositionVertex, kUnlitColorFragment));
        {
            CgProgram uber = builtin("Hidden/PostProcessing/Uber", kPostProcessUberVertex, kPostProcessUberFragment);
            uber.allowed_keywords = {"VIGNETTE", "FINALPASS"};
            v.push_back(std::move(uber));
        }
        return v;
    }();
    return programs;
}

}  // namespace radical::render
