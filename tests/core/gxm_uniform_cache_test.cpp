#include <cstdio>
#include <cstring>
#include <vector>

#include "gfx/gxm/gxm_uniform_cache.h"

namespace {

using namespace radical::gfx::gxm;

int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)

void test_probe_direct_f32_uniform() {
    // 1. Valid contiguous F32 uniform at offset 16 (4 floats = 16 bytes).
    int off = probe_direct_f32_uniform(64, 4, [](void* dst, unsigned count, const float* src) {
        std::memcpy(static_cast<uint8_t*>(dst) + 16, src, size_t(count) * 4);
        return true;
    });
    CHECK(off == 16);

    // 2. Rejects F16 / narrowed writer (only writes 2 bytes per float).
    int off_f16 = probe_direct_f32_uniform(64, 4, [](void* dst, unsigned count, const float* src) {
        auto* out = static_cast<uint16_t*>(dst);
        for (unsigned i = 0; i < count; ++i) out[i] = f32_to_f16(src[i]);
        return true;
    });
    CHECK(off_f16 == -1);

    // 3. Rejects strided array writer (touches bytes outside [off, off + floats * 4)).
    int off_strided = probe_direct_f32_uniform(64, 4, [](void* dst, unsigned count, const float* src) {
        auto* out = static_cast<uint8_t*>(dst);
        for (unsigned i = 0; i < count; ++i) std::memcpy(out + i * 8, &src[i], 4);
        return true;
    });
    CHECK(off_strided == -1);

    // 4. Rejects writer that returns failure.
    int off_fail = probe_direct_f32_uniform(64, 4, [](void*, unsigned, const float*) { return false; });
    CHECK(off_fail == -1);

    // 5. Rejects clamped/transformed writer.
    int off_clamped = probe_direct_f32_uniform(64, 4, [](void* dst, unsigned count, const float* src) {
        auto* out = static_cast<float*>(dst);
        for (unsigned i = 0; i < count; ++i) out[i] = src[i] * 0.5f;
        return true;
    });
    CHECK(off_clamped == -1);
}

void test_f32_to_f16_and_probe() {
    CHECK(f32_to_f16(0.0f) == 0x0000u);
    CHECK(f32_to_f16(-0.0f) == 0x8000u);
    CHECK(f32_to_f16(1.0f) == 0x3C00u);
    CHECK(f32_to_f16(-2.0f) == 0xC000u);
    CHECK(f32_to_f16(0.5f) == 0x3800u);
    CHECK(f32_to_f16(65504.0f) == 0x7BFFu);
    CHECK(f32_to_f16(100000.0f) == 0x7C00u);
    CHECK(f32_to_f16(-100000.0f) == 0xFC00u);
    CHECK(f32_to_f16(1e-10f) == 0x0000u);
    // Subnormal boundary around 2^-25 (half the smallest F16 subnormal), both signs.
    CHECK(f32_to_f16(0x1.0p-25f) == 0x0000u);   // exact tie rounds to even (zero)
    CHECK(f32_to_f16(-0x1.0p-25f) == 0x8000u);
    CHECK(f32_to_f16(0x1.8p-25f) == 0x0001u);
    CHECK(f32_to_f16(-0x1.8p-25f) == 0x8001u);
    CHECK(f32_to_f16(0x1.fffffep-26f) == 0x0000u);
    CHECK(f32_to_f16(0x1.0p-24f) == 0x0001u);
    CHECK(f32_to_f16(0x1.8p-24f) == 0x0002u);   // tie between 1 and 2 rounds to even

    int off = probe_direct_f16_uniform(32, 4, [](void* dst, unsigned count, const float* src) {
        auto* out = static_cast<uint16_t*>(static_cast<void*>(static_cast<uint8_t*>(dst) + 8));
        for (unsigned i = 0; i < count; ++i) out[i] = f32_to_f16(src[i]);
        return true;
    });
    CHECK(off == 8);

    int off_f32 = probe_direct_f16_uniform(32, 4, [](void* dst, unsigned count, const float* src) {
        std::memcpy(dst, src, size_t(count) * 4);
        return true;
    });
    CHECK(off_f32 == -1);

    std::vector<DirectF16Uniform> f16s = {
        {8, 16, 4, 0, 0},
        {0, 0, 4, 0, 0},
        {16, 48, 2, 0, 0},
    };
    coalesce_direct_f16_uniforms(f16s);
    CHECK(f16s.size() == 2);
    CHECK(f16s[0].dst_off == 0 && f16s[0].src_off == 0 && f16s[0].floats == 8);
    CHECK(f16s[1].dst_off == 16 && f16s[1].src_off == 48 && f16s[1].floats == 2);
}

void test_coalesce_and_zero_gaps() {
    std::vector<DirectUniform> list = {
        {16, 16, 16, 0, 0},
        {0, 0, 16, 0, 0},
        {48, 64, 16, 0, 0},
        {32, 32, 16, 0, 0},
        {80, 0, 16, 1, 0},
    };
    coalesce_direct_uniforms(list);
    CHECK(list.size() == 3);
    CHECK(list[0].slot == 0 && list[0].src_off == 0 && list[0].dst_off == 0 && list[0].bytes == 48);
    CHECK(list[1].slot == 0 && list[1].src_off == 64 && list[1].dst_off == 48 && list[1].bytes == 16);
    CHECK(list[2].slot == 1 && list[2].src_off == 0 && list[2].dst_off == 80 && list[2].bytes == 16);

    // Uncovered gap at [64, 80) and tail at [96, 112).
    std::vector<DirectF16Uniform> no_f16;
    auto gaps = compute_ub_zero_gaps(112, list, no_f16);
    CHECK(gaps.size() == 2);
    CHECK(gaps[0].off == 64 && gaps[0].bytes == 16);
    CHECK(gaps[1].off == 96 && gaps[1].bytes == 16);

    // Filling [64, 80) with 8 F16s leaves zero gaps for 96-byte UB.
    std::vector<DirectF16Uniform> fill_f16 = {{64, 0, 8, 0, 0}};
    auto gaps2 = compute_ub_zero_gaps(96, list, fill_f16);
    CHECK(gaps2.empty());
}

void test_bound_ub_state() {
    BoundUbState st;
    CHECK(!st.matches1(1, 100));

    st.set1(1, 100);
    CHECK(st.matches1(1, 100));
    CHECK(!st.matches1(2, 100));  // program switch invalidates
    CHECK(!st.matches1(1, 101));  // constant mutation invalidates

    const uint64_t k2[2] = {10, 20};
    const uint64_t k2b[2] = {10, 21};
    st.set(5, k2, 2);
    CHECK(st.matches(5, k2, 2));
    CHECK(!st.matches(5, k2b, 2));
    CHECK(!st.matches1(5, 10));

    // > kMaxTrackedSlots clears so it never falsely skips.
    const uint64_t k5[5] = {1, 2, 3, 4, 5};
    st.set(5, k5, 5);
    CHECK(!st.matches(5, k5, 5));

    st.set1(1, 100);
    st.clear();
    CHECK(!st.matches1(1, 100));
}

// The general pack the device keeps for buffers without a recipe (or slots too short for it): gaps zeroed, F32
// copied, F16 converted, each clamped to what its slot holds.
void general_pack(uint8_t* dst, size_t ub_bytes, const std::vector<DirectUniform>& f32,
                  const std::vector<DirectF16Uniform>& f16, const std::vector<ZeroGap>& gaps,
                  const std::vector<uint8_t>* slots) {
    std::memset(dst, 0xAB, ub_bytes);
    for (const ZeroGap& g : gaps) std::memset(dst + g.off, 0, g.bytes);
    for (const DirectUniform& d : f32) std::memcpy(dst + d.dst_off, slots[d.slot].data() + d.src_off, d.bytes);
    for (const DirectF16Uniform& h : f16) {
        for (unsigned k = 0; k < h.floats; ++k) {
            float f;
            std::memcpy(&f, slots[h.slot].data() + h.src_off + size_t(k) * 4, 4);
            const uint16_t v = f32_to_f16(f);
            std::memcpy(dst + h.dst_off + size_t(k) * 2, &v, 2);
        }
    }
}

void test_pack_recipe() {
    // A sprite's vertex buffer: two matrices from two slots, two colours, a float2 and its padding, and a half4.
    std::vector<DirectUniform> f32 = {
        {0, 0, 64, 1, 0},    // unity_ObjectToWorld
        {64, 0, 64, 2, 0},   // unity_MatrixVP
        {128, 16, 16, 0, 0}, // _Color
        {144, 48, 16, 0, 0}, // _RendererColor
        {160, 32, 8, 0, 0},  // _Flip
    };
    std::vector<DirectF16Uniform> f16 = {{176, 64, 4, 0, 0}};
    coalesce_direct_uniforms(f32);
    coalesce_direct_f16_uniforms(f16);
    const size_t ub = 192;
    const std::vector<ZeroGap> gaps = compute_ub_zero_gaps(ub, f32, f16);
    CHECK(gaps.size() == 2);  // [168, 176) and [184, 192)
    uint32_t need[16];
    const std::vector<PackOp> ops = build_pack_recipe(ub, f32, f16, gaps, need, 16);
    CHECK(ops.size() == 8);
    CHECK(need[0] == 80 && need[1] == 64 && need[2] == 64 && need[3] == 0);
    for (size_t i = 1; i < ops.size(); ++i) CHECK(ops[i - 1].dst_off < ops[i].dst_off);

    std::vector<uint8_t> slots[3];
    for (int s = 0; s < 3; ++s) {
        slots[s].resize(96);
        for (size_t i = 0; i < slots[s].size(); i += 4) {
            const float f = float(s * 100 + int(i)) * 0.37f - 5.0f;
            std::memcpy(slots[s].data() + i, &f, 4);
        }
    }
    uint8_t want[192], got[192];
    general_pack(want, ub, f32, f16, gaps, slots);
    std::memset(got, 0xCD, sizeof got);
    const uint8_t* src[16] = {slots[0].data(), slots[1].data(), slots[2].data()};
    pack_by_recipe(got, ops.data(), ops.size(), src);
    CHECK(std::memcmp(want, got, ub) == 0);
    std::memset(got, 0xCD, sizeof got);
    pack_by_recipe(got, ops.data(), ops.size(), src, true);
    CHECK(std::memcmp(want, got, ub) == 0);

    // Not tiling the buffer (an overlap, or a write past its end): no recipe.
    std::vector<DirectUniform> overlap = {{0, 0, 32, 0, 0}, {16, 32, 32, 0, 0}};
    CHECK(build_pack_recipe(48, overlap, {}, {}, need, 16).empty());
    CHECK(need[0] == 0);
    std::vector<DirectUniform> past = {{0, 0, 64, 0, 0}};
    CHECK(build_pack_recipe(48, past, {}, {}, need, 16).empty());
    // A slot past the table: no recipe.
    std::vector<DirectUniform> far_slot = {{0, 0, 16, 20, 0}};
    CHECK(build_pack_recipe(16, far_slot, {}, {}, need, 16).empty());
    // Everything direct (no gaps): one step per uniform.
    std::vector<DirectUniform> whole = {{0, 0, 16, 0, 0}, {16, 16, 16, 1, 0}};
    CHECK(build_pack_recipe(32, whole, {}, compute_ub_zero_gaps(32, whole, {}), need, 16).size() == 2);
}

}  // namespace

int main() {
    test_probe_direct_f32_uniform();
    test_f32_to_f16_and_probe();
    test_coalesce_and_zero_gaps();
    test_bound_ub_state();
    test_pack_recipe();
    if (g_failures == 0) {
        std::printf("PASS: gxm_uniform_cache_test\n");
        return 0;
    }
    return 1;
}
