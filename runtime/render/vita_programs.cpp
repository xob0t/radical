// Cg ports of the shaders the Vita draws with, compiled to GXP at run time (render/program_source.h).
//
// Terminator 2D: NO FATE's three shaders (Unlit/NormalShader, Unlit/ColorTransformShader,
// Unlit/CRTShader) follow the hand-written Cg ports in the T2D Vita port (t2d-no-fate-vita,
// tools/downgrade/shaders and docs/shaders.md, MIT, (c) 2026 xob0t), which were written from the
// game's Direct3D 11 programs. Here they are standalone Cg with no UnityCG.cginc:
//
// - Constants have the names of the game's reflection data, so the renderer's constant buffers
//   reach them by name. Matrices are declared as four float4 columns (a constant buffer's
//   column_major registers), and the object transform is written as the game's FXC output
//   computes it: c0 * x + c1 * y + c2 * z + c3 (render/dxbc_scan.h), so the batcher's CPU
//   transform matches it.
// - HAS_<name> is defined for each constant the game's program has; a port reads an optional
//   one (BlitCopy's _Color, _MainTex_ST) only then.
// - ColorTransformShader saturates its output as Direct3D 11 clamps a UNORM target's output.
//
// Hidden/BlitCopy (Graphics.Blit without a material) and Hidden/Internal-Colored (GL lines and
// fills) are Unity's built-ins, written again from their documented behaviour.
#include "render/program_source.h"

namespace radical::render {

namespace {

// The common vertex program: the position through unity_ObjectToWorld and unity_MatrixVP, the
// UV passed on (transformed by _MainTex_ST when the program has it).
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

const char* kNormalFragment = R"(
uniform sampler2D _MainTex;
float4 main(float2 texcoord : TEXCOORD0) : COLOR {
    return tex2D(_MainTex, texcoord);
}
)";

const char* kColorTransformFragment = R"(
uniform sampler2D _MainTex;
uniform float4 _Color;
uniform float4 _Coloff;
float4 main(float2 texcoord : TEXCOORD0) : COLOR {
    return saturate(tex2D(_MainTex, texcoord) * _Color + _Coloff);
}
)";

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

// Unlit/CRTShader. Without T2D_CRT_FAST: the game's fragment program step by step (eight
// reads). With it: the T2D port's cheaper variant (one bilinear read), whose vertex program
// interpolates the source and mask coordinates.
const char* kCrtVertex = R"(
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
uniform float4 _OutputSize;
void main(float3 position : POSITION, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float3 o_at : TEXCOORD0) {
    float4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    o_position = c;
#ifdef T2D_CRT_FAST
    o_at.xy = texcoord * float2(398.0, 224.0) - 0.5;
    o_at.z = texcoord.x * _OutputSize.x * 0.33333334;
#else
    o_at = float3(texcoord, 0.0);
#endif
}
)";

const char* kCrtFragment = R"(
uniform sampler2D _MainTex;
uniform float4 _OutputSize;
#define SOURCE_SIZE float2(398.0, 224.0)
#define TEXEL float2(0.0025125628, 0.0044642859)
#ifndef T2D_CRT_FAST
float3 line_of_four(float2 at, float4 w) {
    return tex2D(_MainTex, at).rgb * w.x
         + tex2D(_MainTex, at + float2(TEXEL.x, 0.0)).rgb * w.y
         + tex2D(_MainTex, at + float2(2.0 * TEXEL.x, 0.0)).rgb * w.z
         + tex2D(_MainTex, at + float2(3.0 * TEXEL.x, 0.0)).rgb * w.w;
}
float4 main(float3 at_in : TEXCOORD0) : COLOR {
    float2 pixel = at_in.xy * _OutputSize.xy;
    float2 source = pixel * (SOURCE_SIZE / _OutputSize.xy);
    float2 first = floor(source - float2(1.5, 0.5)) + 0.5;
    float2 d = source - first;
    float4 dx = d.x - float4(0.0, 1.0, 2.0, 3.0);
    float4 w = exp2(-4.0 * dx * dx);
    float norm = 1.0 / (w.x + w.y + w.z + w.w);
    float2 beam = cos(min(float2(d.y, 1.0 - d.y) * 0.7, 0.5) * 6.2831855) * 0.5 + 0.5;
    float2 at = first * TEXEL;
    float3 c = line_of_four(at, w) * (beam.x * norm) + line_of_four(at + float2(0.0, TEXEL.y), w) * (beam.y * norm);
    float phase = frac(pixel.x * 0.33333334);
    float3 mask = phase < 0.33333334 ? float3(1.0, 0.5, 0.5) : (phase < 0.6666667 ? float3(0.5, 1.0, 0.5) : float3(0.5, 0.5, 1.0));
    c *= mask;
    float m = max(max(max(c.b, c.g), c.r), 5.9604645e-8);
    return float4(c * (1.0 / m) * (m / (m * 0.48780488 + 0.51219511)), 1.0);
}
#else
float4 main(float3 at_in : TEXCOORD0) : COLOR {
    float2 d = frac(at_in.xy);
    float2 first = at_in.xy - d + 0.5;
    float right = 1.0 / (1.0 + exp2(4.0 - 8.0 * d.x));
    float2 t = min(float2(d.y, 1.0 - d.y) * 1.4, 1.0) - 0.5;
    float2 t2 = t * t;
    float2 beam = 0.5 - t * (1.5703204 + t2 * (-2.5684607 + t2 * 1.1498051));
    float sum = beam.x + beam.y;
    float2 at = (first + float2(right, beam.y / sum)) * TEXEL;
    half3 c = tex2D(_MainTex, at).rgb * sum;
    half group = floor(frac(at_in.z) * 3.0);
    c *= 1.0 - 0.5 * saturate(abs(group - half3(0.0, 1.0, 2.0)));
    half m = max(max(c.r, c.g), c.b);
    return float4(c / (m * 0.48780488 + 0.51219511), 1.0);
}
#endif
)";

// Hidden/Internal-Colored: the vertex colour times _Color.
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

}  // namespace

const std::vector<CgPort>& cg_ports() {
    static const std::vector<CgPort> ports = {
        {"Unlit/NormalShader", 0, kTexturedVertex, kNormalFragment},
        {"Unlit/ColorTransformShader", 0, kTexturedVertex, kColorTransformFragment},
        {"Unlit/CRTShader", 0, kCrtVertex, kCrtFragment},
        {"Hidden/BlitCopy", 0, kTexturedVertex, kBlitFragment},
        {"Hidden/Internal-Colored", 0, kColoredVertex, kColoredFragment},
    };
    return ports;
}

}  // namespace radical::render
