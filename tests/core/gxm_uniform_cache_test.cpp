#include <cstdio>
#include <cstring>
#include <vector>

#include "gfx/gxm/gxm_uniform_cache.h"
#include "test_runner.h"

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

void test_direct_stream_boundaries() {
    std::vector<uint8_t> slots[2] = {{}, std::vector<uint8_t>(32, 0x42)};
    const std::vector<DirectUniform> plan = {{0, 16, 16, 1, 0}};
    uint8_t dst[16]{};
    CHECK(stream_direct_f32(dst, plan, slots));
    CHECK(dst[0] == 0x42 && dst[15] == 0x42);
    slots[1].assign(31, 0xAB);
    CHECK(!stream_direct_f32(dst, plan, slots));
    CHECK(dst[0] == 0x42 && dst[15] == 0x42);
    std::memset(dst, 0, sizeof dst);
    copy_direct_f32_uniforms(dst, plan, slots);
    CHECK(dst[11] == 0xAB && dst[12] == 0 && dst[15] == 0);
    slots[1].clear();
    CHECK(!stream_direct_f32(dst, plan, slots));
}

void test_pack_cache_invalid_input() {
    UbPackCache cache;
    const uint64_t keys[BoundUbState::kMaxTrackedSlots + 1]{};
    auto never_fill = [](uint8_t*) { CHECK(false); };
    CHECK(!cache.pack_into_slot(keys, 1, never_fill));
    cache.init(16);
    CHECK(!cache.pack_into_slot(keys, BoundUbState::kMaxTrackedSlots + 1, never_fill));
    CHECK(!cache.find(keys, 1));
}

void test_pack_cache_failed_fill_invalidates_occupied_slot() {
    UbPackCache cache;
    cache.init(16);

    // Fill all kCap slots so the next pack_into_slot evicts slot 0 (which holds key = 100).
    for (uint32_t i = 0; i < UbPackCache::kCap; ++i) {
        const uint64_t k = 100u + i;
        const uint8_t* p = cache.pack_into_slot(&k, 1, [&](uint8_t* dst) -> bool {
            std::memset(dst, int(0x20 + i), 16);
            return true;
        });
        CHECK(p != nullptr && p[0] == uint8_t(0x20 + i));
    }

    const uint64_t k_evicted = 100u;
    const uint64_t k_other = 101u;
    const uint64_t k_last = 100u + (UbPackCache::kCap - 1u);
    CHECK(cache.find(&k_evicted, 1) != nullptr);
    // Restore MRU to k_last so next (slot 0) != last and slot 0 is chosen for eviction.
    CHECK(cache.find(&k_last, 1) != nullptr);

    // Callback partially overwrites slot 0's buffer and fails (returns false).
    const uint64_t k_failed = 999u;
    const uint8_t* failed = cache.pack_into_slot(&k_failed, 1, [](uint8_t* dst) -> bool {
        dst[0] = 0xEE;
        dst[1] = 0xDD;
        return false;
    });
    CHECK(failed == nullptr);
    // Slot 0 must be invalidated: looking up the old key must miss instead of serving corrupted data.
    CHECK(cache.find(&k_evicted, 1) == nullptr);
    CHECK(cache.find(&k_failed, 1) == nullptr);

    // Neighboring intact slots must remain valid with their original bytes.
    const uint8_t* p_other = cache.find(&k_other, 1);
    CHECK(p_other != nullptr && p_other[0] == 0x21 && p_other[15] == 0x21);
    const uint8_t* p_last = cache.find(&k_last, 1);
    CHECK(p_last != nullptr && p_last[0] == uint8_t(0x20 + UbPackCache::kCap - 1u));

    // A subsequent valid pack into the invalidated slot succeeds cleanly.
    const uint64_t k_fresh = 1000u;
    const uint8_t* p_fresh = cache.pack_into_slot(&k_fresh, 1, [](uint8_t* dst) -> bool {
        std::memset(dst, 0x5A, 16);
        return true;
    });
    CHECK(p_fresh != nullptr && p_fresh[0] == 0x5A && p_fresh[15] == 0x5A);
    CHECK(cache.find(&k_fresh, 1) == p_fresh);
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

    // Paired aux_serial (cross-uniform fragment program serial) must match too.
    st.set(5, k2, 2, 99);
    CHECK(st.matches(5, k2, 2, 99));
    CHECK(!st.matches(5, k2, 2, 100));
    CHECK(!st.matches(5, k2, 2, 0));
    CHECK(!st.matches1(5, 10));

    // Up to kMaxTrackedSlots (8) slots are tracked accurately.
    const uint64_t k8[BoundUbState::kMaxTrackedSlots] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint64_t k8b[BoundUbState::kMaxTrackedSlots] = {1, 2, 3, 4, 5, 6, 7, 9};
    st.set(7, k8, BoundUbState::kMaxTrackedSlots, 42);
    CHECK(st.matches(7, k8, BoundUbState::kMaxTrackedSlots, 42));
    CHECK(!st.matches(7, k8b, BoundUbState::kMaxTrackedSlots, 42));

    // > kMaxTrackedSlots clears so it never falsely skips.
    const uint64_t kOver[BoundUbState::kMaxTrackedSlots + 1] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    st.set(5, kOver, BoundUbState::kMaxTrackedSlots + 1);
    CHECK(!st.matches(5, kOver, BoundUbState::kMaxTrackedSlots + 1));

    // clear() resets state cleanly.
    st.set1(11, 1001);
    CHECK(st.matches1(11, 1001));
    st.clear();
    CHECK(!st.matches1(11, 1001));
}

void test_stream_direct_f32_specialized_sizes() {
    std::vector<uint8_t> slots[1] = {std::vector<uint8_t>(128)};
    for (size_t i = 0; i < slots[0].size(); ++i) slots[0][i] = uint8_t(i + 1);
    const std::vector<DirectUniform> plan = {
        {0, 0, 16, 0, 0},
        {16, 16, 32, 0, 0},
        {48, 48, 48, 0, 0},
        {96, 64, 64, 0, 0},
    };
    uint8_t dst[160]{};
    CHECK(stream_direct_f32(dst, plan, slots));
    CHECK(std::memcmp(dst, slots[0].data(), 96) == 0);
    CHECK(std::memcmp(dst + 96, slots[0].data() + 64, 64) == 0);
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_probe_direct_f32_uniform();
    test_f32_to_f16_and_probe();
    test_coalesce_and_zero_gaps();
    test_direct_stream_boundaries();
    test_pack_cache_invalid_input();
    test_pack_cache_failed_fill_invalidates_occupied_slot();
    test_bound_ub_state();
    test_stream_direct_f32_specialized_sizes();
    if (g_failures == 0) {
        std::printf("PASS: gxm_uniform_cache_test\n");
        return 0;
    }
    return 1;
}
