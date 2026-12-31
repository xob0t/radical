// Tests of scripting/abi.cpp: where a stub's struct result goes on 32-bit ARM (AAPCS-VFP) and Win64, from a struct's
// native layout, and the thunk-capacity check bind_all makes. Built on PC with the engine (radical_abi_test); run with
// `ctest --test-dir build` or directly. Exit 0 when every check passes.
//
// The layouts are the ones IL2CPP generates (its field offsets): Vector2/3/4, Quaternion, Rect, Color, Matrix4x4
// (16 floats), Bounds (two Vector3), a double pair, Decimal (an explicit-layout union of ints), a float and an int, a
// float struct with padding, an explicit-layout union of two floats at one offset, and a packed (misaligned) pair.
#include <cstdio>
#include <vector>

#include "scripting/abi.h"
#include "test_runner.h"

using namespace radical::icalls::abi;

namespace {

int failures = 0;

void check(const char* what, bool got, bool want) {
    if (got == want) return;
    std::printf("FAIL %s: %s, want %s\n", what, got ? "memory" : "registers", want ? "memory" : "registers");
    failures++;
}

std::vector<Leaf> floats(int n, LeafKind k = LeafKind::Float32, uint32_t step = 4) {
    std::vector<Leaf> out;
    for (int i = 0; i < n; i++) out.push_back({uint32_t(i) * step, k});
    return out;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // Homogeneous float aggregates of one to four come back in VFP registers.
    check("Vector2", aapcs_vfp_returns_in_memory(8, floats(2)), false);
    check("Vector3", aapcs_vfp_returns_in_memory(12, floats(3)), false);
    check("Vector4", aapcs_vfp_returns_in_memory(16, floats(4)), false);
    check("Quaternion", aapcs_vfp_returns_in_memory(16, floats(4)), false);
    check("double pair", aapcs_vfp_returns_in_memory(16, floats(2, LeafKind::Float64, 8)), false);
    // Five or more, mixed kinds, integers, padding and misaligned members go through memory.
    check("Bounds (6 floats)", aapcs_vfp_returns_in_memory(24, floats(6)), true);
    check("Matrix4x4", aapcs_vfp_returns_in_memory(64, floats(16)), true);
    check("float and double", aapcs_vfp_returns_in_memory(16, {{0, LeafKind::Float32}, {8, LeafKind::Float64}}), true);
    check("float and int", aapcs_vfp_returns_in_memory(8, {{0, LeafKind::Float32}, {4, LeafKind::Other}}), true);
    check("two ints", aapcs_vfp_returns_in_memory(8, {{0, LeafKind::Other}, {4, LeafKind::Other}}), true);
    check("Decimal (union of ints)",
          aapcs_vfp_returns_in_memory(16, {{0, LeafKind::Other}, {4, LeafKind::Other}, {8, LeafKind::Other},
                                           {12, LeafKind::Other}, {8, LeafKind::Other}}), true);
    check("two floats, 4 bytes of tail padding", aapcs_vfp_returns_in_memory(12, floats(2)), true);
    check("float, gap, float", aapcs_vfp_returns_in_memory(12, {{0, LeafKind::Float32}, {8, LeafKind::Float32}}), true);
    check("packed float pair at 1", aapcs_vfp_returns_in_memory(9, {{1, LeafKind::Float32}, {5, LeafKind::Float32}}),
          true);
    check("no fields", aapcs_vfp_returns_in_memory(8, {}), true);
    // An explicit-layout union of floats at the same offsets is still an aggregate of its distinct members.
    check("union of two float pairs",
          aapcs_vfp_returns_in_memory(8, {{0, LeafKind::Float32}, {4, LeafKind::Float32}, {0, LeafKind::Float32},
                                          {4, LeafKind::Float32}}), false);
    // Up to 4 bytes: r0 (or s0), never memory.
    check("int", aapcs_vfp_returns_in_memory(4, {{0, LeafKind::Other}}), false);
    check("short pair", aapcs_vfp_returns_in_memory(4, {{0, LeafKind::Other}, {2, LeafKind::Other}}), false);
    check("float", aapcs_vfp_returns_in_memory(4, floats(1)), false);

    check("aapcs64 integer pair", aapcs64_returns_in_memory(16, {}), false);
    check("aapcs64 Bounds", aapcs64_returns_in_memory(24, floats(6)), true);
    check("aapcs64 double triple", aapcs64_returns_in_memory(24, floats(3, LeafKind::Float64, 8)), false);
    check("aapcs64 four doubles", aapcs64_returns_in_memory(32, floats(4, LeafKind::Float64, 8)), false);
    check("aapcs64 padded", aapcs64_returns_in_memory(24, floats(2, LeafKind::Float64, 8)), true);

    // Win64: RAX for 1, 2, 4 and 8 bytes only.
    check("win64 8", win64_returns_in_memory(8), false);
    check("win64 4", win64_returns_in_memory(4), false);
    check("win64 12", win64_returns_in_memory(12), true);
    check("win64 3", win64_returns_in_memory(3), true);
    check("win64 16", win64_returns_in_memory(16), true);

    // System V AMD64: registers up to 16 bytes, memory above 16 bytes.
    check("sysv 4", sysv_x64_returns_in_memory(4), false);
    check("sysv 8", sysv_x64_returns_in_memory(8), false);
    check("sysv 12 (Vector3)", sysv_x64_returns_in_memory(12), false);
    check("sysv 16 (Color/Rect/Quaternion)", sysv_x64_returns_in_memory(16), false);
    check("sysv 24 (Bounds)", sysv_x64_returns_in_memory(24), true);
    check("sysv 64 (Matrix4x4)", sysv_x64_returns_in_memory(64), true);

    // The thunk tables: binding fails beyond them.
    check("8192 of 8192 fit", !thunks_fit(8192, 8192), false);
    check("8193 of 8192 don't", !thunks_fit(8193, 8192), true);

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("abi: all checks passed\n");
    return 0;
}
