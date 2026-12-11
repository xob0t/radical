// The GXM fill benchmark (tools/vita-engine/build.sh -- -DRADICAL_VITA_GPU_BENCH=ON): what one full-screen pass and
// one scene cost the console's GPU, by shader, texture, target and memory, measured with the GPU drained before and
// after each scene (gxm::finish_for_tests). Each quad cost is (scene with N quads - the same scene with none) / N, so
// the scene's own begin, load and store fall out; the scene costs are those of a scene with nothing but a clear.
//
// Vita3K runs it (to check it draws), but only a console's times mean anything.
#include <psp2/power.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm.h"

namespace radical::vita_bench {

namespace {

using gfx::Device;
using gfx::Stage;

constexpr int kW = 960, kH = 544;
constexpr int kQuads = 8;   // quads in a measured scene
constexpr int kRepeats = 7;  // median of

// --- programs ---------------------------------------------------------------------------------------------------------

const char* const kVertex = R"(
void main(float3 position : POSITION, float4 color : COLOR, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float2 o_texcoord : TEXCOORD0) {
    o_position = float4(position, 1.0);
    o_color = color;
    o_texcoord = texcoord;
}
)";

struct FragmentSource {
    const char* name;
    const char* cg;
};

// Each is a shape the games' full-screen passes have: a constant, Sprites/Default (one non-dependent read times the
// vertex colour, premultiplied), the same in half precision, two reads (ShadowInWater), a dependent read, an alpha
// cut (Sprites/Mask) and pure arithmetic.
const FragmentSource kFragments[] = {
    {"const", R"(
uniform float4 _Color;
float4 main() : COLOR { return _Color; }
)"},
    {"tex", R"(
uniform sampler2D _MainTex;
float4 main(float2 texcoord : TEXCOORD0) : COLOR { return tex2D(_MainTex, texcoord); }
)"},
    {"sprite", R"(
uniform sampler2D _MainTex;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = tex2D(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    return c;
}
)"},
    {"sprite-half", R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = (half4)tex2D(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    return c;
}
)"},
    {"sprite-fixed", R"(
uniform sampler2D _MainTex;
fixed4 main(fixed4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    fixed4 c = (fixed4)tex2D(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    return c;
}
)"},
    {"two-tex", R"(
uniform float4 _Color;
uniform sampler2D _MainTex;
uniform sampler2D _MaskTex;
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float4 m = tex2D(_MaskTex, uv);
    float4 t = tex2D(_MainTex, uv);
    float4 tc = t * _Color;
    return float4(tc.rgb, m.r * t.a * tc.a);
}
)"},
    {"two-tex-half", R"(
uniform half4 _Color;
uniform sampler2D _MainTex;
uniform sampler2D _MaskTex;
half4 main(float2 uv : TEXCOORD0) : COLOR {
    half4 m = (half4)tex2D(_MaskTex, uv);
    half4 t = (half4)tex2D(_MainTex, uv);
    half4 tc = t * _Color;
    return half4(tc.rgb, m.r * t.a * tc.a);
}
)"},
    {"dependent", R"(
uniform sampler2D _MainTex;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    return tex2D(_MainTex, texcoord * 0.5 + 0.25) * color;
}
)"},
    {"sprite-dep", R"(
uniform sampler2D _MainTex;
uniform float4 _Color;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = tex2D(_MainTex, texcoord * (_Color.x * (1.0 / 0.9))) * color;
    c.rgb *= c.a;
    return c;
}
)"},
    {"clip", R"(
uniform sampler2D _MainTex;
uniform float4 _Color;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 t = tex2D(_MainTex, texcoord);
    clip(t.a - 0.5);
    return _Color;
}
)"},
    {"clip-half", R"(
uniform sampler2D _MainTex;
uniform half4 _Color;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 t = (half4)tex2D(_MainTex, texcoord);
    clip(t.a - half(0.5));
    return _Color;
}
)"},
    {"shadow-in-water", R"(
uniform float4 _Color;
uniform sampler2D _MainTex;
uniform sampler2D _MaskTex;
float4 main(float4 uv : TEXCOORD0) : COLOR {
    float4 m = tex2D(_MaskTex, uv.xy);
    float4 t = tex2D(_MainTex, uv.xy);
    float4 tc = t * _Color;
    return float4(tc.rgb, m.r * t.a * tc.a);
}
)"},
    {"amplify", R"(
uniform sampler2D _MainTex;
uniform sampler2D _MaskTex;
uniform sampler2D _LutTex;
half4 main(float4 texcoord : TEXCOORD0) : COLOR {
    half mask = half(1.0) - (half)tex2D(_MaskTex, texcoord.zw).r;
    half4 c = (half4)tex2D(_MainTex, texcoord.xy);
    half3 s = min(c.rgb, half3(0.999, 0.999, 0.999));
    float slice = floor((float)s.b * 31.0 + 0.5);
    float2 uv = float2(slice * (32.0 / 1024.0) + (float)s.r * (31.0 / 1024.0) + 0.5 / 1024.0,
                       (float)s.g * (31.0 / 32.0) + 0.5 / 32.0);
    half3 graded = (half3)tex2D(_LutTex, uv).rgb;
    return half4(s + mask * (graded - s), c.a);
}
)"},
    // Precision probes: drawn with and without fastprecision and read back (precision_probe).
    {"prec-uv", R"(
float4 main(float2 uv : TEXCOORD0) : COLOR {
    return float4(frac(uv.x * 512.0), frac(uv.y * 256.0), frac(uv.x * 2047.0 + uv.y * 3.0), 1.0);
}
)"},
    {"prec-uniform", R"(
uniform float4 _Color;
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float t = _Color.x * 1000.0;
    return float4(frac(t + uv.x), 0.5 + 0.5 * sin(_Color.y * 3000.0 + uv.x * 6.0), frac(sin(_Color.z * 500.0) * 43758.5),
                  1.0);
}
)"},
    {"prec-world", R"(
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float2 w = uv * float2(4000.0, 3000.0) - 1500.0;
    return float4(frac(w.x * 0.37), frac(w.y * 0.53), frac(length(w) * 0.11), 1.0);
}
)"},
    {"prec-dependent", R"(
uniform sampler2D _MainTex;
float4 main(float2 uv : TEXCOORD0) : COLOR { return tex2D(_MainTex, uv * 0.98 + 0.0103); }
)"},
    {"prec-sprite", R"(
uniform sampler2D _MainTex;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = tex2D(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    return c;
}
)"},
    {"alu", R"(
uniform float4 _Color;
float4 main(float4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    float4 c = color;
    for (int i = 0; i < 8; i++) c = c * _Color + float4(texcoord, texcoord.yx) * 0.125;
    return c;
}
)"},
    {"alu-half", R"(
uniform half4 _Color;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = color;
    half4 uv = half4(texcoord, texcoord.yx);
    for (int i = 0; i < 8; i++) c = c * _Color + uv * half(0.125);
    return c;
}
)"},
};

const char* const kHalfTexturePrelude = "#define tex2D(s, t) ((float4)(half4)tex2D(s, t))\n";

// The GXP header's figures (as validate_gxp reads them): primary program instructions, temporaries, dependent reads.
struct GxpFigures {
    unsigned instructions = 0, secondary = 0, temps = 0, dependent = 0;
};
GxpFigures figures(const std::vector<uint8_t>& g) {
    GxpFigures f;
    if (g.size() < 156) return f;
    auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, &g[o], 4); return unsigned(v); };
    f.instructions = u32(60);
    f.secondary = u32(68);
    f.temps = u32(52);
    f.dependent = u32(128);
    return f;
}

struct Fragment {
    std::string name;
    std::unique_ptr<gfx::Program> program;
};

// --- drawing ----------------------------------------------------------------------------------------------------------

struct Vertex {
    float x, y, z;
    uint8_t r, g, b, a;
    float u, v;
};

struct Bench {
    Device* dev = nullptr;
    std::unique_ptr<gfx::Program> vs;
    std::vector<Fragment> fragments;
    std::unique_ptr<gfx::Buffer> full, tiny;
    gfx::ProgramLayout layout;
    std::vector<std::string> results;

    gfx::Program* fragment(const std::string& name) {
        for (Fragment& f : fragments)
            if (f.name == name) return f.program.get();
        return nullptr;
    }

    void draw(gfx::Buffer* vb, gfx::Program* ps, const gfx::PipelineState& st) {
        gfx::DrawCall c;
        c.vs = vs.get();
        c.ps = ps;
        c.state = st;
        gfx::VertexAttrib a[3];
        a[0].semantic = gfx::Semantic::Position;
        a[0].format = gfx::AttribFormat::Float32;
        a[0].dim = 3;
        a[1].semantic = gfx::Semantic::Color;
        a[1].format = gfx::AttribFormat::UNorm8;
        a[1].dim = 4;
        a[1].offset = 12;
        a[2].semantic = gfx::Semantic::TexCoord;
        a[2].format = gfx::AttribFormat::Float32;
        a[2].dim = 2;
        a[2].offset = 16;
        c.attribs = a;
        c.attrib_count = 3;
        c.streams[0] = {vb, uint32_t(sizeof(Vertex)), 0};
        c.stream_count = 1;
        c.index_count = 6;
        dev->draw(c);
    }
};

// A quad whose texture coordinates run from 0 to `reps` (a source repeated `reps` times across it).
std::unique_ptr<gfx::Buffer> quad(Device* dev, float x0, float y0, float x1, float y1, float reps = 1.0f) {
    const uint8_t c[4] = {255, 200, 160, 200};
    const float n = reps;
    const Vertex v[6] = {
        {x0, y0, 0.5f, c[0], c[1], c[2], c[3], 0, n}, {x1, y0, 0.5f, c[0], c[1], c[2], c[3], n, n},
        {x0, y1, 0.5f, c[0], c[1], c[2], c[3], 0, 0}, {x1, y0, 0.5f, c[0], c[1], c[2], c[3], n, n},
        {x1, y1, 0.5f, c[0], c[1], c[2], c[3], n, 0}, {x0, y1, 0.5f, c[0], c[1], c[2], c[3], 0, 0},
    };
    return dev->create_buffer(gfx::BufferKind::Vertex, sizeof v, v, gfx::BufferUsage::Static);
}

std::unique_ptr<gfx::Texture> pattern(Device* dev, int w, int h, gfx::Format f = gfx::Format::RGBA8) {
    gfx::TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = f;
    std::vector<uint8_t> px(gfx::image_size(f, w, h));
    uint32_t s = 12345;
    for (size_t i = 0; i < px.size(); i++) {
        s = s * 1103515245u + 12345u;
        px[i] = uint8_t(s >> 16);
    }
    if (f == gfx::Format::RGBA8)  // half the texels transparent, so a cut keeps about half
        for (size_t i = 3; i < px.size(); i += 4) px[i] = (i / 4) % 7 < 3 ? 0 : 255;
    return dev->create_texture(d, px.data(), f == gfx::Format::RGBA8 ? size_t(w) * 4 : 0);
}

// The same pattern with its whole mip chain (RGBA8, box-filtered here; BC3 levels of the same noise), uploaded level by
// level as an asset's chain is.
std::unique_ptr<gfx::Texture> pattern_mipped(Device* dev, int w, int h, gfx::Format f = gfx::Format::RGBA8) {
    int levels = 1;
    while ((std::max(w, h) >> levels) > 0) levels++;
    gfx::TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = f;
    d.mips = levels;
    auto t = dev->create_texture(d);
    if (!t) return t;
    std::vector<uint8_t> px(gfx::image_size(f, w, h)), next;
    uint32_t s = 12345;
    for (size_t i = 0; i < px.size(); i++) {
        s = s * 1103515245u + 12345u;
        px[i] = uint8_t(s >> 16);
    }
    if (f == gfx::Format::RGBA8)
        for (size_t i = 3; i < px.size(); i += 4) px[i] = (i / 4) % 7 < 3 ? 0 : 255;
    for (int m = 0; m < levels; m++) {
        const int lw = std::max(1, w >> m), lh = std::max(1, h >> m);
        dev->update_texture(t.get(), m, px.data());
        if (m + 1 == levels) break;
        const int nw = std::max(1, lw >> 1), nh = std::max(1, lh >> 1);
        if (f == gfx::Format::RGBA8) {
            next.assign(size_t(nw) * nh * 4, 0);
            for (int y = 0; y < nh; y++)
                for (int x = 0; x < nw; x++)
                    for (int c = 0; c < 4; c++) {
                        const int x0 = std::min(lw - 1, 2 * x), x1 = std::min(lw - 1, 2 * x + 1);
                        const int y0 = std::min(lh - 1, 2 * y), y1 = std::min(lh - 1, 2 * y + 1);
                        const int sum = px[(size_t(y0) * lw + x0) * 4 + c] + px[(size_t(y0) * lw + x1) * 4 + c] +
                                        px[(size_t(y1) * lw + x0) * 4 + c] + px[(size_t(y1) * lw + x1) * 4 + c];
                        next[(size_t(y) * nw + x) * 4 + c] = uint8_t((sum + 2) / 4);
                    }
        } else {
            next.assign(gfx::image_size(f, nw, nh), 0);
            for (size_t i = 0; i < next.size(); i++) next[i] = px[i % px.size()];
        }
        px.swap(next);
    }
    return t;
}

std::unique_ptr<gfx::Texture> target(Device* dev, int w, int h, gfx::Format f) {
    gfx::TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = f;
    d.render_target = true;
    return dev->create_texture(d);
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

struct Case {
    std::string name;
    gfx::Texture* color = nullptr;  // null with depth null: the back buffer
    gfx::Texture* depth = nullptr;
    std::string fragment;
    gfx::Texture* tex0 = nullptr;
    gfx::Texture* tex1 = nullptr;
    gfx::Texture* tex2 = nullptr;
    bool blend = false;
    uint8_t write_mask = 15;
    bool keep_stencil = false;  // leave the target's depth/stencil as the last scene left it (else discarded first)
    bool stencil_write = false;  // colour masked, stencil Always/Replace (Sprites/Mask's pass)
    gfx::Filter filter = gfx::Filter::Bilinear;
    gfx::Buffer* quad = nullptr;  // null: the full-screen quad with coordinates 0..1
    gfx::Wrap wrap = gfx::Wrap::Clamp;
};

// One scene on the case's target: a colour clear and `quads` full-screen quads; its time from a drained GPU to a
// drained GPU.
double scene_ms(Bench& b, const Case& k, int quads) {
    Device* dev = b.dev;
    gfx::gxm::finish_for_tests();
    // Each scene starts from depth and stencil nobody needs (no load), unless the case is about loading them.
    if (!k.keep_stencil) dev->discard_depth_stencil(k.depth);
    const double t0 = platform::now();
    dev->set_render_target(k.color, k.depth);
    const float black[4] = {0, 0, 0, 1};
    dev->clear(true, black, false, 0, false, 0);
    gfx::PipelineState st;
    st.ztest = 0;
    st.zwrite = false;
    st.cull = 0;
    if (k.blend) {
        st.blend.src = 5;   // SrcAlpha
        st.blend.dst = 10;  // OneMinusSrcAlpha
        st.blend.src_alpha = 1;
        st.blend.dst_alpha = 10;
    }
    st.blend.write_mask = k.write_mask;
    if (k.stencil_write) {
        st.blend.write_mask = 0;
        st.stencil.enabled = true;
        st.stencil.ref = 1;
        st.stencil.front.pass = st.stencil.back.pass = 2;  // Replace
    }
    const float color[4] = {0.9f, 0.8f, 0.7f, 0.6f};
    dev->set_constants(Stage::Fragment, 0, color, sizeof color);
    gfx::Sampler s;
    s.filter = k.filter;
    s.wrap_u = s.wrap_v = k.wrap;
    dev->set_texture(Stage::Fragment, 0, k.tex0);
    dev->set_sampler(Stage::Fragment, 0, s);
    dev->set_texture(Stage::Fragment, 1, k.tex1 ? k.tex1 : k.tex0);
    dev->set_sampler(Stage::Fragment, 1, s);
    dev->set_texture(Stage::Fragment, 2, k.tex2 ? k.tex2 : k.tex0);
    dev->set_sampler(Stage::Fragment, 2, s);
    gfx::Program* ps = b.fragment(k.fragment);
    for (int i = 0; i < quads && ps; i++) b.draw(k.quad ? k.quad : b.full.get(), ps, st);
    if (!gfx::gxm::finish_for_tests()) return -1;
    return (platform::now() - t0) * 1000.0;
}

void run_case(Bench& b, const Case& k) {
    if (!b.fragment(k.fragment)) {
        RERROR("bench", "%s: no program %s", k.name.c_str(), k.fragment.c_str());
        return;
    }
    scene_ms(b, k, kQuads);  // warm: patched programs, uniforms
    std::vector<double> empty, full;
    for (int r = 0; r < kRepeats; r++) {
        empty.push_back(scene_ms(b, k, 0));
        full.push_back(scene_ms(b, k, kQuads));
    }
    const double e = median(empty), f = median(full);
    const double per = (f - e) / kQuads;
    char line[256];
    std::snprintf(line, sizeof line, "%-40s per quad %6.3f ms | scene: clear only %6.3f ms, %d quads %7.3f ms",
                  k.name.c_str(), per, e, kQuads, f);
    RLOG("bench", "%s", line);
    b.results.push_back(line);
}

// What a scene costs on its own, by target and depth memory: scenes of one tiny quad, each in its own scene, against
// the same quads in one scene.
void run_scene_case(Bench& b, const std::string& name, gfx::Texture* color, gfx::Texture* depth, bool stencil_keep) {
    Device* dev = b.dev;
    gfx::Program* ps = b.fragment("const");
    gfx::PipelineState st;
    st.ztest = 0;
    st.zwrite = false;
    st.cull = 0;
    gfx::PipelineState stencil = st;
    stencil.blend.write_mask = 0;
    stencil.stencil.enabled = true;
    stencil.stencil.ref = 1;
    stencil.stencil.front.pass = stencil.stencil.back.pass = 2;
    const float color4[4] = {0.5f, 0.5f, 0.5f, 1};
    auto one_scene = [&](bool first) {
        dev->set_render_target(color, depth);
        dev->set_constants(Stage::Fragment, 0, color4, sizeof color4);
        // The first scene clears depth and stencil as a camera does; a kept surface's scenes after it store and load.
        if (first) {
            const float black[4] = {0, 0, 0, 1};
            dev->clear(true, black, true, 0, true, 0);
        }
        b.draw(b.tiny.get(), ps, stencil_keep ? stencil : st);
    };
    std::vector<double> split, joined;
    for (int r = 0; r < kRepeats; r++) {
        gfx::gxm::finish_for_tests();
        double t0 = platform::now();
        for (int i = 0; i < kQuads; i++) {
            one_scene(i == 0);
            gfx::gxm::finish_for_tests();
        }
        split.push_back((platform::now() - t0) * 1000.0);
        t0 = platform::now();
        for (int i = 0; i < kQuads; i++) one_scene(i == 0);
        gfx::gxm::finish_for_tests();
        joined.push_back((platform::now() - t0) * 1000.0);
    }
    const double s = median(split), j = median(joined);
    char line[256];
    std::snprintf(line, sizeof line, "%-40s per scene %6.3f ms | %d scenes %7.3f ms, one scene %6.3f ms", name.c_str(),
                  (s - j) / (kQuads - 1), kQuads, s, j);
    RLOG("bench", "%s", line);
    b.results.push_back(line);
}

void set_clocks() {
    scePowerSetArmClockFrequency(444);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    RLOG("bench", "clocks: CPU %d MHz, GPU %d MHz, GPU crossbar %d MHz, bus %d MHz", scePowerGetArmClockFrequency(),
         scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency(), scePowerGetBusClockFrequency());
}

// Each precision probe drawn into a 512x256 target with and without fastprecision: the largest and mean difference
// of the read-back bytes.
void precision_probe(Bench& b, gfx::Texture* src) {
    Device* dev = b.dev;
    auto rt = target(dev, 512, 256, gfx::Format::RGBA8);
    if (!rt) return;
    for (const char* name : {"prec-uv", "prec-uniform", "prec-world", "prec-dependent", "prec-sprite"}) {
        std::vector<uint8_t> px[3];
        for (int fp = 0; fp < 3; fp++) {
            gfx::Program* ps = b.fragment(std::string(name) + (fp == 1 ? "/fp" : fp == 2 ? "/th" : ""));
            if (!ps) continue;
            dev->set_render_target(rt.get(), nullptr);
            const float black[4] = {0, 0, 0, 1};
            dev->clear(true, black, false, 0, false, 0);
            const float u[4] = {0.7371f, 0.8123f, 0.9531f, 1.0f};
            dev->set_constants(Stage::Fragment, 0, u, sizeof u);
            gfx::Sampler s;
            s.filter = gfx::Filter::Point;
            dev->set_texture(Stage::Fragment, 0, src);
            dev->set_sampler(Stage::Fragment, 0, s);
            gfx::PipelineState st;
            st.ztest = 0;
            st.zwrite = false;
            st.cull = 0;
            b.draw(b.full.get(), ps, st);
            dev->read_pixels(rt.get(), 0, 0, 512, 256, px[fp]);
        }
        for (int v = 1; v < 3; v++) {
            if (px[0].empty() || px[0].size() != px[v].size()) {
                RERROR("bench", "precision %s: no read-back", name);
                continue;
            }
            int worst = 0;
            double sum = 0;
            size_t over2 = 0;
            for (size_t i = 0; i < px[0].size(); i++) {
                const int d = std::abs(int(px[0][i]) - int(px[v][i]));
                worst = std::max(worst, d);
                sum += d;
                if (d > 2) over2++;
            }
            char line[256];
            std::snprintf(line, sizeof line, "precision %-16s %-15s vs as written: max %3d, mean %.3f, %.2f%% of bytes off by more than 2",
                          name, v == 1 ? "fastprecision" : "half textures", worst, sum / double(px[0].size()),
                          100.0 * double(over2) / double(px[0].size()));
            RLOG("bench", "%s", line);
            b.results.push_back(line);
        }
    }
}

// Mip chains: a texture whose every level is one colour, drawn into a target half (and a quarter) its size, must
// read the level that size picks. Uncompressed and BC3 (solid blocks), and a chain only level 0 of which was written
// (sampled as mip 0 alone).
void mip_probe(Bench& b) {
    Device* dev = b.dev;
    static const uint8_t kLevel[12][3] = {{255, 0, 0},   {0, 255, 0},   {0, 0, 255},   {255, 255, 0},
                                          {0, 255, 255}, {255, 0, 255}, {128, 128, 128}, {255, 255, 255},
                                          {64, 0, 0},    {0, 64, 0},    {0, 0, 64},    {64, 64, 0}};
    auto make = [&](gfx::Format f, int written) -> std::unique_ptr<gfx::Texture> {
        gfx::TextureDesc d;
        d.width = 1024;
        d.height = 512;
        d.format = f;
        d.mips = 11;
        auto t = dev->create_texture(d);
        for (int m = 0; t && m < written; m++) {
            const int w = std::max(1, d.width >> m), h = std::max(1, d.height >> m);
            const uint8_t* c = kLevel[m];
            std::vector<uint8_t> px;
            if (f == gfx::Format::RGBA8) {
                px.resize(size_t(w) * h * 4);
                for (size_t i = 0; i < px.size(); i += 4) {
                    px[i] = c[0];
                    px[i + 1] = c[1];
                    px[i + 2] = c[2];
                    px[i + 3] = 255;
                }
            } else {
                // BC3, every block one colour: alpha 255 (both endpoints), colour endpoints equal in RGB565.
                const uint16_t c565 = uint16_t(((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3));
                const size_t blocks = size_t(std::max(1, (w + 3) / 4)) * size_t(std::max(1, (h + 3) / 4));
                px.assign(blocks * 16, 0);
                for (size_t k = 0; k < blocks; k++) {
                    uint8_t* q = &px[k * 16];
                    q[0] = q[1] = 255;
                    q[8] = q[10] = uint8_t(c565 & 0xff);
                    q[9] = q[11] = uint8_t(c565 >> 8);
                }
            }
            dev->update_texture(t.get(), m, px.data());
        }
        return t;
    };
    struct Probe {
        const char* name;
        gfx::Format format;
        int written;
        int target_w, target_h;
        int want;  // the level the draw must read
    };
    const Probe probes[] = {
        {"RGBA8 at 1:1", gfx::Format::RGBA8, 11, 1024, 512, 0},
        {"RGBA8 at 2:1", gfx::Format::RGBA8, 11, 512, 256, 1},
        {"RGBA8 at 4:1", gfx::Format::RGBA8, 11, 256, 128, 2},
        {"BC3 at 2:1", gfx::Format::BC3, 11, 512, 256, 1},
        {"BC3 at 8:1", gfx::Format::BC3, 11, 128, 64, 3},
        {"RGBA8 at 2:1, level 0 only", gfx::Format::RGBA8, 1, 512, 256, 0},
    };
    for (const Probe& p : probes) {
        auto t = make(p.format, p.written);
        auto rt = target(dev, p.target_w, p.target_h, gfx::Format::RGBA8);
        gfx::Program* ps = b.fragment("tex");
        if (!t || !rt || !ps) {
            RERROR("bench", "mip probe %s: no texture, target or program", p.name);
            continue;
        }
        dev->set_render_target(rt.get(), nullptr);
        const float black[4] = {0, 0, 0, 1};
        dev->clear(true, black, false, 0, false, 0);
        gfx::Sampler s;
        s.filter = gfx::Filter::Bilinear;
        dev->set_texture(Stage::Fragment, 0, t.get());
        dev->set_sampler(Stage::Fragment, 0, s);
        gfx::PipelineState st;
        st.ztest = 0;
        st.zwrite = false;
        st.cull = 0;
        b.draw(b.full.get(), ps, st);
        std::vector<uint8_t> px;
        dev->read_pixels(rt.get(), 0, 0, p.target_w, p.target_h, px);
        const uint8_t* want = kLevel[p.want];
        size_t off = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4)
            if (std::abs(int(px[i]) - want[0]) > 8 || std::abs(int(px[i + 1]) - want[1]) > 8 ||
                std::abs(int(px[i + 2]) - want[2]) > 8)
                off++;
        char line[200];
        std::snprintf(line, sizeof line, "%s mip probe %-28s level %d expected: %u of %u pixels off (first %d,%d,%d)",
                      off == 0 && !px.empty() ? "PASS" : "FAIL", p.name, p.want, unsigned(off), unsigned(px.size() / 4),
                      px.empty() ? -1 : px[0], px.empty() ? -1 : px[1], px.empty() ? -1 : px[2]);
        RLOG("bench", "%s", line);
        b.results.push_back(line);
    }
}

}  // namespace

bool run_gpu_bench(Device* dev) {
    set_clocks();
    Bench b;
    b.dev = dev;
    b.layout.constants.push_back({"_Color", 0, 0, 16});
    b.layout.textures.push_back({"_MainTex", 0, -1});
    b.layout.textures.push_back({"_MaskTex", 1, -1});
    b.layout.textures.push_back({"_LutTex", 2, -1});
    gfx::gxm::CompileResult r;
    if (!gfx::gxm::compile_for_tests(Stage::Vertex, kVertex, {}, 0, 0, r)) {
        RERROR("bench", "vertex program: %s", r.log.c_str());
        return false;
    }
    b.vs = dev->create_program(Stage::Vertex, r.gxp.data(), r.gxp.size(), &b.layout);
    // Every fragment program as the games compile them (fastmath 0, fastprecision 0), and again with fastprecision
    // and with both, under "<name>/fp" and "<name>/fm+fp".
    for (const FragmentSource& f : kFragments) {
        struct Opt {
            const char* suffix;
            int fastmath, fastprecision;
        };
        for (const Opt& o : {Opt{"", 0, 0}, Opt{"/fp", 0, 1}, Opt{"/th", 0, 0}}) {
            const std::string name = std::string(f.name) + o.suffix;
            // "/th": texture results rounded to half (kHalfTexturePrelude), everything else as written.
            const std::string src = std::string(std::strcmp(o.suffix, "/th") == 0 ? kHalfTexturePrelude : "") + f.cg;
            if (!gfx::gxm::compile_for_tests(Stage::Fragment, src, {}, o.fastmath, o.fastprecision, r)) {
                RERROR("bench", "fragment program %s: %s", name.c_str(), r.log.c_str());
                continue;
            }
            const GxpFigures g = figures(r.gxp);
            RLOG("bench", "program %-20s %3u instructions (+%u secondary), %u temporaries, %u dependent reads, %u "
                 "bytes, compiled in %.0f ms", name.c_str(), g.instructions, g.secondary, g.temps, g.dependent,
                 unsigned(r.gxp.size()), r.seconds * 1000.0);
            Fragment fr;
            fr.name = name;
            fr.program = dev->create_program(Stage::Fragment, r.gxp.data(), r.gxp.size(), &b.layout);
            if (fr.program) b.fragments.push_back(std::move(fr));
        }
    }
    b.full = quad(dev, -1, -1, 1, 1);
    b.tiny = quad(dev, -1, -1, -1 + 4.0f / kW, -1 + 4.0f / kH);

    // Sources: small, screen-sized and twice-the-screen swizzled RGBA8 (the last minified about 2:1 without mips), the
    // same as BC3, a linear non-power-of-two screen-sized one, and a render target read back as a texture.
    auto t64 = pattern(dev, 64, 64);
    auto t1k = pattern(dev, 1024, 512);
    auto t2k = pattern(dev, 2048, 1024);
    auto t2k_bc3 = pattern(dev, 2048, 1024, gfx::Format::BC3);
    auto t2k_mips = pattern_mipped(dev, 2048, 1024);
    auto t2k_bc3_mips = pattern_mipped(dev, 2048, 1024, gfx::Format::BC3);
    auto t_npot = pattern(dev, kW, kH);
    auto rt_src = target(dev, kW, kH, gfx::Format::RGBA8);
    auto lut = pattern(dev, 1024, 32);
    std::unique_ptr<gfx::Texture> solid;
    {
        gfx::TextureDesc sd;
        sd.width = sd.height = 64;
        std::vector<uint8_t> px(64 * 64 * 4, 255);
        solid = dev->create_texture(sd, px.data(), 64 * 4);
    }
    // Targets: the camera's (RGBA8 + D24S8, depth in LPDDR as the device makes it), the same with its depth in CDRAM,
    // one with no depth, an R8 mask, and the back buffer.
    auto rt = target(dev, kW, kH, gfx::Format::RGBA8);
    auto ds_lpddr = target(dev, kW, kH, gfx::Format::D24S8);
    auto ds_lpddr_keep = target(dev, kW, kH, gfx::Format::D24S8);
    gfx::gxm::set_depth_memory_for_tests(true);
    auto ds_cdram = target(dev, kW, kH, gfx::Format::D24S8);
    auto ds_cdram_keep = target(dev, kW, kH, gfx::Format::D24S8);
    gfx::gxm::set_depth_memory_for_tests(false);
    auto rt_plain = target(dev, kW, kH, gfx::Format::RGBA8);
    auto rt_r8 = target(dev, kW, kH, gfx::Format::R8);
    if (!t64 || !lut || !solid || !t1k || !t2k || !t_npot || !rt_src || !rt || !ds_lpddr || !ds_cdram || !rt_plain || !rt_r8 || !b.vs ||
        !b.full || !b.tiny) {
        RERROR("bench", "could not make the bench's textures, targets or programs");
        return false;
    }
    if (!t2k_bc3) RWARN("bench", "no BC3 source: its cases are skipped");
    // Something in the source target, so reading it isn't reading a cleared surface the GPU may shortcut.
    {
        Case k{"(fill the source target)", rt_src.get(), nullptr, "tex", t64.get()};
        scene_ms(b, k, 1);
    }
    const double t_start = platform::now();
    precision_probe(b, t2k.get());
    mip_probe(b);

    RLOG("bench", "--- scenes: what one scene costs on its own (a tiny quad per scene) ---");
    run_scene_case(b, "scene RGBA8 + D24S8 (LPDDR)", rt.get(), ds_lpddr.get(), false);
    run_scene_case(b, "scene RGBA8 + D24S8 (CDRAM)", rt.get(), ds_cdram.get(), false);
    run_scene_case(b, "scene RGBA8 + D24S8 (LPDDR), stencil kept", rt.get(), ds_lpddr_keep.get(), true);
    run_scene_case(b, "scene RGBA8 + D24S8 (CDRAM), stencil kept", rt.get(), ds_cdram_keep.get(), true);
    run_scene_case(b, "scene RGBA8, no depth", rt_plain.get(), nullptr, false);
    run_scene_case(b, "scene R8, no depth", rt_r8.get(), nullptr, false);
    run_scene_case(b, "scene back buffer + S8D24", nullptr, nullptr, false);
    run_scene_case(b, "scene back buffer + S8D24, stencil kept", nullptr, nullptr, true);

    RLOG("bench", "--- full-screen quads on RGBA8 + D24S8 (LPDDR) ---");
    gfx::Texture* c = rt.get();
    gfx::Texture* d = ds_lpddr.get();
    std::vector<Case> cases;
    auto add = [&](const std::string& name, const std::string& frag, gfx::Texture* t0, bool blend,
                   gfx::Texture* t1 = nullptr) {
        Case k;
        k.name = name;
        k.color = c;
        k.depth = d;
        k.fragment = frag;
        k.tex0 = t0;
        k.tex1 = t1;
        k.blend = blend;
        cases.push_back(k);
        return &cases.back();
    };
    for (const char* opt : {"", "/fp", "/th"}) {
        const std::string o = opt;
        add("const blend" + o, "const" + o, t64.get(), true);
        add("tex 64 opaque" + o, "tex" + o, t64.get(), false);
        add("sprite 64 blend" + o, "sprite" + o, t64.get(), true);
        add("sprite-half 64 blend" + o, "sprite-half" + o, t64.get(), true);
        add("two-tex 64+64 blend" + o, "two-tex" + o, t64.get(), true);
        add("two-tex-half 64+64 blend" + o, "two-tex-half" + o, t64.get(), true);
        add("dependent 64 blend" + o, "dependent" + o, t64.get(), true);
        add("alu opaque" + o, "alu" + o, t64.get(), false);
        add("alu-half opaque" + o, "alu-half" + o, t64.get(), false);
        add("shadow-in-water 64+64 blend" + o, "shadow-in-water" + o, t64.get(), true);
        add("shadow-in-water 64+64 blend rgb-only" + o, "shadow-in-water" + o, t64.get(), true)->write_mask = 14;
        add("shadow-in-water 960 RT+64 blend rgb-only" + o, "shadow-in-water" + o, rt_src.get(), true, t64.get())
            ->write_mask = 14;
        Case* am = add("amplify RT+64+lut opaque" + o, "amplify" + o, rt_src.get(), false, t64.get());
        am->tex2 = lut.get();
        Case* m = add("clip 64 stencil-only" + o, "clip" + o, t64.get(), false);
        m->stencil_write = true;
    }
    // Write masks: a mask that isn't all four channels.
    add("const opaque rgb-only", "const", t64.get(), false)->write_mask = 14;
    add("const blend rgb-only", "const", t64.get(), true)->write_mask = 14;
    add("sprite 64 blend rgb-only", "sprite", t64.get(), true)->write_mask = 14;
    // Sources, with the games' Sprites/Default.
    add("sprite 1024x512 blend", "sprite", t1k.get(), true);
    add("sprite 2048x1024 blend", "sprite", t2k.get(), true);
    add("sprite 2048x1024 point blend", "sprite", t2k.get(), true)->filter = gfx::Filter::Point;
    if (t2k_bc3) add("sprite 2048x1024 BC3 blend", "sprite", t2k_bc3.get(), true);
    if (t2k_mips) {
        add("sprite 2048x1024 mipped blend", "sprite", t2k_mips.get(), true);
        add("sprite 2048x1024 mipped trilinear blend", "sprite", t2k_mips.get(), true)->filter = gfx::Filter::Trilinear;
    }
    if (t2k_bc3_mips) add("sprite 2048x1024 BC3 mipped blend", "sprite", t2k_bc3_mips.get(), true);
    add("sprite 960x544 linear blend", "sprite", t_npot.get(), true);
    add("sprite 960x544 render target blend", "sprite", rt_src.get(), true);
    add("two-tex 2048x1024+64 blend", "two-tex", t2k.get(), true, t64.get());
    add("two-tex 960x544 RT+64 blend", "two-tex", rt_src.get(), true, t64.get());
    Case* m = add("clip 2048x1024 stencil-only", "clip", t2k.get(), false);
    m->stencil_write = true;
    m = add("clip 1024x512 stencil-only", "clip", t1k.get(), false);
    m->stencil_write = true;
    {
        Case* am = add("amplify RT+64+lut opaque, back buffer", "amplify", rt_src.get(), false, t64.get());
        am->tex2 = lut.get();
        am->color = nullptr;
        am->depth = nullptr;
    }
    for (const Case& k : cases) run_case(b, k);

    // Minified sources without and with their mip chain: a 512x512 source repeated `reps` times across the target, so
    // a target pixel covers about 512 * reps / 544 source texels vertically (0.53 * reps across). Which formats a
    // chain pays for, and from what ratio: what a texture imported without mips costs when it is drawn small.
    RLOG("bench", "--- minified 512x512 sources, without and with a mip chain ---");
    {
        std::unique_ptr<gfx::Buffer> reps_quad[4];
        const int reps[4] = {1, 2, 4, 8};
        for (int i = 0; i < 4; i++) reps_quad[i] = quad(dev, -1, -1, 1, 1, float(reps[i]));
        struct Src {
            const char* name;
            gfx::Format format;
        };
        std::vector<Case> mins;
        std::vector<std::unique_ptr<gfx::Texture>> keep;
        for (const Src& src : {Src{"RGBA8", gfx::Format::RGBA8}, Src{"BC3", gfx::Format::BC3}, Src{"BC1", gfx::Format::BC1}}) {
            auto flat = pattern(dev, 512, 512, src.format);
            auto chain = pattern_mipped(dev, 512, 512, src.format);
            if (!flat || !chain) {
                RWARN("bench", "no %s 512x512 source: its minified cases are skipped", src.name);
                continue;
            }
            for (int i = 0; i < 4; i++) {
                char ratio[32];
                std::snprintf(ratio, sizeof ratio, " x%d (%.1f:1)", reps[i], 512.0 * reps[i] / kH);
                Case k;
                k.color = c;
                k.depth = d;
                k.fragment = "sprite";
                k.blend = true;
                k.quad = reps_quad[i].get();
                k.wrap = gfx::Wrap::Repeat;
                k.tex0 = flat.get();
                k.name = std::string("min ") + src.name + ratio;
                mins.push_back(k);
                k.tex0 = chain.get();
                k.name = std::string("min ") + src.name + " mipped" + ratio;
                mins.push_back(k);
                if (reps[i] == 4) {
                    k.filter = gfx::Filter::Trilinear;
                    k.name = std::string("min ") + src.name + " mipped trilinear" + ratio;
                    mins.push_back(k);
                    k.filter = gfx::Filter::Bilinear;
                }
                if (reps[i] == 1 || reps[i] == 4) {
                    // The same read made dependent (its coordinates computed in the fragment program).
                    k.fragment = "sprite-dep";
                    k.tex0 = flat.get();
                    k.name = std::string("min ") + src.name + " dependent" + ratio;
                    mins.push_back(k);
                    k.tex0 = chain.get();
                    k.name = std::string("min ") + src.name + " mipped dependent" + ratio;
                    mins.push_back(k);
                }
            }
            keep.push_back(std::move(flat));
            keep.push_back(std::move(chain));
        }
        for (const Case& k : mins) run_case(b, k);
    }

    // Scenes that load stencil a mask pass left: a noisy mask (every few pixels) and a solid one.
    RLOG("bench", "--- scenes loading the stencil a mask pass wrote ---");
    for (int solid_mask = 0; solid_mask < 2; solid_mask++) {
        Case prep;
        prep.name = "(mask)";
        prep.color = c;
        prep.depth = ds_lpddr_keep.get();
        prep.fragment = "clip";
        prep.tex0 = solid_mask ? solid.get() : t64.get();
        prep.stencil_write = true;
        scene_ms(b, prep, 1);  // discards first, then writes the mask; kept from now on
        for (const char* f : {"const", "sprite"}) {
            Case k;
            k.name = std::string(f) + " 64 blend, loading a " + (solid_mask ? "solid" : "noisy") + " mask";
            k.color = c;
            k.depth = ds_lpddr_keep.get();
            k.fragment = f;
            k.tex0 = t64.get();
            k.blend = true;
            k.keep_stencil = true;
            run_case(b, k);
        }
    }
    cases.clear();

    RLOG("bench", "--- the same on other targets ---");
    std::vector<Case> others;
    for (int t = 0; t < 4; t++) {
        const char* where[] = {"D24S8 in CDRAM", "no depth", "R8 target", "back buffer"};
        gfx::Texture* col[] = {rt.get(), rt_plain.get(), rt_r8.get(), nullptr};
        gfx::Texture* dep[] = {ds_cdram.get(), nullptr, nullptr, nullptr};
        for (const char* f : {"const", "sprite", "two-tex"}) {
            Case k;
            k.name = std::string(f) + " 64 blend, " + where[t];
            k.color = col[t];
            k.depth = dep[t];
            k.fragment = f;
            k.tex0 = t64.get();
            k.blend = true;
            others.push_back(k);
        }
    }
    for (const Case& k : others) run_case(b, k);

    RLOG("bench", "measured in %.1f s; summary:", platform::now() - t_start);
    for (const std::string& line : b.results) RLOG("bench", "  %s", line.c_str());
    return true;
}

}  // namespace radical::vita_bench
