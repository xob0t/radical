// D3D11 pipeline state cache key exactness (RasterKey, blend_state_key, depth_state_key) and
// Program::blend_override / gfx::draw_blend parity on the D3D11 device.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>

#include "gfx/d3d11/state_keys.h"
#include "gfx/device.h"
#include "gfx/winding.h"
#include "render/instancing.h"
#include "test_runner.h"

#ifdef _WIN32
#include <windows.h>
#include <d3dcompiler.h>
#endif

using namespace radical;
using namespace radical::gfx;
using namespace radical::gfx::d3d11;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

float float_from_bits(uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint64_t legacy_lossy_raster_key(const PipelineState& st) {
    int32_t ofs_f = 0, ofs_u = 0;
    std::memcpy(&ofs_f, &st.offset_factor, 4);
    std::memcpy(&ofs_u, &st.offset_units, 4);
    return uint64_t(st.cull) | (uint64_t(st.front_ccw) << 2) | (uint64_t(st.depth_clip) << 3) |
           (uint64_t(st.scissor) << 4) | ((uint64_t(uint32_t(ofs_f)) * 31 + uint64_t(uint32_t(ofs_u))) << 5);
}

#ifdef _WIN32
bool close_to(uint8_t a, int b) { return std::abs(int(a) - b) <= 1; }

bool pixel_is(Device* dev, Texture* t, int x, int y, int r, int g, int b) {
    std::vector<uint8_t> px;
    if (!dev->read_pixels(t, x, y, 1, 1, px) || px.size() < 4) return false;
    return close_to(px[0], r) && close_to(px[1], g) && close_to(px[2], b);
}

std::unique_ptr<Program> compile_test_shader(Device* dev, pD3DCompile d3d_compile, Stage stage, const char* name,
                                             const char* source, const char* profile_override = nullptr,
                                             std::string* out_chunk_tag = nullptr) {
    ID3DBlob *code = nullptr, *errors = nullptr;
    const char* profile = profile_override ? profile_override : (stage == Stage::Vertex ? "vs_4_0" : "ps_4_0");
    const HRESULT hr =
        d3d_compile(source, std::strlen(source), name, nullptr, nullptr, "main", profile, 0, 0, &code, &errors);
    if (FAILED(hr) || !code) {
        const char* msg = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "(no diagnostics)";
        std::fprintf(stderr, "D3DCompile failed for %s (%s): hr=0x%08x: %s\n", name, profile,
                     static_cast<unsigned>(hr), msg);
        if (errors) errors->Release();
        if (code) code->Release();
        check(false, "D3DCompile succeeded for test shader");
        return nullptr;
    }
    if (errors) errors->Release();
    if (out_chunk_tag) {
        out_chunk_tag->clear();
        const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
        const size_t sz = code->GetBufferSize();
        if (sz >= 32 && std::memcmp(bytes, "DXBC", 4) == 0) {
            uint32_t chunks = 0;
            std::memcpy(&chunks, bytes + 28, 4);
            for (uint32_t i = 0; i < chunks && 32 + i * 4 + 4 <= sz; ++i) {
                uint32_t off = 0;
                std::memcpy(&off, bytes + 32 + i * 4, 4);
                if (off + 4 <= sz &&
                    (std::memcmp(bytes + off, "OSGN", 4) == 0 || std::memcmp(bytes + off, "OSG5", 4) == 0 ||
                     std::memcmp(bytes + off, "OSG1", 4) == 0)) {
                    out_chunk_tag->assign(reinterpret_cast<const char*>(bytes + off), 4);
                    break;
                }
            }
        }
    }
    auto prog = dev->create_program(stage, code->GetBufferPointer(), code->GetBufferSize());
    code->Release();
    if (!prog) {
        std::fprintf(stderr, "Device::create_program failed for %s (%s)\n", name, profile);
        check(false, "Device::create_program succeeded for test shader");
        return nullptr;
    }
    return prog;
}
#endif

void test_raster_key_exactness() {
    // 1. Pair with colliding legacy lossy hash: 31 * 0x06640210 + 0x00000010 == 0xc61c4000 (-10000.0f).
    PipelineState a;
    a.cull = 0;
    a.offset_factor = float_from_bits(0x06640210u);
    a.offset_units = float_from_bits(0x00000010u);

    PipelineState b;
    b.cull = 0;
    b.offset_factor = 0.0f;
    b.offset_units = -10000.0f;

    check(legacy_lossy_raster_key(a) == legacy_lossy_raster_key(b),
          "legacy raster key collides on distinct depth-bias states");
    const RasterKey ka = RasterKey::from(a);
    const RasterKey kb = RasterKey::from(b);
    check(!(ka == kb), "RasterKey distinguishes colliding depth-bias states");
    check(ka.depth_bias == 0 && kb.depth_bias == -10000, "RasterKey records exact int32 depth_bias");

    // 2. Pair with colliding legacy hash via 64-bit shift overflow (top 5 bits shifted off in legacy key).
    PipelineState hi1;
    hi1.offset_factor = float_from_bits(0x40000000u);  // 2.0f
    hi1.offset_units = 1.0f;                           // 0x3f800000u
    PipelineState hi2 = hi1;
    // Adding 2^59 / 31? Instead, vary offset_factor by 1 and offset_units by -31 (exact same 31*f + u).
    hi2.offset_factor = float_from_bits(0x40000001u);
    hi2.offset_units = float_from_bits(0x3f800000u - 31u);  // < 1.0f -> INT is 0, whereas hi1 is 1
    check(legacy_lossy_raster_key(hi1) == legacy_lossy_raster_key(hi2),
          "legacy raster key collides on nearby float bias pair");
    check(!(RasterKey::from(hi1) == RasterKey::from(hi2)),
          "RasterKey distinguishes nearby float bias pair");

    // 3. Pair with colliding legacy key via out-of-range cull bit bleeding into front_ccw.
    PipelineState c_back;
    c_back.cull = 4;  // maps to D3D11_CULL_BACK (2)
    c_back.front_ccw = false;
    PipelineState c_none;
    c_none.cull = 0;  // maps to D3D11_CULL_NONE (0)
    c_none.front_ccw = true;
    check(legacy_lossy_raster_key(c_back) == legacy_lossy_raster_key(c_none),
          "legacy raster key collides when cull bit bleeds into front_ccw");
    check(!(RasterKey::from(c_back) == RasterKey::from(c_none)),
          "RasterKey separates cull from front_ccw");
    PipelineState c_back2 = c_back;
    c_back2.cull = 2;
    check(RasterKey::from(c_back) == RasterKey::from(c_back2),
          "RasterKey canonicalizes cull >= 2 to D3D11_CULL_BACK (2)");

    // 4. -0.0f vs +0.0f normalization and fractional depth bias canonicalization.
    PipelineState pos_zero;
    pos_zero.offset_factor = +0.0f;
    pos_zero.offset_units = +0.0f;
    PipelineState neg_zero;
    neg_zero.offset_factor = -0.0f;
    neg_zero.offset_units = -0.0f;
    check(RasterKey::from(pos_zero) == RasterKey::from(neg_zero),
          "RasterKey normalizes -0.0f to +0.0f for offset_factor and offset_units");
    check(RasterKeyHash{}(RasterKey::from(pos_zero)) == RasterKeyHash{}(RasterKey::from(neg_zero)),
          "RasterKeyHash matches for -0.0f and +0.0f");

    PipelineState trunc_a, trunc_b;
    trunc_a.offset_units = 3.0f;
    trunc_b.offset_units = 3.9f;
    check(RasterKey::from(trunc_a) == RasterKey::from(trunc_b),
          "RasterKey canonicalizes fractional offset_units that truncate to the same DepthBias");

    // 5. All boolean/enum combinations stay distinct in an unordered_map.
    std::unordered_map<RasterKey, int, RasterKeyHash> map;
    int id = 0;
    for (uint8_t cull = 0; cull <= 2; ++cull)
        for (int ccw = 0; ccw <= 1; ++ccw)
            for (int clip = 0; clip <= 1; ++clip)
                for (int sc = 0; sc <= 1; ++sc) {
                    PipelineState st;
                    st.cull = cull;
                    st.front_ccw = ccw != 0;
                    st.depth_clip = clip != 0;
                    st.scissor = sc != 0;
                    map[RasterKey::from(st)] = ++id;
                }
    check(int(map.size()) == 24 && id == 24, "all 24 cull/ccw/depth_clip/scissor combinations are distinct");

    // 6. Non-finite and extreme bias values stay well-defined and reflexive.
    PipelineState nonfin;
    nonfin.offset_factor = std::numeric_limits<float>::quiet_NaN();
    nonfin.offset_units = std::numeric_limits<float>::quiet_NaN();
    const RasterKey knan = RasterKey::from(nonfin);
    check(knan == knan && knan.depth_bias == 0 && knan.slope_bias() == 0.0f,
          "RasterKey sanitizes NaN biases to 0 and preserves reflexivity");

    PipelineState huge;
    huge.offset_units = 1e30f;
    check(RasterKey::from(huge).depth_bias == std::numeric_limits<int32_t>::max(),
          "RasterKey clamps +large offset_units to INT32_MAX without UB");
    huge.offset_units = -1e30f;
    check(RasterKey::from(huge).depth_bias == std::numeric_limits<int32_t>::min(),
          "RasterKey clamps -large offset_units to INT32_MIN without UB");
}

void test_blend_and_depth_keys() {
    // Blend key: each of the 7 uint8_t fields occupies its own disjoint lane.
    BlendState base;
    const uint64_t base_key = blend_state_key(base);
    auto mutate_blend = [&](auto fn, const char* name) {
        BlendState m = base;
        fn(m);
        check(blend_state_key(m) != base_key, name);
    };
    mutate_blend([](BlendState& b) { b.src = 5; }, "blend_state_key distinguishes src");
    mutate_blend([](BlendState& b) { b.dst = 10; }, "blend_state_key distinguishes dst");
    mutate_blend([](BlendState& b) { b.src_alpha = 5; }, "blend_state_key distinguishes src_alpha");
    mutate_blend([](BlendState& b) { b.dst_alpha = 10; }, "blend_state_key distinguishes dst_alpha");
    mutate_blend([](BlendState& b) { b.op = 1; }, "blend_state_key distinguishes op");
    mutate_blend([](BlendState& b) { b.op_alpha = 2; }, "blend_state_key distinguishes op_alpha");
    mutate_blend([](BlendState& b) { b.write_mask = 10; }, "blend_state_key distinguishes write_mask");

    // Depth-stencil key: disabled stencil ignores masks/faces; enabled stencil distinguishes all fields.
    PipelineState ds0;
    ds0.stencil.enabled = false;
    ds0.stencil.read_mask = 0xAA;
    PipelineState ds1;
    ds1.stencil.enabled = false;
    ds1.stencil.read_mask = 0x55;
    check(depth_state_key(ds0) == depth_state_key(ds1),
          "depth_state_key ignores stencil fields when stencil is disabled");

    // Out-of-range stencil compare/op must not alias valid values via bitmasking.
    PipelineState ds_never;
    ds_never.stencil.enabled = true;
    ds_never.stencil.front.comp = 1;  // NEVER
    PipelineState ds_oob_comp = ds_never;
    ds_oob_comp.stencil.front.comp = 17;  // compare_func(17) -> ALWAYS, old (17 & 15) == 1 aliased NEVER
    PipelineState ds_always = ds_never;
    ds_always.stencil.front.comp = 8;  // ALWAYS
    check(depth_state_key(ds_oob_comp) != depth_state_key(ds_never),
          "depth_state_key does not alias out-of-range stencil comp (17) to NEVER (1)");
    check(depth_state_key(ds_oob_comp) == depth_state_key(ds_always),
          "depth_state_key canonicalizes out-of-range stencil comp (17) to ALWAYS (8)");

    PipelineState ds_zero;
    ds_zero.stencil.enabled = true;
    ds_zero.stencil.back.pass = 1;  // ZERO
    PipelineState ds_oob_op = ds_zero;
    ds_oob_op.stencil.back.pass = 9;  // stencil_op(9) -> KEEP, old (9 & 7) == 1 aliased ZERO
    PipelineState ds_keep = ds_zero;
    ds_keep.stencil.back.pass = 0;  // KEEP
    check(depth_state_key(ds_oob_op) != depth_state_key(ds_zero),
          "depth_state_key does not alias out-of-range stencil op (9) to ZERO (1)");
    check(depth_state_key(ds_oob_op) == depth_state_key(ds_keep),
          "depth_state_key canonicalizes out-of-range stencil op (9) to KEEP (0)");

    // draw_blend helper parity check.
    struct DummyProgram : Program {};
    DummyProgram ps;
    BlendState draw_st;
    draw_st.src = 1;
    draw_st.dst = 0;
    draw_st.write_mask = 10;  // R | B

    BlendState r0 = draw_blend(nullptr, draw_st);
    check(r0.src == 1 && r0.dst == 0 && r0.write_mask == 10, "draw_blend(nullptr) returns draw state");

    ps.blend_override = false;
    ps.blend.src = 5;
    ps.blend.dst = 10;
    ps.blend.write_mask = 15;
    BlendState r1 = draw_blend(&ps, draw_st);
    check(r1.src == 1 && r1.dst == 0 && r1.write_mask == 10, "draw_blend ignores ps->blend when blend_override=false");

    ps.blend_override = true;
    BlendState r2 = draw_blend(&ps, draw_st);
    check(r2.src == 5 && r2.dst == 10 && r2.write_mask == 10,
          "draw_blend uses ps->blend factors/ops while preserving draw write_mask");
}

void test_d3d11_gpu_behavior() {
#ifndef _WIN32
    std::printf("SKIP HLSL compiler unavailable on non-Windows host\n");
    return;
#else
    Device* dev = device();
    if (!dev) {
        std::printf("SKIP no device for D3D11 GPU tests\n");
        return;
    }

    static HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto d3d_compile =
        dc ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(dc, "D3DCompile"))) : nullptr;
    if (!d3d_compile) {
        std::printf("SKIP d3dcompiler_47.dll / D3DCompile unavailable\n");
        return;
    }

    // Full-screen triangle with CW winding in NDC: (-1,-1), (-1,3), (3,-1) at z = 0.5.
    const char* vs_cw_src =
        "float4 main(uint id : SV_VertexID) : SV_Position {"
        "  float2 p = id == 0 ? float2(-1, -1) : (id == 1 ? float2(-1, 3) : float2(3, -1));"
        "  return float4(p, 0.5, 1);"
        "}";
    // Full-screen triangle with CCW winding in NDC: (-1,-1), (3,-1), (-1,3) at z = 0.5.
    const char* vs_ccw_src =
        "float4 main(uint id : SV_VertexID) : SV_Position {"
        "  float2 p = id == 0 ? float2(-1, -1) : (id == 1 ? float2(3, -1) : float2(-1, 3));"
        "  return float4(p, 0.5, 1);"
        "}";
    const char* ps_green_src = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";
    const char* ps_blend_src = "float4 main() : SV_Target { return float4(0.5, 0.25, 1.0, 1.0); }";

    auto vs_cw = compile_test_shader(dev, d3d_compile, Stage::Vertex, "vs_cw", vs_cw_src);
    auto vs_ccw = compile_test_shader(dev, d3d_compile, Stage::Vertex, "vs_ccw", vs_ccw_src);
    auto ps_green = compile_test_shader(dev, d3d_compile, Stage::Fragment, "ps_green", ps_green_src);
    auto ps_blend = compile_test_shader(dev, d3d_compile, Stage::Fragment, "ps_blend", ps_blend_src);
    if (!vs_cw || !vs_ccw || !ps_green || !ps_blend) return;

    TextureDesc color_desc;
    color_desc.width = 64;
    color_desc.height = 64;
    color_desc.format = Format::RGBA8;
    color_desc.render_target = true;
    auto color = dev->create_texture(color_desc);

    TextureDesc depth_desc = color_desc;
    depth_desc.format = Format::D24S8;
    auto depth = dev->create_texture(depth_desc);
    check(color && depth, "created RGBA8 + D24S8 render targets");
    if (!color || !depth) return;

    dev->set_render_target(color.get(), depth.get());
    dev->set_viewport(Viewport{0, 0, 64, 64});
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};

    // Identical shader and attributes, switching slot 1 from per-vertex (stride zero)
    // to per-instance and back. Covers both layout caches and nonzero base vertex.
    {
        auto vs = compile_test_shader(dev, d3d_compile, Stage::Vertex, "vs_instance",
            "struct O { float4 p:SV_Position; float4 color:COLOR0; };"
            "O main(float3 p:POSITION, float4 a:TEXCOORD4, float4 b:TEXCOORD5,"
            "       float4 c:TEXCOORD6, float4 tint:TEXCOORD7) {"
            "  O o; float4 v=float4(p,1); o.p=float4(dot(a,v),dot(b,v),dot(c,v),1);"
            "  o.color=tint; return o; }");
        auto ps = compile_test_shader(dev, d3d_compile, Stage::Fragment, "ps_instance",
            "float4 main(float4 p:SV_Position, float4 color:COLOR0):SV_Target { return color; }");
        using namespace radical::render::detail;
        const float vertices[] = {0,0,0, -0.4f,-0.6f,0, 0.4f,-0.6f,0.1f, 0,0.6f,0.3f};
        const uint32_t indices[] = {0,1,2};
        const ParticleInstance transforms[] = {
            {{{1,0,0,-0.5f}, {0,1,0,0}, {0,0,1,0.2f}}, 0xff00ff00u},
            {{{1,0,0, 0.5f}, {0,1,0,0}, {0,0,1,0.2f}}, 0xffff0000u}};
        auto vb = dev->create_buffer(BufferKind::Vertex, sizeof vertices, vertices, BufferUsage::Static);
        auto ib = dev->create_buffer(BufferKind::Index, sizeof indices, indices, BufferUsage::Static);
        auto rows = dev->create_buffer(BufferKind::Vertex, sizeof transforms, transforms, BufferUsage::Static);
        check(dev->supports_instancing() && vs && ps && vb && ib && rows, "D3D11 instance resources");
        if (vs && ps && vb && ib && rows) {
            check(instance_inputs(*vs) == (kInstanceRows | kInstanceColor), "DXBC reflects four instance inputs");
            DrawCall c;
            c.vs = vs.get();
            c.ps = ps.get();
            c.state.cull = 0;
            c.state.ztest = 8;
            c.state.zwrite = false;
            VertexAttrib pos{Semantic::Position, 0, AttribFormat::Float32, 3, 0, 0}, attrs[16];
            c.attribs = &pos;
            c.attrib_count = c.stream_count = 1;
            c.streams[0] = {vb.get(), 12, 0};
            c.index_buffer = ib.get();
            c.index32 = true;
            c.index_count = 3;
            c.base_vertex = 1;
            bind_instances(c, attrs, rows.get(), 0, 2, true);
            std::vector<uint8_t> reference, pixels;
            for (int pass = 0; pass < 3; ++pass) {
                dev->clear(true, red, false, 0, false, 0);
                if (pass == 1) {
                    c.instance_count = 2;
                    c.streams[1] = {rows.get(), 52, 0, true};
                    dev->draw(c);
                } else {
                    c.instance_count = 1;
                    for (uint32_t i = 0; i < 2; ++i) {
                        c.streams[1] = {rows.get(), 0, i * 52};
                        dev->draw(c);
                    }
                }
                check(dev->read_pixels(color.get(), 0, 0, 64, 64, pixels) && pixels.size() == 64 * 64 * 4,
                      "GPU: full RGBA8 readback");
                check(pixel_is(dev, color.get(), 16, 32, 0, 255, 0), "GPU: green left instance");
                check(pixel_is(dev, color.get(), 48, 32, 0, 0, 255), "GPU: blue right instance");
                if (pass == 0) reference = pixels;
                else check(pixels == reference, "GPU: indexed instancing matches separate draws byte for byte");
            }

            const InstanceRows rigid[] = {transforms[0].rows, transforms[1].rows};
            const ParticleInstance faded[] = {{rigid[0], 0}, {rigid[1], 0}};
            auto rigid_vb = dev->create_buffer(BufferKind::Vertex, sizeof rigid, rigid, BufferUsage::Static);
            auto faded_vb = dev->create_buffer(BufferKind::Vertex, sizeof faded, faded, BufferUsage::Static);
            auto ordinary = compile_test_shader(dev, d3d_compile, Stage::Vertex, "vs_uv7",
                "struct O { float4 p:SV_Position; float4 color:COLOR0; };"
                "O main(float3 p:POSITION, float4 uv:TEXCOORD7) {"
                "  O o; o.p=float4(p,1); o.color=uv; return o; }");
            check(rigid_vb && faded_vb && ordinary, "instance default resources");
            auto check_rgba = [&](int x, uint8_t value, const char* label) {
                std::vector<uint8_t> rgba;
                dev->clear(true, red, false, 0, false, 0);
                dev->draw(c);
                check(dev->read_pixels(color.get(), x, 32, 1, 1, rgba) &&
                      rgba == std::vector<uint8_t>(4, value), label);
            };
            if (rigid_vb && faded_vb && ordinary) {
                for (bool particle : {false, true, false}) {
                    c.attrib_count = c.stream_count = 1;
                    bind_instances(c, attrs, particle ? faded_vb.get() : rigid_vb.get(), 0, 2, particle);
                    check_rgba(48, particle ? 0 : 255, particle ? "GPU: explicit transparent black tint"
                                                              : "GPU: missing instance tint is white");
                }
                c.vs = ordinary.get();
                c.attrib_count = c.stream_count = c.instance_count = 1;
                check_rgba(32, 0, "GPU: missing ordinary TEXCOORD7 is zero");
            }
        }
    }

    // GPU Test 1: Depth-bias states that collided under the legacy lossy raster key.
    {
        DrawCall c;
        c.vs = vs_cw.get();
        c.ps = ps_green.get();
        c.index_count = 3;
        c.state.ztest = 2;  // Less (against depth cleared to 0.5, triangle is at z = 0.5)
        c.state.zwrite = false;
        c.state.cull = 0;

        // First draw: bias 0 (with bits colliding against offset_units=-10000 in the legacy key).
        c.state.offset_factor = float_from_bits(0x06640210u);
        c.state.offset_units = float_from_bits(0x00000010u);
        dev->clear(true, red, true, 0.5f, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 32, 32, 255, 0, 0),
              "GPU: depth-bias 0 at z==0.5 fails Less test (background stays red)");

        // Second draw: negative depth bias -10000 pushes z < 0.5 so Less test passes.
        // Under the legacy lossy key, this collided with the first draw and stayed red.
        c.state.offset_factor = 0.0f;
        c.state.offset_units = -10000.0f;
        dev->clear(true, red, true, 0.5f, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 32, 32, 0, 255, 0),
              "GPU: depth-bias -10000 does not collide with prior raster state (draws green)");
    }

    // GPU Test 2: Cull vs front_ccw (collided in legacy key when cull=4 bled into front_ccw).
    {
        DrawCall c;
        c.vs = vs_ccw.get();
        c.ps = ps_green.get();
        c.index_count = 3;
        c.state.ztest = 8;  // Always
        c.state.zwrite = false;

        // First draw: cull = 4 (maps to D3D11_CULL_BACK), front_ccw = false -> CCW triangle is culled.
        c.state.cull = 4;
        c.state.front_ccw = false;
        dev->clear(true, red, false, 0, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 32, 32, 255, 0, 0),
              "GPU: cull=4 (Back) with front_ccw=false culls CCW triangle");

        // Second draw: cull = 0 (None), front_ccw = true -> legacy key was identical (4), must draw green.
        c.state.cull = 0;
        c.state.front_ccw = true;
        dev->clear(true, red, false, 0, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 32, 32, 0, 255, 0),
              "GPU: cull=0 with front_ccw=true does not collide with cull=4 (draws green)");

        // Third draw: GL.invertCulling flips effective_front_ccw so cull=4 with front_ccw=false draws CCW green.
        c.state.cull = 4;
        c.state.front_ccw = false;
        gfx::invert_culling = true;
        dev->clear(true, red, false, 0, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 32, 32, 0, 255, 0),
              "GPU: invert_culling=true flips cull=4 with front_ccw=false (draws CCW green)");

        gfx::invert_culling = false;
        dev->clear(true, red, false, 0, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 32, 32, 255, 0, 0),
              "GPU: invert_culling=false restores cull=4 with front_ccw=false (culls CCW triangle)");
    }

    // GPU Test 3: Scissor enable distinction.
    {
        DrawCall c;
        c.vs = vs_cw.get();
        c.ps = ps_green.get();
        c.index_count = 3;
        c.state.ztest = 8;
        c.state.zwrite = false;
        c.state.cull = 0;

        dev->set_scissor(Viewport{0, 0, 16, 16});
        c.state.scissor = true;
        dev->clear(true, red, false, 0, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 8, 8, 0, 255, 0) && pixel_is(dev, color.get(), 48, 48, 255, 0, 0),
              "GPU: scissor=true clips outside scissor rect");

        c.state.scissor = false;
        dev->clear(true, red, false, 0, false, 0);
        dev->draw(c);
        check(pixel_is(dev, color.get(), 8, 8, 0, 255, 0) && pixel_is(dev, color.get(), 48, 48, 0, 255, 0),
              "GPU: scissor=false draws across full target");
    }

    // GPU Test 4: -0.0f and +0.0f offset_factor reuse the same cached ID3D11RasterizerState*.
    {
        DrawCall c;
        c.vs = vs_cw.get();
        c.ps = ps_green.get();
        c.index_count = 3;
        c.state.ztest = 8;
        c.state.zwrite = false;
        c.state.cull = 0;
        c.state.offset_factor = +0.0f;
        c.state.offset_units = +0.0f;
        dev->draw(c);
        const uint64_t before = counters().state_changes;
        c.state.offset_factor = -0.0f;
        c.state.offset_units = -0.0f;
        dev->draw(c);
        check(counters().state_changes == before,
              "GPU: -0.0f and +0.0f offsets reuse the same cached rasterizer state");
    }

    // GPU Test 5: D3D11Device::draw() honors gfx::draw_blend(ps, c.state.blend).
    {
        const float bg[4] = {0.25f, 0.50f, 0.0f, 1.0f};  // (64, 128, 0, 255)
        DrawCall c;
        c.vs = vs_cw.get();
        c.ps = ps_blend.get();  // outputs (0.50, 0.25, 1.0, 1.0)
        c.index_count = 3;
        c.state.ztest = 8;
        c.state.zwrite = false;
        c.state.cull = 0;
        // Draw state requests opaque replace on R and B only (write_mask = R(8) | B(2) = 10).
        c.state.blend.src = 1;
        c.state.blend.dst = 0;
        c.state.blend.src_alpha = 1;
        c.state.blend.dst_alpha = 0;
        c.state.blend.op = 0;
        c.state.blend.op_alpha = 0;
        c.state.blend.write_mask = 10;

        // Enable program blend override: additive (One, One, Add) with a different write_mask (15) that must be ignored.
        ps_blend->blend_override = true;
        ps_blend->blend.src = 1;
        ps_blend->blend.dst = 1;
        ps_blend->blend.src_alpha = 1;
        ps_blend->blend.dst_alpha = 1;
        ps_blend->blend.op = 0;
        ps_blend->blend.op_alpha = 0;
        ps_blend->blend.write_mask = 15;

        dev->clear(true, bg, false, 0, false, 0);
        dev->draw(c);
        // Expected: R = 0.25 + 0.50 = 0.75 (191), G = 0.50 (128, masked), B = 0.0 + 1.0 = 1.0 (255).
        check(pixel_is(dev, color.get(), 32, 32, 191, 128, 255),
              "GPU: blend_override applies ps->blend factors/ops and preserves draw write_mask");

        // Disable blend_override: draw state's opaque replace on R and B runs instead.
        ps_blend->blend_override = false;
        dev->clear(true, bg, false, 0, false, 0);
        dev->draw(c);
        // Expected: R = 0.50 (128), G = 0.50 (128, masked), B = 1.0 (255).
        check(pixel_is(dev, color.get(), 32, 32, 128, 128, 255),
              "GPU: blend_override=false uses c.state.blend directly");
    }

    // GPU Test 6: DXBC vertex shader declaring unread NORMAL0/TANGENT0 (ISGN ReadWriteMask == 0)
    // omits them from Program::inputs (matching Vita GXM / enabling sprite batching) while still
    // building a valid ID3D11InputLayout and rendering correctly without NORMAL/TANGENT vertex streams.
    {
        const char* vs_unused_attrs_src =
            "struct VSIn {"
            "  float3 pos : POSITION;"
            "  float3 normal : NORMAL;"
            "  float4 tangent : TANGENT;"
            "  float2 uv : TEXCOORD0;"
            "};"
            "struct VSOut {"
            "  float4 pos : SV_Position;"
            "  float2 uv : TEXCOORD0;"
            "};"
            "VSOut main(VSIn i) {"
            "  VSOut o;"
            "  o.pos = float4(i.pos, 1.0);"
            "  o.uv = i.uv;"
            "  return o;"
            "}";
        const char* ps_uv_src =
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {"
            "  return float4(0.0, uv.x, uv.y, 1.0);"
            "}";
        auto vs_u = compile_test_shader(dev, d3d_compile, Stage::Vertex, "vs_unused_attrs", vs_unused_attrs_src);
        auto ps_u = compile_test_shader(dev, d3d_compile, Stage::Fragment, "ps_uv", ps_uv_src);
        check(vs_u && ps_u, "GPU: compiled VS with unread NORMAL0/TANGENT0 and PS");
        if (vs_u && ps_u) {
            bool has_pos = false, has_uv = false, has_norm = false, has_tan = false;
            for (const ProgramInput& in : vs_u->inputs) {
                if (in.semantic == Semantic::Position) has_pos = true;
                if (in.semantic == Semantic::TexCoord && in.index == 0) has_uv = true;
                if (in.semantic == Semantic::Normal) has_norm = true;
                if (in.semantic == Semantic::Tangent) has_tan = true;
            }
            check(has_pos && has_uv && !has_norm && !has_tan,
                  "GPU: Program::inputs keeps read POSITION0/TEXCOORD0 and omits unread NORMAL0/TANGENT0");

            struct Vert {
                float x, y, z, u, v;
            };
            const Vert verts[3] = {
                {-1.0f, -1.0f, 0.5f, 1.0f, 0.5f},
                {-1.0f,  3.0f, 0.5f, 1.0f, 0.5f},
                { 3.0f, -1.0f, 0.5f, 1.0f, 0.5f},
            };
            const uint16_t idx[3] = {0, 1, 2};
            auto vb = dev->create_buffer(BufferKind::Vertex, sizeof(verts), verts, BufferUsage::Static);
            auto ib = dev->create_buffer(BufferKind::Index, sizeof(idx), idx, BufferUsage::Static);
            const VertexAttrib attribs[2] = {
                {Semantic::Position, 0, AttribFormat::Float32, 3, 0, 0},
                {Semantic::TexCoord, 0, AttribFormat::Float32, 2, 0, 12},
            };
            DrawCall c;
            c.vs = vs_u.get();
            c.ps = ps_u.get();
            c.streams[0] = {vb.get(), sizeof(Vert), 0};
            c.stream_count = 1;
            c.attribs = attribs;
            c.attrib_count = 2;
            c.index_buffer = ib.get();
            c.index_count = 3;
            c.state.ztest = 8;
            c.state.zwrite = false;
            c.state.cull = 0;

            dev->clear(true, red, false, 0, false, 0);
            dev->draw(c);
            check(pixel_is(dev, color.get(), 32, 32, 0, 255, 128),
                  "GPU: draw with unread NORMAL0/TANGENT0 creates valid InputLayout and renders exact pixels");
        }
    }

    // GPU Test 8: DXBC output signature reflection for SV_Depth / SV_DepthGreaterEqual / SV_DepthLessEqual
    // across both OSGN (float4) and OSG1 (min16float4) pixel shaders.
    {
        struct DepthCase {
            const char* name;
            const char* src;
            const char* expect_tag;
            bool expect_writes_depth;
        };
        const DepthCase cases[] = {
            {"ps_osgn_color", "float4 main() : SV_Target { return float4(1, 0, 0, 1); }", "OSGN", false},
            {"ps_osgn_depth",
             "struct O { float4 c : SV_Target; float d : SV_Depth; };"
             "O main() { O o; o.c = float4(1, 0, 0, 1); o.d = 0.5; return o; }",
             "OSGN", true},
            {"ps_osgn_depth_ge",
             "struct O { float4 c : SV_Target; float d : SV_DepthGreaterEqual; };"
             "O main() { O o; o.c = float4(1, 0, 0, 1); o.d = 0.5; return o; }",
             "OSGN", true},
            {"ps_osgn_depth_le",
             "struct O { float4 c : SV_Target; float d : SV_DepthLessEqual; };"
             "O main() { O o; o.c = float4(1, 0, 0, 1); o.d = 0.5; return o; }",
             "OSGN", true},
            {"ps_osg1_color", "min16float4 main() : SV_Target { return min16float4(1, 0, 0, 1); }", "OSG1", false},
            {"ps_osg1_depth",
             "struct O { min16float4 c : SV_Target; float d : SV_Depth; };"
             "O main() { O o; o.c = min16float4(1, 0, 0, 1); o.d = 0.5; return o; }",
             "OSG1", true},
            {"ps_osg1_depth_ge",
             "struct O { min16float4 c : SV_Target; float d : SV_DepthGreaterEqual; };"
             "O main() { O o; o.c = min16float4(1, 0, 0, 1); o.d = 0.5; return o; }",
             "OSG1", true},
            {"ps_osg1_depth_le",
             "struct O { min16float4 c : SV_Target; float d : SV_DepthLessEqual; };"
             "O main() { O o; o.c = min16float4(1, 0, 0, 1); o.d = 0.5; return o; }",
             "OSG1", true},
        };
        for (const DepthCase& tc : cases) {
            std::string tag;
            auto prog = compile_test_shader(dev, d3d_compile, Stage::Fragment, tc.name, tc.src, "ps_5_0", &tag);
            check(prog != nullptr, tc.name);
            if (prog) {
                check(tag == tc.expect_tag,
                      (std::string("GPU: ") + tc.name + " emitted expected DXBC chunk " + tc.expect_tag).c_str());
                check(prog->writes_depth == tc.expect_writes_depth,
                      (std::string("GPU: ") + tc.name + " writes_depth reflection matches").c_str());
            }
        }
    }

    dev->set_render_target(nullptr, nullptr);
#endif
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_raster_key_exactness();
    test_blend_and_depth_keys();
    test_d3d11_gpu_behavior();
    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
