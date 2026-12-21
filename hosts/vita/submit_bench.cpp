// The GXM submission benchmark (tools/vita-engine/build.sh --submit-bench): what one draw costs the
// console's CPU, through the device (gfx::Device::draw, with what changes between draws varied) and as raw sceGxm
// calls. Every draw is a 4x4-pixel quad into a small target, so the GPU keeps up and the times are the CPU's.
//
// Each case runs kDraws draws in a scene, kRepeats times; the result is the median time per draw. Vita3K runs it (to
// check it draws), but only a console's times mean anything.
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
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

constexpr int kDraws = 400;
constexpr int kRepeats = 9;

// Sprites/Default's shape: the object transform from unity_ObjectToWorld and unity_MatrixVP (32 floats), the vertex
// colour times _Color.
const char* const kVertex = R"(
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
uniform float4 _Color;
void main(float3 position : POSITION, float4 color : COLOR, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float2 o_texcoord : TEXCOORD0) {
    float4 w = unity_ObjectToWorld[0] * position.x;
    w = unity_ObjectToWorld[1] * position.y + w;
    w = unity_ObjectToWorld[2] * position.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    o_position = c;
    o_color = color * _Color;
    o_texcoord = texcoord;
}
)";

const char* const kFragment = R"(
uniform sampler2D _MainTex;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = (half4)tex2D(_MainTex, texcoord) * color;
    c.rgb *= c.a;
    return c;
}
)";

// The same with a fragment uniform, as many game shaders have.
const char* const kFragmentTint = R"(
uniform sampler2D _MainTex;
uniform half4 _Tint;
half4 main(half4 color : COLOR0, float2 texcoord : TEXCOORD0) : COLOR {
    half4 c = (half4)tex2D(_MainTex, texcoord) * color * _Tint;
    c.rgb *= c.a;
    return c;
}
)";

// A game's sprite programs: Sprites/Default's vertex uniforms from three constant slots (the object's transform, the
// camera's, and the material's colours and flip, as Unity's cbuffers lay them out), and a half-precision tint.
const char* const kVertexGame = R"(
uniform float4 unity_ObjectToWorld[4];
uniform float4 unity_MatrixVP[4];
uniform float4 _Color;
uniform float4 _RendererColor;
uniform float2 _Flip;
void main(float3 position : POSITION, float4 color : COLOR, float2 texcoord : TEXCOORD0,
          out float4 o_position : POSITION, out float4 o_color : COLOR0, out float2 o_texcoord : TEXCOORD0) {
    float3 p = float3(position.xy * _Flip, position.z);
    float4 w = unity_ObjectToWorld[0] * p.x;
    w = unity_ObjectToWorld[1] * p.y + w;
    w = unity_ObjectToWorld[2] * p.z + w;
    w = w + unity_ObjectToWorld[3];
    float4 c = unity_MatrixVP[0] * w.x;
    c = unity_MatrixVP[1] * w.y + c;
    c = unity_MatrixVP[2] * w.z + c;
    c = unity_MatrixVP[3] * w.w + c;
    o_position = c;
    o_color = color * _Color * _RendererColor;
    o_texcoord = texcoord;
}
)";

struct Vertex {
    float x, y, z;
    uint8_t r, g, b, a;
    float u, v;
};

// GPU-mapped LPDDR the raw cases own.
struct Mapped {
    SceUID uid = -1;
    uint8_t* p = nullptr;
    size_t size = 0;
    bool mapped = false;
    bool make(size_t n) {
        size = (n + 0xfffff) & ~size_t(0xfffff);
        uid = sceKernelAllocMemBlock("submit-bench", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, nullptr);
        if (uid < 0) return false;
        void* base = nullptr;
        if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) return false;
        if (sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ) < 0) return false;
        p = static_cast<uint8_t*>(base);
        mapped = true;
        return true;
    }
    ~Mapped() {
        if (mapped && p) sceGxmUnmapMemory(p);
        if (uid >= 0) sceKernelFreeMemBlock(uid);
    }
};

struct Bench {
    Device* dev = nullptr;
    gfx::ProgramLayout vs_layout, ps_layout;
    std::unique_ptr<gfx::Program> vs, ps, ps2, ps_tint;
    std::unique_ptr<gfx::Buffer> quads[2];
    std::unique_ptr<gfx::Texture> tex[2];
    std::unique_ptr<gfx::Texture> rt;
    gfx::VertexAttrib attribs[3];
    float vs_consts[36] = {};
    float ps_consts[4] = {1, 1, 1, 1};
    uint64_t version = 1;
    std::vector<std::string> results;

    gfx::DrawCall call(gfx::Program* p, gfx::Buffer* vb) {
        gfx::DrawCall c;
        c.vs = vs.get();
        c.ps = p;
        c.state.blend.src = 1;  // One, OneMinusSrcAlpha: Sprites/Default
        c.state.blend.dst = 10;
        c.state.blend.src_alpha = 1;
        c.state.blend.dst_alpha = 10;
        c.state.ztest = 0;
        c.state.zwrite = false;
        c.state.cull = 0;
        c.attribs = attribs;
        c.attrib_count = 3;
        c.streams[0] = {vb, uint32_t(sizeof(Vertex)), 0};
        c.stream_count = 1;
        c.index_count = 6;
        return c;
    }

    void begin() {
        dev->set_render_target(rt.get(), nullptr);
        const float black[4] = {0, 0, 0, 1};
        dev->clear(true, black, false, 0, false, 0);
        dev->set_constants(Stage::Vertex, 0, vs_consts, sizeof vs_consts);
        dev->set_constants(Stage::Fragment, 0, ps_consts, sizeof ps_consts);
        gfx::Sampler s;
        s.filter = gfx::Filter::Bilinear;
        dev->set_texture(Stage::Fragment, 0, tex[0].get());
        dev->set_sampler(Stage::Fragment, 0, s);
        gfx::DrawCall c = call(ps.get(), quads[0].get());
        dev->draw(c);  // the scene begins, programs and state bound
    }

    // Runs `per_draw(i)` kDraws times in a scene, kRepeats times; logs the median per draw in µs.
    double measure(const char* name, const std::function<void()>& setup, const std::function<void(int)>& per_draw,
                   const std::function<void()>& teardown = nullptr) {
        std::vector<double> t;
        for (int r = 0; r < kRepeats; r++) {
            begin();
            if (setup) setup();
            const double t0 = platform::now();
            for (int i = 0; i < kDraws; i++) per_draw(i);
            const double dt = platform::now() - t0;
            if (teardown) teardown();
            gfx::gxm::forget_state_for_tests();
            gfx::gxm::finish_for_tests();
            t.push_back(dt);
        }
        std::sort(t.begin(), t.end());
        const double us = t[t.size() / 2] * 1e6 / kDraws;
        char line[200];
        std::snprintf(line, sizeof line, "submit %-58s %6.2f us/draw (min %.2f, max %.2f)", name, us,
                      t.front() * 1e6 / kDraws, t.back() * 1e6 / kDraws);
        RLOG("bench", "%s", line);
        results.push_back(line);
        return us;
    }
};

std::unique_ptr<gfx::Buffer> quad(Device* dev, float x, float y) {
    const float s = 4.0f / 64.0f;  // 4 pixels of a 64x64 target
    const Vertex v[6] = {
        {x, y, 0.5f, 255, 255, 255, 255, 0, 1},         {x + s, y, 0.5f, 255, 255, 255, 255, 1, 1},
        {x, y + s, 0.5f, 255, 255, 255, 255, 0, 0},     {x + s, y, 0.5f, 255, 255, 255, 255, 1, 1},
        {x + s, y + s, 0.5f, 255, 255, 255, 255, 1, 0}, {x, y + s, 0.5f, 255, 255, 255, 255, 0, 0},
    };
    return dev->create_buffer(gfx::BufferKind::Vertex, sizeof v, v, gfx::BufferUsage::Static);
}

std::unique_ptr<gfx::Texture> solid(Device* dev, uint8_t r, uint8_t g, uint8_t b) {
    gfx::TextureDesc d;
    d.width = 64;
    d.height = 64;
    d.format = gfx::Format::RGBA8;
    std::vector<uint8_t> px(64 * 64 * 4);
    for (size_t i = 0; i < px.size(); i += 4) {
        px[i] = r;
        px[i + 1] = g;
        px[i + 2] = b;
        px[i + 3] = 255;
    }
    return dev->create_texture(d, px.data(), 64 * 4);
}

}  // namespace

bool run_submit_bench(Device* dev) {
    scePowerSetArmClockFrequency(444);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    RLOG("bench", "clocks: CPU %d MHz, GPU %d MHz, bus %d MHz", scePowerGetArmClockFrequency(),
         scePowerGetGpuClockFrequency(), scePowerGetBusClockFrequency());
    Bench b;
    b.dev = dev;
    b.vs_layout.constants.push_back({"unity_ObjectToWorld", 0, 0, 64});
    b.vs_layout.constants.push_back({"unity_MatrixVP", 0, 64, 64});
    b.vs_layout.constants.push_back({"_Color", 0, 128, 16});
    b.ps_layout.textures.push_back({"_MainTex", 0, -1});
    b.ps_layout.constants.push_back({"_Tint", 0, 0, 16});
    gfx::gxm::CompileResult r;
    if (!gfx::gxm::compile_for_tests(Stage::Vertex, kVertex, {}, 0, 0, r)) {
        RERROR("bench", "vertex program: %s", r.log.c_str());
        return false;
    }
    b.vs = dev->create_program(Stage::Vertex, r.gxp.data(), r.gxp.size(), &b.vs_layout);
    if (!gfx::gxm::compile_for_tests(Stage::Fragment, kFragment, {}, 0, 0, r)) {
        RERROR("bench", "fragment program: %s", r.log.c_str());
        return false;
    }
    b.ps = dev->create_program(Stage::Fragment, r.gxp.data(), r.gxp.size(), &b.ps_layout);
    b.ps2 = dev->create_program(Stage::Fragment, r.gxp.data(), r.gxp.size(), &b.ps_layout);  // a second program
    if (!gfx::gxm::compile_for_tests(Stage::Fragment, kFragmentTint, {}, 0, 0, r)) {
        RERROR("bench", "fragment program: %s", r.log.c_str());
        return false;
    }
    b.ps_tint = dev->create_program(Stage::Fragment, r.gxp.data(), r.gxp.size(), &b.ps_layout);
    if (!b.vs || !b.ps || !b.ps2 || !b.ps_tint) return false;
    b.attribs[0].semantic = gfx::Semantic::Position;
    b.attribs[0].format = gfx::AttribFormat::Float32;
    b.attribs[0].dim = 3;
    b.attribs[1].semantic = gfx::Semantic::Color;
    b.attribs[1].format = gfx::AttribFormat::UNorm8;
    b.attribs[1].dim = 4;
    b.attribs[1].offset = 12;
    b.attribs[2].semantic = gfx::Semantic::TexCoord;
    b.attribs[2].format = gfx::AttribFormat::Float32;
    b.attribs[2].dim = 2;
    b.attribs[2].offset = 16;
    b.quads[0] = quad(dev, -0.5f, -0.5f);
    b.quads[1] = quad(dev, 0.25f, 0.25f);
    b.tex[0] = solid(dev, 255, 128, 0);
    b.tex[1] = solid(dev, 0, 128, 255);
    gfx::TextureDesc td;
    td.width = 64;
    td.height = 64;
    td.format = gfx::Format::RGBA8;
    td.render_target = true;
    b.rt = dev->create_texture(td);
    // Identity transforms, _Color white.
    for (int k = 0; k < 4; k++) {
        b.vs_consts[k * 4 + k] = 1.0f;
        b.vs_consts[16 + k * 4 + k] = 1.0f;
        b.vs_consts[32 + k] = 1.0f;
    }

    // --- through the device -------------------------------------------------------------------------------------
    gfx::DrawCall same = b.call(b.ps.get(), b.quads[0].get());
    b.measure("device: nothing changes", nullptr, [&](int) { dev->draw(same); });
    b.measure("device: vertex constants change (versioned)", nullptr, [&](int i) {
        b.vs_consts[12] = float(i & 1) * 1e-3f;
        dev->set_constants_versioned(Stage::Vertex, 0, b.vs_consts, sizeof b.vs_consts, ++b.version);
        dev->draw(same);
    });
    b.measure("device: vertex constants change (unversioned)", nullptr, [&](int i) {
        b.vs_consts[12] = float(i & 1) * 1e-3f;
        dev->set_constants(Stage::Vertex, 0, b.vs_consts, sizeof b.vs_consts);
        dev->draw(same);
    });
    b.measure("device: texture alternates", nullptr, [&](int i) {
        dev->set_texture(Stage::Fragment, 0, b.tex[i & 1].get());
        dev->draw(same);
    });
    gfx::DrawCall other_vb = b.call(b.ps.get(), b.quads[1].get());
    b.measure("device: vertex buffer alternates", nullptr, [&](int i) { dev->draw(i & 1 ? other_vb : same); });
    gfx::DrawCall other_ps = b.call(b.ps2.get(), b.quads[0].get());
    b.measure("device: fragment program alternates", nullptr, [&](int i) { dev->draw(i & 1 ? other_ps : same); });
    gfx::DrawCall other_blend = same;
    other_blend.state.blend.src = 5;  // SrcAlpha
    b.measure("device: blend alternates", nullptr, [&](int i) { dev->draw(i & 1 ? other_blend : same); });
    b.measure("device: sprite (vertex constants, texture, buffer change)", nullptr, [&](int i) {
        b.vs_consts[12] = float(i & 1) * 1e-3f;
        dev->set_constants_versioned(Stage::Vertex, 0, b.vs_consts, sizeof b.vs_consts, ++b.version);
        dev->set_texture(Stage::Fragment, 0, b.tex[i & 1].get());
        dev->draw(i & 1 ? other_vb : same);
    });
    gfx::DrawCall tint = b.call(b.ps_tint.get(), b.quads[0].get());
    gfx::DrawCall tint_vb = b.call(b.ps_tint.get(), b.quads[1].get());
    uint64_t tint_versions[2] = {0, 0};
    float tints[2][4] = {{1, 1, 1, 1}, {1, 0.5f, 0.5f, 1}};
    b.measure("device: sprite + fragment uniforms alternate (2 materials)", nullptr, [&](int i) {
        b.vs_consts[12] = float(i & 1) * 1e-3f;
        dev->set_constants_versioned(Stage::Vertex, 0, b.vs_consts, sizeof b.vs_consts, ++b.version);
        if (!tint_versions[i & 1]) tint_versions[i & 1] = ++b.version;
        dev->set_constants_versioned(Stage::Fragment, 0, tints[i & 1], 16, tint_versions[i & 1]);
        dev->set_texture(Stage::Fragment, 0, b.tex[i & 1].get());
        dev->draw(i & 1 ? tint_vb : tint);
    });
    b.measure("device: sprite + fragment uniforms unchanged", nullptr, [&](int i) {
        b.vs_consts[12] = float(i & 1) * 1e-3f;
        dev->set_constants_versioned(Stage::Vertex, 0, b.vs_consts, sizeof b.vs_consts, ++b.version);
        if (!tint_versions[0]) tint_versions[0] = ++b.version;
        dev->set_constants_versioned(Stage::Fragment, 0, tints[0], 16, tint_versions[0]);
        dev->set_texture(Stage::Fragment, 0, b.tex[i & 1].get());
        dev->draw(i & 1 ? tint_vb : tint);
    });

    // --- raw sceGxm ---------------------------------------------------------------------------------------------
    auto* ctx = static_cast<SceGxmContext*>(gfx::gxm::context_for_tests());
    Mapped mem;
    if (!ctx || !mem.make(1 << 20)) {
        RERROR("bench", "no context or mapped memory");
        return false;
    }
    // Layout of `mem`: indices, two quads, then uniform buffers.
    auto* indices = reinterpret_cast<uint16_t*>(mem.p);
    for (int i = 0; i < 6; i++) indices[i] = uint16_t(i);
    auto* verts = reinterpret_cast<Vertex*>(mem.p + 256);
    {
        const float s = 4.0f / 64.0f;
        const Vertex v[6] = {
            {0, 0, 0.5f, 255, 255, 255, 255, 0, 1}, {s, 0, 0.5f, 255, 255, 255, 255, 1, 1},
            {0, s, 0.5f, 255, 255, 255, 255, 0, 0}, {s, 0, 0.5f, 255, 255, 255, 255, 1, 1},
            {s, s, 0.5f, 255, 255, 255, 255, 1, 0}, {0, s, 0.5f, 255, 255, 255, 255, 0, 0},
        };
        std::memcpy(verts, v, sizeof v);
        std::memcpy(verts + 6, v, sizeof v);
    }
    uint8_t* ubs = mem.p + 4096;  // kDraws uniform buffers of 256 bytes
    for (int i = 0; i < kDraws; i++) std::memcpy(ubs + size_t(i) * 256, b.vs_consts, sizeof b.vs_consts);
    const unsigned vub_bytes = 36 * 4;
    const auto* tex0 = static_cast<const SceGxmTexture*>(gfx::gxm::texture_for_tests(b.tex[0].get()));
    const auto* tex1 = static_cast<const SceGxmTexture*>(gfx::gxm::texture_for_tests(b.tex[1].get()));

    b.measure("raw: loop and timer only", nullptr, [&](int) {});
    b.measure("raw: platform::now()", nullptr, [&](int) { (void)platform::now(); });
    b.measure("raw: sceGxmDraw", nullptr,
              [&](int) { sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6); });
    b.measure("raw: SetVertexStream + Draw", nullptr, [&](int i) {
        sceGxmSetVertexStream(ctx, 0, verts + (i & 1) * 6);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: SetFragmentTexture + Draw", nullptr, [&](int i) {
        sceGxmSetFragmentTexture(ctx, 0, i & 1 ? tex1 : tex0);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: ReserveVertexDefaultUB + 144 B copy + Draw", nullptr, [&](int) {
        void* ub = nullptr;
        sceGxmReserveVertexDefaultUniformBuffer(ctx, &ub);
        std::memcpy(ub, b.vs_consts, vub_bytes);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: ReserveVertexDefaultUB (no copy) + Draw", nullptr, [&](int) {
        void* ub = nullptr;
        sceGxmReserveVertexDefaultUniformBuffer(ctx, &ub);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: SetVertexDefaultUniformBuffer (own memory) + Draw", nullptr, [&](int i) {
        sceGxmSetVertexDefaultUniformBuffer(ctx, ubs + size_t(i) * 256);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: 144 B copy to own memory + SetVertexDefaultUB + Draw", nullptr, [&](int i) {
        std::memcpy(ubs + size_t(i) * 256, b.vs_consts, vub_bytes);
        sceGxmSetVertexDefaultUniformBuffer(ctx, ubs + size_t(i) * 256);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: SetVertexProgram + SetFragmentProgram (same) + Draw", nullptr, [&](int) {
        const void *vp = nullptr, *fp = nullptr;
        gfx::gxm::bound_programs_for_tests(vp, fp);
        sceGxmSetVertexProgram(ctx, static_cast<const SceGxmVertexProgram*>(vp));
        sceGxmSetFragmentProgram(ctx, static_cast<const SceGxmFragmentProgram*>(fp));
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: Set{Cull,DepthFunc,DepthWrite,Bias,Polygon} + Draw", nullptr, [&](int) {
        sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetFrontDepthBias(ctx, 0, 0);
        sceGxmSetFrontPolygonMode(ctx, SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });
    b.measure("raw: sprite (Reserve+copy, Texture, Stream, Draw)", nullptr, [&](int i) {
        void* ub = nullptr;
        sceGxmReserveVertexDefaultUniformBuffer(ctx, &ub);
        std::memcpy(ub, b.vs_consts, vub_bytes);
        sceGxmSetFragmentTexture(ctx, 0, i & 1 ? tex1 : tex0);
        sceGxmSetVertexStream(ctx, 0, verts + (i & 1) * 6);
        sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
    });

    // Precomputed states: everything a draw needs prebuilt in memory, three calls a draw.
    const void *vp_raw = nullptr, *fp_raw = nullptr;
    b.begin();
    gfx::gxm::bound_programs_for_tests(vp_raw, fp_raw);
    gfx::gxm::forget_state_for_tests();
    gfx::gxm::finish_for_tests();
    const auto* vp = static_cast<const SceGxmVertexProgram*>(vp_raw);
    const auto* fp = static_cast<const SceGxmFragmentProgram*>(fp_raw);
    if (vp && fp) {
        const unsigned vs_size = sceGxmGetPrecomputedVertexStateSize(vp);
        const unsigned fs_size = sceGxmGetPrecomputedFragmentStateSize(fp);
        const unsigned draw_size = sceGxmGetPrecomputedDrawSize(vp);
        RLOG("bench", "precomputed sizes: vertex state %u, fragment state %u, draw %u bytes", vs_size, fs_size,
             draw_size);
        auto align = [](size_t v) { return (v + 15) & ~size_t(15); };
        uint8_t* at = mem.p + 4096 + size_t(kDraws) * 256;
        std::vector<SceGxmPrecomputedVertexState> vstates(kDraws);
        std::vector<SceGxmPrecomputedFragmentState> fstates(2);
        std::vector<SceGxmPrecomputedDraw> draws(2);
        bool ok = true;
        for (int i = 0; i < kDraws && ok; i++) {
            ok = sceGxmPrecomputedVertexStateInit(&vstates[size_t(i)], vp, at) >= 0;
            at += align(vs_size);
            sceGxmPrecomputedVertexStateSetDefaultUniformBuffer(&vstates[size_t(i)], ubs + size_t(i) * 256);
        }
        for (int i = 0; i < 2 && ok; i++) {
            ok = sceGxmPrecomputedFragmentStateInit(&fstates[size_t(i)], fp, at) >= 0;
            at += align(fs_size);
            sceGxmPrecomputedFragmentStateSetTexture(&fstates[size_t(i)], 0, i ? tex1 : tex0);
            ok = ok && sceGxmPrecomputedDrawInit(&draws[size_t(i)], vp, at) >= 0;
            at += align(draw_size);
            const void* stream = verts + i * 6;
            sceGxmPrecomputedDrawSetAllVertexStreams(&draws[size_t(i)], &stream);
            sceGxmPrecomputedDrawSetParams(&draws[size_t(i)], SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                                           indices, 6);
        }
        if (!ok || at > mem.p + mem.size) {
            RERROR("bench", "precomputed state setup failed");
        } else {
            auto end_precomputed = [&]() {
                sceGxmSetPrecomputedVertexState(ctx, nullptr);
                sceGxmSetPrecomputedFragmentState(ctx, nullptr);
            };
            b.measure("precomputed: vertex + fragment state + draw (prebuilt)", nullptr,
                      [&](int i) {
                          sceGxmSetPrecomputedVertexState(ctx, &vstates[size_t(i)]);
                          sceGxmSetPrecomputedFragmentState(ctx, &fstates[size_t(i & 1)]);
                          sceGxmDrawPrecomputed(ctx, &draws[size_t(i & 1)]);
                      },
                      end_precomputed);
            b.measure("precomputed: as above, uniforms copied + texture set per draw", nullptr,
                      [&](int i) {
                          std::memcpy(ubs + size_t(i) * 256, b.vs_consts, vub_bytes);
                          sceGxmPrecomputedFragmentStateSetTexture(&fstates[size_t(i & 1)], 0, i & 1 ? tex1 : tex0);
                          sceGxmSetPrecomputedVertexState(ctx, &vstates[size_t(i)]);
                          sceGxmSetPrecomputedFragmentState(ctx, &fstates[size_t(i & 1)]);
                          sceGxmDrawPrecomputed(ctx, &draws[size_t(i & 1)]);
                      },
                      end_precomputed);
            b.measure("precomputed: draw only (states set once)",
                      [&]() {
                          sceGxmSetPrecomputedVertexState(ctx, &vstates[0]);
                          sceGxmSetPrecomputedFragmentState(ctx, &fstates[0]);
                      },
                      [&](int i) { sceGxmDrawPrecomputed(ctx, &draws[size_t(i & 1)]); }, end_precomputed);
        }
    }

    // --- mixed: what a game's single draws look like (every draw changes the vertex layout, the blend, the texture and
    // the transform), optionally with 32 KiB of other data read between draws (the renderer's work evicting L1) -----
    {
        gfx::VertexAttrib layouts[4][3];
        int layout_count[4] = {3, 2, 2, 1};
        for (int l = 0; l < 4; l++)
            for (int k = 0; k < 3; k++) layouts[l][k] = b.attribs[k];
        layouts[1][1] = b.attribs[2];  // position, uv (colour from the defaults stream)
        // layouts[2]: position, colour (uv from the defaults stream); layouts[3]: position only
        uint8_t blends[4][2] = {{1, 10}, {5, 10}, {1, 1}, {5, 1}};
        auto mixed_call = [&](int i) {
            gfx::DrawCall c = b.call(b.ps.get(), b.quads[i & 1].get());
            const int l = i & 3;
            c.attribs = layouts[l];
            c.attrib_count = layout_count[l];
            const int bl = (i * 3 + 1) & 3;
            c.state.blend.src = c.state.blend.src_alpha = blends[bl][0];
            c.state.blend.dst = c.state.blend.dst_alpha = blends[bl][1];
            return c;
        };
        std::vector<uint8_t> junk(32 * 1024, 1);
        volatile uint32_t sink = 0;
        auto thrash = [&]() {
            uint32_t s = 0;
            for (size_t k = 0; k < junk.size(); k += 32) s += junk[k];
            sink = sink + s;
        };
        // The patched programs the mixed draws use, in draw order (i & 3 layout, (3i + 1) & 3 blend).
        const void* mvp[4] = {};
        const void* mfp[4] = {};
        b.begin();
        for (int i = 0; i < 4; i++) {
            gfx::DrawCall c = mixed_call(i);
            dev->draw(c);
            gfx::gxm::bound_programs_for_tests(mvp[i], mfp[i]);
        }
        gfx::gxm::forget_state_for_tests();
        gfx::gxm::finish_for_tests();

        for (int cold = 0; cold < 2; cold++) {
            const char* sfx = cold ? ", L1 thrashed" : "";
            char name[100];
            if (cold) b.measure("mixed: 32 KiB read only (subtract from the thrashed cases)", nullptr, [&](int) { thrash(); });
            std::snprintf(name, sizeof name, "mixed: device%s", sfx);
            b.measure(name, nullptr, [&](int i) {
                if (cold) thrash();
                b.vs_consts[12] = float(i & 1) * 1e-3f;
                dev->set_constants_versioned(Stage::Vertex, 0, b.vs_consts, sizeof b.vs_consts, ++b.version);
                dev->set_texture(Stage::Fragment, 0, b.tex[i & 1].get());
                gfx::DrawCall c = mixed_call(i);
                dev->draw(c);
            });
            std::snprintf(name, sizeof name, "mixed: raw immediate%s", sfx);
            b.measure(name, nullptr, [&](int i) {
                if (cold) thrash();
                sceGxmSetVertexProgram(ctx, static_cast<const SceGxmVertexProgram*>(mvp[i & 3]));
                sceGxmSetFragmentProgram(ctx, static_cast<const SceGxmFragmentProgram*>(mfp[i & 3]));
                void* ub = nullptr;
                sceGxmReserveVertexDefaultUniformBuffer(ctx, &ub);
                std::memcpy(ub, b.vs_consts, vub_bytes);
                sceGxmSetFragmentTexture(ctx, 0, i & 1 ? tex1 : tex0);
                sceGxmSetVertexStream(ctx, 0, verts + (i & 1) * 6);
                sceGxmSetVertexStream(ctx, 1, ubs);  // the defaults stream for the layouts that have one
                sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
            });
            // Precomputed, built per draw in a GPU-visible ring: what a device would do.
            Mapped ring;
            if (!ring.make(1 << 20)) break;
            std::vector<SceGxmPrecomputedVertexState> vst(kDraws);
            std::vector<SceGxmPrecomputedFragmentState> fst(kDraws);
            std::vector<SceGxmPrecomputedDraw> dst(kDraws);
            size_t head = 0;
            auto take = [&](size_t n) {
                n = (n + 15) & ~size_t(15);
                if (head + n > ring.size) head = 0;
                uint8_t* p = ring.p + head;
                head += n;
                return p;
            };
            unsigned vsz[4], fsz[4], dsz[4];
            for (int k = 0; k < 4; k++) {
                vsz[k] = sceGxmGetPrecomputedVertexStateSize(static_cast<const SceGxmVertexProgram*>(mvp[k]));
                fsz[k] = sceGxmGetPrecomputedFragmentStateSize(static_cast<const SceGxmFragmentProgram*>(mfp[k]));
                dsz[k] = sceGxmGetPrecomputedDrawSize(static_cast<const SceGxmVertexProgram*>(mvp[k]));
            }
            std::snprintf(name, sizeof name, "mixed: precomputed, built per draw%s", sfx);
            b.measure(name, [&]() { head = 0; },
                      [&](int i) {
                          if (cold) thrash();
                          const int k = i & 3;
                          const auto* vp = static_cast<const SceGxmVertexProgram*>(mvp[k]);
                          const auto* fp = static_cast<const SceGxmFragmentProgram*>(mfp[k]);
                          uint8_t* ub = take(vub_bytes);
                          std::memcpy(ub, b.vs_consts, vub_bytes);
                          SceGxmPrecomputedVertexState& vs = vst[size_t(i)];
                          sceGxmPrecomputedVertexStateInit(&vs, vp, take(vsz[k]));
                          sceGxmPrecomputedVertexStateSetDefaultUniformBuffer(&vs, ub);
                          SceGxmPrecomputedFragmentState& fs = fst[size_t(i)];
                          sceGxmPrecomputedFragmentStateInit(&fs, fp, take(fsz[k]));
                          sceGxmPrecomputedFragmentStateSetTexture(&fs, 0, i & 1 ? tex1 : tex0);
                          SceGxmPrecomputedDraw& d = dst[size_t(i)];
                          sceGxmPrecomputedDrawInit(&d, vp, take(dsz[k]));
                          const void* streams[2] = {verts + (i & 1) * 6, ubs};
                          sceGxmPrecomputedDrawSetAllVertexStreams(&d, streams);
                          sceGxmPrecomputedDrawSetParams(&d, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                                                         indices, 6);
                          sceGxmSetPrecomputedVertexState(ctx, &vs);
                          sceGxmSetPrecomputedFragmentState(ctx, &fs);
                          sceGxmDrawPrecomputed(ctx, &d);
                      },
                      [&]() {
                          sceGxmSetPrecomputedVertexState(ctx, nullptr);
                          sceGxmSetPrecomputedFragmentState(ctx, nullptr);
                      });
            // Recorded first (the CPU work a draw needs, into cached memory), submitted together at the end: what
            // deferring the sceGxm calls to the scene's end would cost. (A device that did that, measured in a game,
            // gained nothing: docs/vita-engine.md.)
            struct Rec {
                const SceGxmVertexProgram* vp;
                const SceGxmFragmentProgram* fp;
                const SceGxmTexture* tex;
                const void* stream;
                float consts[36];
            };
            std::vector<Rec> recs(kDraws);
            std::snprintf(name, sizeof name, "mixed: raw, recorded then replayed%s", sfx);
            b.measure(name, nullptr,
                      [&](int i) {
                          if (cold) thrash();
                          Rec& r = recs[size_t(i)];
                          r.vp = static_cast<const SceGxmVertexProgram*>(mvp[i & 3]);
                          r.fp = static_cast<const SceGxmFragmentProgram*>(mfp[i & 3]);
                          r.tex = i & 1 ? tex1 : tex0;
                          r.stream = verts + (i & 1) * 6;
                          std::memcpy(r.consts, b.vs_consts, vub_bytes);
                          if (i + 1 < kDraws) return;
                          for (const Rec& q : recs) {
                              sceGxmSetVertexProgram(ctx, q.vp);
                              sceGxmSetFragmentProgram(ctx, q.fp);
                              void* ub = nullptr;
                              sceGxmReserveVertexDefaultUniformBuffer(ctx, &ub);
                              std::memcpy(ub, q.consts, vub_bytes);
                              sceGxmSetFragmentTexture(ctx, 0, q.tex);
                              sceGxmSetVertexStream(ctx, 0, q.stream);
                              sceGxmSetVertexStream(ctx, 1, ubs);
                              sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, 6);
                          }
                      });
            gfx::gxm::finish_for_tests();
        }
    }

    // --- game-like: what a fight's single sprite draws look like to the device. Eight program pairs (each its own
    // device program, so its own patched programs and per-program data), eight textures and eight vertex buffers, a
    // draw using the next of each; the vertex uniforms from three slots (as Unity's cbuffers give them), the
    // object's transform changing every draw, and a half-precision fragment tint per material. Through the device
    // only, warm and with 32 KiB read between draws. ---
    {
        constexpr int kSets = 8;
        gfx::ProgramLayout vl, fl;
        vl.constants.push_back({"unity_ObjectToWorld", 0, 0, 64});
        vl.constants.push_back({"unity_MatrixVP", 1, 0, 64});
        vl.constants.push_back({"_Color", 2, 16, 16});
        vl.constants.push_back({"_Flip", 2, 32, 8});
        vl.constants.push_back({"_RendererColor", 2, 48, 16});
        fl.textures.push_back({"_MainTex", 0, -1});
        fl.constants.push_back({"_Tint", 0, 0, 16});
        gfx::gxm::CompileResult gv, gf;
        std::vector<std::unique_ptr<gfx::Program>> gvs, gps;
        std::vector<std::unique_ptr<gfx::Buffer>> gvb;
        std::vector<std::unique_ptr<gfx::Texture>> gtex;
        if (gfx::gxm::compile_for_tests(Stage::Vertex, kVertexGame, {}, 0, 0, gv) &&
            gfx::gxm::compile_for_tests(Stage::Fragment, kFragmentTint, {}, 0, 0, gf)) {
            for (int k = 0; k < kSets; k++) {
                gvs.push_back(dev->create_program(Stage::Vertex, gv.gxp.data(), gv.gxp.size(), &vl));
                gps.push_back(dev->create_program(Stage::Fragment, gf.gxp.data(), gf.gxp.size(), &fl));
                gvb.push_back(quad(dev, -0.5f + 0.1f * k, -0.5f));
                gtex.push_back(solid(dev, uint8_t(30 * k), 128, uint8_t(255 - 30 * k)));
            }
        } else {
            RERROR("bench", "game-like programs: %s %s", gv.log.c_str(), gf.log.c_str());
        }
        bool ok = gvs.size() == size_t(kSets);
        for (int k = 0; ok && k < kSets; k++) ok = gvs[size_t(k)] && gps[size_t(k)] && gvb[size_t(k)] && gtex[size_t(k)];
        if (ok) {
            float camera[16] = {}, material[16] = {};
            for (int k = 0; k < 4; k++) camera[k * 4 + k] = 1.0f;
            for (int k = 0; k < 4; k++) material[4 + k] = material[12 + k] = 1.0f;  // _Color, _RendererColor white
            material[8] = material[9] = 1.0f;                                         // _Flip
            float tints[kSets][4];
            uint64_t tint_versions[kSets] = {};
            for (int k = 0; k < kSets; k++) {
                tints[k][0] = 1.0f;
                tints[k][1] = tints[k][2] = 1.0f - 0.05f * k;
                tints[k][3] = 1.0f;
                tint_versions[k] = ++b.version;
            }
            const uint64_t camera_version = ++b.version, material_version = ++b.version;
            std::vector<uint8_t> junk(32 * 1024, 1);
            volatile uint32_t sink = 0;
            for (int cold = 0; cold < 2; cold++) {
                char name[100];
                std::snprintf(name, sizeof name, "game-like: device, 8 program pairs and textures%s",
                              cold ? ", L1 thrashed" : "");
                b.measure(name, nullptr, [&](int i) {
                    if (cold) {
                        uint32_t s = 0;
                        for (size_t k = 0; k < junk.size(); k += 32) s += junk[k];
                        sink = sink + s;
                    }
                    const int k = i % kSets;
                    b.vs_consts[12] = float(i & 7) * 1e-3f;
                    dev->set_constants_versioned(Stage::Vertex, 0, b.vs_consts, 64, ++b.version);
                    dev->set_constants_versioned(Stage::Vertex, 1, camera, sizeof camera, camera_version);
                    dev->set_constants_versioned(Stage::Vertex, 2, material, sizeof material, material_version);
                    dev->set_constants_versioned(Stage::Fragment, 0, tints[k], 16, tint_versions[k]);
                    dev->set_texture(Stage::Fragment, 0, gtex[size_t(k)].get());
                    gfx::DrawCall c = b.call(gps[size_t(k)].get(), gvb[size_t(k)].get());
                    c.vs = gvs[size_t(k)].get();
                    dev->draw(c);
                });
            }
        }
    }

    // A scene's own cost with the GPU idle: its begin (with the clear that begins it) and its end (the target switch
    // that ends it, sceGxmEndScene) around one draw, on the small target and on a 960x544 one (medians of 41).
    {
        gfx::TextureDesc fd;
        fd.width = 960;
        fd.height = 544;
        fd.format = gfx::Format::RGBA8;
        fd.render_target = true;
        auto full = dev->create_texture(fd);
        for (gfx::Texture* t : {b.rt.get(), full.get()}) {
            if (!t) continue;
            std::vector<double> begin_us, end_us;
            for (int k = 0; k < 41; k++) {
                gfx::gxm::finish_for_tests();
                dev->set_render_target(t, nullptr);
                const double t0 = platform::now();
                const float black[4] = {0, 0, 0, 1};
                dev->clear(true, black, false, 0, false, 0);  // begins the scene (and draws its clear triangle)
                const double t1 = platform::now();
                gfx::DrawCall c = b.call(b.ps.get(), b.quads[0].get());
                dev->draw(c);
                gfx::gxm::finish_for_tests();
                begin_us.push_back((t1 - t0) * 1e6);
            }
            // The end on its own: a scene with one draw, ended by switching the target (no wait for the GPU).
            for (int k = 0; k < 41; k++) {
                gfx::gxm::finish_for_tests();
                dev->set_render_target(t, nullptr);
                const float black[4] = {0, 0, 0, 1};
                dev->clear(true, black, false, 0, false, 0);
                gfx::DrawCall c = b.call(b.ps.get(), b.quads[0].get());
                dev->draw(c);
                const double t0 = platform::now();
                dev->set_render_target(b.rt.get() == t ? full.get() : b.rt.get(), nullptr);  // ends the scene
                end_us.push_back((platform::now() - t0) * 1e6);
                gfx::gxm::finish_for_tests();
            }
            std::sort(begin_us.begin(), begin_us.end());
            std::sort(end_us.begin(), end_us.end());
            char line[200];
            std::snprintf(line, sizeof line,
                          "scene %dx%d, GPU idle: begin + clear %.1f us, end %.1f us (medians of 41)",
                          t == b.rt.get() ? 64 : 960, t == b.rt.get() ? 64 : 544, begin_us[20], end_us[20]);
            RLOG("bench", "%s", line);
            b.results.push_back(line);
        }
    }

    // CPU-only: what writing the uniforms costs (into cached stack memory and into uncached mapped memory).
    {
        alignas(16) uint8_t stack[256];
        b.measure("cpu: 144 B memcpy to the stack", nullptr, [&](int i) {
            b.vs_consts[0] = float(i);
            std::memcpy(stack, b.vs_consts, vub_bytes);
            __asm__ volatile("" ::"r"(stack) : "memory");
        });
        b.measure("cpu: 144 B memcpy to uncached LPDDR", nullptr, [&](int i) {
            b.vs_consts[0] = float(i);
            std::memcpy(ubs + size_t(i) * 256, b.vs_consts, vub_bytes);
        });
    }

    RLOG("bench", "submit bench done: %u cases", unsigned(b.results.size()));
    return true;
}

}  // namespace radical::vita_bench
