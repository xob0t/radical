// Unit tests for portable GXM GXP parameter reflection helpers (gxm_program_reflect.h, gxm_secondary.h).
#include <cstdio>
#include <string>

#include "gfx/gxm/gxm_program_reflect.h"
#include "gfx/gxm/gxm_secondary.h"

namespace {

using namespace radical::gfx;
using namespace radical::gfx::gxm;

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        ++g_passed;
    } else {
        ++g_failed;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void test_attribute_names() {
    auto check = [](const char* name, Semantic want_sem, uint8_t want_idx = 0) {
        uint8_t idx = 99;
        const Semantic got = semantic_from_attribute_name(name, idx);
        return got == want_sem && idx == want_idx;
    };
    expect(check("position", Semantic::Position), "position -> Position");
    expect(check("POSITION", Semantic::Position), "POSITION -> Position");
    expect(check("a_position", Semantic::Position), "a_position -> Position");
    expect(check("in_position", Semantic::Position), "in_position -> Position");
    expect(check("normal", Semantic::Normal), "normal -> Normal");
    expect(check("tangent", Semantic::Tangent), "tangent -> Tangent");
    expect(check("color", Semantic::Color), "color -> Color");
    expect(check("COLOR0", Semantic::Color), "COLOR0 -> Color");
    expect(check("texcoord", Semantic::TexCoord, 0), "texcoord -> TexCoord0");
    expect(check("texcoord0", Semantic::TexCoord, 0), "texcoord0 -> TexCoord0");
    expect(check("texcoord3", Semantic::TexCoord, 3), "texcoord3 -> TexCoord3");
    expect(check("in_TEXCOORD7", Semantic::TexCoord, 7), "in_TEXCOORD7 -> TexCoord7");
    expect(check("uv", Semantic::TexCoord, 0), "uv -> TexCoord0");
    expect(check("uv1", Semantic::TexCoord, 1), "uv1 -> TexCoord1");
    expect(check("blendweight", Semantic::BlendWeight), "blendweight -> BlendWeight");
    expect(check("blendweights", Semantic::BlendWeight), "blendweights -> BlendWeight");
    expect(check("blendindices", Semantic::BlendIndices), "blendindices -> BlendIndices");
    expect(check("texcoord8", Semantic::Other, 0), "texcoord8 out of range -> Other");
    expect(check("custom_attr", Semantic::Other, 0), "unknown name -> Other");
    expect(check("", Semantic::Other, 0) && check(nullptr, Semantic::Other, 0), "empty/null -> Other");
}

void test_default_uniform_bounds() {
    // Normal F32 4x4 matrix in 64-byte default UB.
    auto b = clamp_default_uniform(0, 4, 4, 4, 64);
    expect(b.in_bounds && b.max_array == 4 && b.max_floats == 16, "F32 vec4[4] fits 64B");

    // Normal F16 half4 at word 4 (byte 16) and half at word 6 (byte 24) in 32-byte UB (psp2cgc layout).
    b = clamp_default_uniform(4, 2, 4, 1, 32);
    expect(b.in_bounds && b.max_array == 1 && b.max_floats == 4, "F16 half4 at word 4 fits 32B");
    b = clamp_default_uniform(6, 2, 1, 1, 32);
    expect(b.in_bounds && b.max_array == 1 && b.max_floats == 1, "F16 half at word 6 fits 32B");

    // vita-shaderc unused trailing uniform at word 16 (byte 64) when default UB is 64B.
    b = clamp_default_uniform(16, 4, 4, 1, 64);
    expect(!b.in_bounds && b.max_array == 0 && b.max_floats == 0, "unused trailing uniform at byte 64 rejected");

    // Zero-size default UB rejects all parameters.
    b = clamp_default_uniform(0, 4, 4, 1, 0);
    expect(!b.in_bounds, "zero-byte default UB rejects parameter");

    // Partially-used array: vec4[4] at word 0 when only first 2 elements (32B) are in default UB.
    b = clamp_default_uniform(0, 4, 4, 4, 32);
    expect(b.in_bounds && b.max_array == 2 && b.max_floats == 8, "partially-used array clamped to 2 elements");

    // Trailing vector whose upper components are unread (e.g. cutoutParams.xy in 8B UB, passMeta.z in 12B tail).
    b = clamp_default_uniform(0, 4, 4, 1, 8);
    expect(b.in_bounds && b.max_array == 1 && b.max_floats == 2, "trailing vec4 with 8B available clamped to 2 floats");
    b = clamp_default_uniform(3, 4, 4, 1, 16);
    expect(b.in_bounds && b.max_array == 1 && b.max_floats == 1, "trailing vec4 with 4B available clamped to 1 float");
    b = clamp_default_uniform(3, 4, 4, 1, 14);
    expect(!b.in_bounds, "trailing vec4 with <4B available rejected");
}

void test_secondary_camera_dotless_members() {
    Program prog;
    expect(add_secondary_buffer(prog, 1, 64, "u_PerCamera"), "add u_PerCamera buffer");
    // vita-shaderc emits bare member name "unity_MatrixVP" without "u_PerCamera." prefix.
    expect(add_secondary_member(prog, 1, "unity_MatrixVP", 0, 4, 4, true), "add dotless member");

    ProgramLayout layout;
    layout.constants.push_back({"unity_MatrixVP", 0, 128, 64});

    const auto copies = camera_copies(*prog.uniform_buffer(1), layout);
    expect(copies.size() == 1 && copies[0].slot == 0 && copies[0].src == 128 &&
               copies[0].dst == 0 && copies[0].bytes == 64,
           "camera_copies resolves dotless member name");

    // psp2cgc dotted member name continues to work identically.
    Program prog2;
    expect(add_secondary_buffer(prog2, 1, 64, ""), "add anonymous psp2cgc buffer");
    expect(add_secondary_member(prog2, 1, "u_PerCamera.unity_MatrixVP", 0, 4, 4, true), "add dotted member");
    const auto copies2 = camera_copies(*prog2.uniform_buffer(1), layout);
    expect(copies2 == copies, "camera_copies matches for dotted and dotless members");
}

}  // namespace

int main() {
    test_attribute_names();
    test_default_uniform_bounds();
    test_secondary_camera_dotless_members();
    std::printf("gxm_program_reflect_test: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
