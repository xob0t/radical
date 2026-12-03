// Radical's Cg programs for Unity's built-in shaders, compiled to GXP at run time on the Vita (render/program_source.h,
// docs/vita-shaders.md). A game's own shaders come from its port (load_cg_programs), never from here.
//
// Each is written again from the behaviour of Unity's shader of the same name, as published in Unity's built-in shader
// source ("builtin_shaders", MIT: DefaultResourcesExtra/Sprites-Default.shader and CGIncludes/UnitySprites.cginc,
// DefaultResourcesExtra/UI/UI-Default.shader, DefaultResourcesExtra/Unlit/*.shader, DefaultResourcesExtra/
// Particle Alpha Blend.shader, Particle Add.shader, Particle Premultiply Blend.shader, GUI/Text Shader and
// Internal-Colored.shader) and in the TextMeshPro shaders of Unity 6's com.unity.ugui 2.0 (TMP_SDF.shader,
// TMP_SDF-Mobile.shader and their SSD variants, TMPro.cginc, TMPro_Properties.cginc; Unity Companion License). No line
// is copied: these are standalone Cg with no UnityCG.cginc, in the conventions below.
//
// - Constants have the names of the game's reflection data, so the renderer's constant buffers reach them by name.
//   Matrices are declared as four float4 columns (a constant buffer's column_major registers), and the object
//   transform is written as Unity's FXC output computes it: c0 * x + c1 * y + c2 * z + c3 (render/dxbc_scan.h), so the
//   batcher's CPU transform matches it.
// - HAS_<name> is defined for each constant the game's program has. A program reads an optional one only then, and
//   otherwise uses the property's default from the shader's Properties block.
// - Keywords are defined as the variant has them (UNITY_UI_CLIP_RECT, UNITY_UI_ALPHACLIP, PIXELSNAP_ON,
//   ETC1_EXTERNAL_ALPHA, OUTLINE_ON, UNDERLAY_ON, UNDERLAY_INNER, GLOW_ON).
// - Radical renders in gamma space, so UI/Default's _UIVertexColorAlwaysGammaSpace changes nothing.
// - Blending, depth and colour masks are the pass's render state, which the renderer applies from the game's own
//   shader data; a program only writes what Unity's writes (premultiplied for Sprites/Default, UI/Default and TMP).
//
// Not done: fog (the legacy particle and unlit shaders' multi_compile_fog), soft particles (SOFTPARTICLES_ON: no depth
// texture), instancing (INSTANCING_ON), TMP's BEVEL_ON (drawn without the bevel's lighting), and a linear colour space.
#include "render/program_source.h"

namespace radical::render {

namespace {

// --- shared pieces -------------------------------------------------------------------------------------------------

// The object transform, as Unity's UnityObjectToClipPos compiles.
const char* kObjectToClip = R"(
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
)";

// The size of a screen pixel in clip space over w, per axis, as UI/Default and TMP compute it:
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
float4 main(float2 texcoord : TEXCOORD0) : COLOR {
    return tex2D(_MainTex, texcoord);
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
float4 main(float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = tex2D(_MainTex, texcoord);
    clip(c.a - _Cutoff);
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
float4 main() : COLOR {
    return _Color;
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
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = color;
    c.a *= tex2D(_MainTex, texcoord).a;
    return c;
}
)";

// Particles/Alpha Blended: twice the tinted colour times the texture, alpha clamped (Unity's fix for HDR targets).
const char* kParticleAlphaFragment = R"(
uniform sampler2D _MainTex;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = 2.0 * color * tex2D(_MainTex, texcoord);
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
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = 2.0 * color * _TintColor * tex2D(_MainTex, texcoord);
    c.a = saturate(c.a);
    return c;
}
)";

// Mobile/Particles/Additive and Alpha Blended (fixed function: "combine texture * primary"): texture times colour.
const char* kTextureTimesColorFragment = R"(
uniform sampler2D _MainTex;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    return tex2D(_MainTex, texcoord) * color;
}
)";

// Particles/Alpha Blended Premultiply: colour times texture, premultiplied by the vertex alpha.
const char* kParticlePremultiplyFragment = R"(
uniform sampler2D _MainTex;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    return color * tex2D(_MainTex, texcoord) * color.a;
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
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 t = tex2D(_MainTex, texcoord);
#ifdef ETC1_EXTERNAL_ALPHA
    t.a = lerp(t.a, tex2D(_AlphaTex, texcoord).r, _EnableExternalAlpha);
#endif
    float4 c = t * color;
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
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 t = tex2D(_MainTex, texcoord);
#ifdef ETC1_EXTERNAL_ALPHA
    t.a = lerp(t.a, tex2D(_AlphaTex, texcoord).r, _EnableExternalAlpha);
#endif
    clip(t.a - _Cutoff);
    return _Color;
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
// rect with UNITY_UI_CLIP_RECT, discarded when clear with UNITY_UI_ALPHACLIP, premultiplied. With RADICAL_UI_ETC1
// (UI/DefaultETC1) the texture's alpha is _AlphaTex's red.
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
float4 main(float4 color_in : COLOR0, float2 texcoord : TEXCOORD0, float4 mask : TEXCOORD1) : COLOR {
    float4 color = color_in;
    color.a = round(color.a * 255.0) * (1.0 / 255.0);
#ifdef RADICAL_UI_ETC1
    color *= float4(tex2D(_MainTex, texcoord).rgb, tex2D(_AlphaTex, texcoord).r) + _TextureSampleAdd;
#else
    color *= tex2D(_MainTex, texcoord) + _TextureSampleAdd;
#endif
#ifdef UNITY_UI_CLIP_RECT
    float2 m = saturate((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw);
    color.a *= m.x * m.y;
#endif
#ifdef UNITY_UI_ALPHACLIP
    clip(color.a - 0.001);
#endif
    color.rgb *= color.a;
    return color;
}
)";

// --- TextMeshPro SDF -----------------------------------------------------------------------------------------------

// Every material property the TMP SDF shaders read, as a uniform when the program has it and as the property's default
// (TMPro_Properties.cginc, the shaders' Properties blocks) otherwise. TMP's meshes are Unity 6's (com.unity.ugui 2.0):
// TEXCOORD0 is (u, v, 0, scale), the scale negative for bold, and TEXCOORD1 the face and outline textures' UV.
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
#if defined(UNDERLAY_ON) || defined(UNDERLAY_INNER)
#define RADICAL_TMP_UNDERLAY 1
#endif
)";

// The vertex part every TMP SDF program shares: the offset position, its clip position, and the SDF scale in screen
// pixels per unit of distance (TMP's: the pixel size, the glyph's scale from TEXCOORD0.w, _GradientScale and
// _Sharpness; with a perspective projection, faded by _PerspectiveFilter as the text turns from the view).
const char* kTmpVertexCommon = R"(
#ifdef HAS_unity_WorldToObject
uniform float4 unity_WorldToObject[4];
#endif
#ifdef HAS__WorldSpaceCameraPos
uniform float3 _WorldSpaceCameraPos;
#endif
float tmp_scale(float4 clip, float3 vert, float3 normal, float glyph_scale) {
    float2 pixel = clip_pixel_size(clip) / float2(_ScaleX, _ScaleY);
    float scale = rsqrt(dot(pixel, pixel)) * abs(glyph_scale) * _GradientScale * (_Sharpness + 1.0);
#if defined(HAS_glstate_matrix_projection) && defined(HAS_unity_WorldToObject) && defined(HAS__WorldSpaceCameraPos)
    if (glstate_matrix_projection[3].w == 0.0) {
        float3 n = normalize(float3(dot(normal, unity_WorldToObject[0].xyz), dot(normal, unity_WorldToObject[1].xyz),
                                    dot(normal, unity_WorldToObject[2].xyz)));
        float3 world = (unity_ObjectToWorld[0] * vert.x + unity_ObjectToWorld[1] * vert.y + unity_ObjectToWorld[2] * vert.z +
                        unity_ObjectToWorld[3]).xyz;
        float3 view = normalize(_WorldSpaceCameraPos - world);
        scale = lerp(abs(scale) * (1.0 - _PerspectiveFilter), scale, abs(dot(n, view)));
    }
#endif
    return scale;
}
float tmp_weight(float glyph_scale) {
    float bold = step(glyph_scale, 0.0);
    float weight = lerp(_WeightNormal, _WeightBold, bold) / 4.0;
    return (weight + _FaceDilate) * _ScaleRatioA * 0.5;
}
float4 tmp_mask(float3 vert, float2 pixel) {
    float4 rect = clamp(_ClipRect, -2e10, 2e10);
    float2 softness = float2(max(_UIMaskSoftnessX, _MaskSoftnessX), max(_UIMaskSoftnessY, _MaskSoftnessY));
    return float4(vert.xy * 2.0 - rect.xy - rect.zw, 0.25 / (0.25 * softness + pixel));
}
float2 tmp_underlay_offset() {
    return float2(-(_UnderlayOffsetX * _ScaleRatioC) * _GradientScale / _TextureWidth,
                  -(_UnderlayOffsetY * _ScaleRatioC) * _GradientScale / _TextureHeight);
}
)";

// TextMeshPro/Mobile/Distance Field: the face and outline colours, the SDF parameters and the underlay's computed per
// vertex. With RADICAL_TMP_SSD (the SSD variant) the scale is the fragment program's, from screen-space derivatives,
// and the vertex program passes the weight and the outline's colours alone.
const char* kTmpMobileVertexBody = R"(
void main(float3 position : POSITION, float3 normal : NORMAL, float4 color : COLOR, float4 texcoord0 : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_face : COLOR0, out float4 o_outline : COLOR1,
          out float4 o_texcoord0 : TEXCOORD0, out float4 o_param : TEXCOORD1, out float4 o_mask : TEXCOORD2
#ifdef RADICAL_TMP_UNDERLAY
          , out float4 o_texcoord1 : TEXCOORD3, out float2 o_underlay : TEXCOORD4
#endif
          ) {
    float3 vert = float3(position.x + _VertexOffsetX, position.y + _VertexOffsetY, position.z);
    float4 c = object_to_clip(vert);
    o_position = c;
    float weight = tmp_weight(texcoord0.w);
    float opacity = color.a;
#ifdef RADICAL_TMP_UNDERLAY
    opacity = 1.0;
#endif
    float4 face = float4(color.rgb, opacity) * _FaceColor;
    face.rgb *= face.a;
    float4 outline = _OutlineColor;
    outline.a *= opacity;
    outline.rgb *= outline.a;
#ifndef RADICAL_TMP_SSD
    float scale = tmp_scale(c, vert, normal, texcoord0.w);
    float layer_scale = scale;
    scale /= 1.0 + _OutlineSoftness * _ScaleRatioA * scale;
    float bias = (0.5 - weight) * scale - 0.5;
    float width = _OutlineWidth * _ScaleRatioA * 0.5 * scale;
    outline = lerp(face, outline, sqrt(min(1.0, width * 2.0)));
    o_param = float4(scale, bias - width, bias + width, bias);
#else
    o_param = float4(abs(texcoord0.w), weight, 0.0, 0.0);
#endif
    o_face = face;
    o_outline = outline;
    float4 rect = clamp(_ClipRect, -2e10, 2e10);
    float2 mask_uv = (vert.xy - rect.xy) / (rect.zw - rect.xy);
    o_texcoord0 = float4(texcoord0.xy, mask_uv);
    o_mask = tmp_mask(vert, clip_pixel_size(c));
#ifdef RADICAL_TMP_UNDERLAY
#ifndef RADICAL_TMP_SSD
    layer_scale /= 1.0 + _UnderlaySoftness * _ScaleRatioC * layer_scale;
    float layer_bias = (0.5 - weight) * layer_scale - 0.5 - _UnderlayDilate * _ScaleRatioC * 0.5 * layer_scale;
    o_underlay = float2(layer_scale, layer_bias);
#else
    o_underlay = float2(0.0, 0.0);
#endif
    o_texcoord1 = float4(texcoord0.xy + tmp_underlay_offset(), color.a, 0.0);
#endif
}
)";

// The SDF scale from screen-space derivatives (the SSD variants): how many screen pixels one texel of the atlas covers.
const char* kTmpSsdScale = R"(
float tmp_ssd_scale(float2 uv) {
    float2 pixel = float2(ddx(uv.y), ddy(uv.y)) * (_TextureWidth * 0.75);
    return rsqrt(dot(pixel, pixel)) * _GradientScale * (_Sharpness + 1.0);
}
)";

const char* kTmpMobileFragmentBody = R"(
uniform sampler2D _MainTex;
float4 main(float4 face : COLOR0, float4 outline_in : COLOR1, float4 texcoord0 : TEXCOORD0, float4 param_in : TEXCOORD1,
            float4 mask : TEXCOORD2
#ifdef RADICAL_TMP_UNDERLAY
            , float4 texcoord1 : TEXCOORD3, float2 underlay_in : TEXCOORD4
#endif
            ) : COLOR {
    float4 outline = outline_in;
#ifndef RADICAL_TMP_SSD
    float4 param = param_in;
#ifdef RADICAL_TMP_UNDERLAY
    float2 underlay = underlay_in;
#endif
#else
    float weight = param_in.y;
    float scale = tmp_ssd_scale(texcoord0.xy);
    float layer_scale = scale;
    scale /= 1.0 + _OutlineSoftness * _ScaleRatioA * scale;
    float bias = (0.5 - weight) * scale - 0.5;
    float width = _OutlineWidth * _ScaleRatioA * 0.5 * scale;
    outline = lerp(face, outline, sqrt(min(1.0, width * 2.0)));
    float4 param = float4(scale, bias - width, bias + width, bias);
#ifdef RADICAL_TMP_UNDERLAY
    layer_scale /= 1.0 + _UnderlaySoftness * _ScaleRatioC * layer_scale;
    float2 underlay = float2(layer_scale,
                             (0.5 - weight) * layer_scale - 0.5 - _UnderlayDilate * _ScaleRatioC * 0.5 * layer_scale);
#endif
#endif
    float d = tex2D(_MainTex, texcoord0.xy).a * param.x;
    float4 c = face * saturate(d - param.w);
#ifdef OUTLINE_ON
    c = lerp(outline, face, saturate(d - param.z));
    c *= saturate(d - param.y);
#endif
#ifdef UNDERLAY_ON
    d = tex2D(_MainTex, texcoord1.xy).a * underlay.x;
    c += float4(_UnderlayColor.rgb * _UnderlayColor.a, _UnderlayColor.a) * saturate(d - underlay.y) * (1.0 - c.a);
#endif
#ifdef UNDERLAY_INNER
    float sd = saturate(d - param.z);
    d = tex2D(_MainTex, texcoord1.xy).a * underlay.x;
    c += float4(_UnderlayColor.rgb * _UnderlayColor.a, _UnderlayColor.a) * (1.0 - saturate(d - underlay.y)) * sd *
         (1.0 - c.a);
#endif
#ifdef UNITY_UI_CLIP_RECT
    float2 m = saturate((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw);
    c *= m.x * m.y;
#endif
#ifdef RADICAL_TMP_UNDERLAY
    c *= texcoord1.z;
#endif
#ifdef UNITY_UI_ALPHACLIP
    clip(c.a - 0.001);
#endif
    return c;
}
)";

// TextMeshPro/Distance Field: the distance's colour is worked out per pixel (TMPro.cginc's GetColor and GetGlowColor),
// with the face and outline textures scrolled by their UV speeds over _Time. BEVEL_ON's lighting is not drawn.
const char* kTmpVertexBody = R"(
void main(float3 position : POSITION, float3 normal : NORMAL, float4 color : COLOR, float4 texcoord0 : TEXCOORD0,
          float2 texcoord1 : TEXCOORD1,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float4 o_atlas : TEXCOORD0,
          out float4 o_param : TEXCOORD1, out float4 o_mask : TEXCOORD2, out float4 o_textures : TEXCOORD3
#ifdef RADICAL_TMP_UNDERLAY
          , out float4 o_texcoord2 : TEXCOORD4, out float4 o_underlay_color : COLOR1
#endif
          ) {
    float3 vert = float3(position.x + _VertexOffsetX, position.y + _VertexOffsetY, position.z);
    float4 c = object_to_clip(vert);
    o_position = c;
    float weight = tmp_weight(texcoord0.w);
#ifndef RADICAL_TMP_SSD
    float scale = tmp_scale(c, vert, normal, texcoord0.w);
    float bias = (0.5 - weight) + 0.5 / scale;
    float alpha_clip = 1.0 - _OutlineWidth * _ScaleRatioA - _OutlineSoftness * _ScaleRatioA;
#ifdef GLOW_ON
    alpha_clip = min(alpha_clip, 1.0 - _GlowOffset * _ScaleRatioB - _GlowOuter * _ScaleRatioB);
#endif
    alpha_clip = alpha_clip / 2.0 - 0.5 / scale - weight;
    o_param = float4(alpha_clip, scale, bias, weight);
#else
    o_param = float4(0.0, 0.0, 0.0, weight);
#endif
    o_color = color;
    o_atlas = texcoord0;
    o_mask = tmp_mask(vert, clip_pixel_size(c));
    o_textures = float4(texcoord1 * _FaceTex_ST.xy + _FaceTex_ST.zw, texcoord1 * _OutlineTex_ST.xy + _OutlineTex_ST.zw);
#ifdef RADICAL_TMP_UNDERLAY
    float4 underlay_color = _UnderlayColor;
    underlay_color.rgb *= underlay_color.a;
    o_underlay_color = underlay_color;
#ifndef RADICAL_TMP_SSD
    float b_scale = scale / (1.0 + _UnderlaySoftness * _ScaleRatioC * scale);
    float b_bias = (0.5 - weight) * b_scale - 0.5 - _UnderlayDilate * _ScaleRatioC * 0.5 * b_scale;
    o_texcoord2 = float4(texcoord0.xy + tmp_underlay_offset(), b_scale, b_bias);
#else
    o_texcoord2 = float4(texcoord0.xy + tmp_underlay_offset(), 0.0, 0.0);
#endif
#endif
}
)";

const char* kTmpFragmentBody = R"(
uniform sampler2D _MainTex;
uniform sampler2D _FaceTex;
uniform sampler2D _OutlineTex;
float4 tmp_color(float d, float4 face, float4 outline, float width, float softness) {
    float face_alpha = 1.0 - saturate((d - width * 0.5 + softness * 0.5) / (1.0 + softness));
    float outline_alpha = saturate(d + width * 0.5) * sqrt(min(1.0, width));
    face.rgb *= face.a;
    outline.rgb *= outline.a;
    face = lerp(face, outline, outline_alpha);
    return face * face_alpha;
}
#ifdef GLOW_ON
float4 tmp_glow(float d, float scale) {
    float glow = d - _GlowOffset * _ScaleRatioB * 0.5 * scale;
    float t = lerp(_GlowInner, _GlowOuter * _ScaleRatioB, step(0.0, glow)) * 0.5 * scale;
    glow = saturate(abs(glow / (1.0 + t)));
    glow = 1.0 - pow(glow, _GlowPower);
    glow *= sqrt(min(1.0, t));
    return float4(_GlowColor.rgb, saturate(_GlowColor.a * glow * 2.0));
}
#endif
float4 main(float4 color : COLOR0, float4 atlas : TEXCOORD0, float4 param_in : TEXCOORD1, float4 mask : TEXCOORD2,
            float4 textures : TEXCOORD3
#ifdef RADICAL_TMP_UNDERLAY
            , float4 texcoord2_in : TEXCOORD4, float4 underlay_color : COLOR1
#endif
            ) : COLOR {
    float c = tex2D(_MainTex, atlas.xy).a;
#ifndef RADICAL_TMP_SSD
    float4 param = param_in;
#ifdef RADICAL_TMP_UNDERLAY
    float4 texcoord2 = texcoord2_in;
#endif
#else
    float weight = param_in.w;
    float s = tmp_ssd_scale(atlas.xy);
    float alpha_clip = 1.0 - _OutlineWidth * _ScaleRatioA - _OutlineSoftness * _ScaleRatioA;
#ifdef GLOW_ON
    alpha_clip = min(alpha_clip, 1.0 - _GlowOffset * _ScaleRatioB - _GlowOuter * _ScaleRatioB);
#endif
    alpha_clip = alpha_clip / 2.0 - 0.5 / s - weight;
    float4 param = float4(alpha_clip, s, (0.5 - weight) + 0.5 / s, weight);
#ifdef RADICAL_TMP_UNDERLAY
    float b_scale = s / (1.0 + _UnderlaySoftness * _ScaleRatioC * s);
    float4 texcoord2 = float4(texcoord2_in.xy, b_scale,
                              (0.5 - weight) * b_scale - 0.5 - _UnderlayDilate * _ScaleRatioC * 0.5 * b_scale);
#endif
#endif
#ifndef UNDERLAY_ON
    clip(c - param.x);
#endif
    float scale = param.y;
    float sd = (param.z - c) * scale;
    float width = _OutlineWidth * _ScaleRatioA * scale;
    float softness = _OutlineSoftness * _ScaleRatioA * scale;
    float4 face = _FaceColor;
    float4 outline = _OutlineColor;
    face.rgb *= color.rgb;
    face *= tex2D(_FaceTex, textures.xy + float2(_FaceUVSpeedX, _FaceUVSpeedY) * _Time.y);
    outline *= tex2D(_OutlineTex, textures.zw + float2(_OutlineUVSpeedX, _OutlineUVSpeedY) * _Time.y);
    face = tmp_color(sd, face, outline, width, softness);
#ifdef UNDERLAY_ON
    float d = tex2D(_MainTex, texcoord2.xy).a * texcoord2.z;
    face += underlay_color * saturate(d - texcoord2.w) * (1.0 - face.a);
#endif
#ifdef UNDERLAY_INNER
    float d = tex2D(_MainTex, texcoord2.xy).a * texcoord2.z;
    face += underlay_color * (1.0 - saturate(d - texcoord2.w)) * saturate(1.0 - sd) * (1.0 - face.a);
#endif
#ifdef GLOW_ON
    float4 glow = tmp_glow(sd, scale);
    face.rgb += glow.rgb * glow.a;
#endif
#ifdef UNITY_UI_CLIP_RECT
    float2 m = saturate((_ClipRect.zw - _ClipRect.xy - abs(mask.xy)) * mask.zw);
    face *= m.x * m.y;
#endif
#ifdef UNITY_UI_ALPHACLIP
    clip(face.a - 0.001);
#endif
    return face * color.a;
}
)";

std::string cat(std::initializer_list<const char*> parts) {
    std::string s;
    for (const char* p : parts) s += p;
    return s;
}

const char* kSsd = "\n#define RADICAL_TMP_SSD 1\n";

CgProgram builtin(const char* shader, std::string vertex, std::string fragment) {
    CgProgram p;
    p.shader = shader;
    p.vertex = std::move(vertex);
    p.fragment = std::move(fragment);
    return p;
}

}  // namespace

const std::vector<CgProgram>& builtin_cg_programs() {
    static const std::vector<CgProgram> programs = [] {
        std::vector<CgProgram> v;
        v.push_back(builtin("Hidden/BlitCopy", kTexturedVertex, kBlitFragment));
        v.push_back(builtin("Hidden/Internal-Colored", kColoredVertex, kColoredFragment));

        const std::string sprite_vs = cat({kObjectToClip, kSpriteVertexBody});
        v.push_back(builtin("Sprites/Default", sprite_vs, kSpriteFragment));
        v.push_back(builtin("Sprites/Mask", sprite_vs, kSpriteMaskFragment));

        const std::string ui_vs = cat({kObjectToClip, kPixelSize, kUiVertexBody});
        v.push_back(builtin("UI/Default", ui_vs, kUiFragment));
        v.push_back(builtin("UI/DefaultETC1", ui_vs, std::string("\n#define RADICAL_UI_ETC1 1\n") + kUiFragment));
        // TMP's sprite shader (inline sprites in text) is UI/Default's, under TMP's name.
        v.push_back(builtin("TextMeshPro/Sprite", ui_vs, kUiFragment));

        const std::string tmp_vs_common = cat({kObjectToClip, kPixelSize, kTmpProperties, kTmpVertexCommon});
        v.push_back(builtin("TextMeshPro/Mobile/Distance Field", tmp_vs_common + kTmpMobileVertexBody,
                            cat({kTmpProperties, kTmpMobileFragmentBody})));
        v.push_back(builtin("TextMeshPro/Mobile/Distance Field SSD", kSsd + tmp_vs_common + kTmpMobileVertexBody,
                            cat({kSsd, kTmpProperties, kTmpSsdScale, kTmpMobileFragmentBody})));
        v.push_back(builtin("TextMeshPro/Distance Field", tmp_vs_common + kTmpVertexBody,
                            cat({kTmpProperties, kTmpFragmentBody})));
        v.push_back(builtin("TextMeshPro/Distance Field SSD", kSsd + tmp_vs_common + kTmpVertexBody,
                            cat({kSsd, kTmpProperties, kTmpSsdScale, kTmpFragmentBody})));

        const std::string particle_tinted_vs = cat({kObjectToClip, kParticleTint, kTintedVertexBody});
        const std::string untinted_vs = cat({kObjectToClip, kNoTint, kTintedVertexBody});
        for (const char* prefix : {"Legacy Shaders/", ""}) {
            const std::string p = prefix;
            v.push_back(builtin((p + "Particles/Alpha Blended").c_str(), particle_tinted_vs, kParticleAlphaFragment));
            v.push_back(builtin((p + "Particles/Additive").c_str(), untinted_vs, kParticleAdditiveFragment));
            v.push_back(builtin((p + "Particles/Alpha Blended Premultiply").c_str(), untinted_vs, kParticlePremultiplyFragment));
        }

        v.push_back(builtin("Mobile/Particles/Additive", untinted_vs, kTextureTimesColorFragment));
        v.push_back(builtin("Mobile/Particles/Alpha Blended", untinted_vs, kTextureTimesColorFragment));
        v.push_back(builtin("GUI/Text Shader", cat({kObjectToClip, kColorTint, kTintedVertexBody}), kGuiTextFragment));
        v.push_back(builtin("Unlit/Texture", kTexturedVertex, kUnlitTextureFragment));
        v.push_back(builtin("Unlit/Transparent", kTexturedVertex, kUnlitTextureFragment));
        v.push_back(builtin("Unlit/Transparent Cutout", kTexturedVertex, kUnlitCutoutFragment));
        v.push_back(builtin("Unlit/Color", kPositionVertex, kUnlitColorFragment));
        return v;
    }();
    return programs;
}

}  // namespace radical::render
