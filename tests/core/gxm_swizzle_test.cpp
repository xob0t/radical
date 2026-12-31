// Unit tests for GXM tiled Morton block swizzler (runtime/gfx/gxm/gxm_swizzle.h).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gfx/gxm/gxm_swizzle.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using radical::test::expect;

// Frozen independent reference for GXM Morton swizzling (y in even bits, x in odd bits over
// min(w, h) squares laid out along the longer axis) so regressions in swizzle_index_ref itself
// cannot mask bugs in swizzle_blocks.
size_t frozen_swizzle_index_ref(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    const uint32_t side = std::min(w, h);
    const uint32_t square = w > h ? x / side : y / side;
    x %= side;
    y %= side;
    size_t m = 0;
    for (uint32_t bit = 0; (1u << bit) < side; bit++) {
        m |= size_t((y >> bit) & 1u) << (2u * bit);
        m |= size_t((x >> bit) & 1u) << (2u * bit + 1u);
    }
    return size_t(square) * side * side + m;
}

void check_case(uint32_t w, uint32_t h, size_t elem_bytes, size_t extra_pitch_bytes) {
    const size_t pitch = size_t(w) * elem_bytes + extra_pitch_bytes;
    std::vector<uint8_t> src(pitch * h, 0xCC);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = src.data() + size_t(y) * pitch + size_t(x) * elem_bytes;
            const uint32_t tag = (y << 16) | x;
            for (size_t b = 0; b < elem_bytes; b++) {
                p[b] = uint8_t((tag >> ((b & 3u) * 8u)) ^ (b * 37u + 11u));
            }
        }
    }

    const size_t out_bytes = size_t(w) * size_t(h) * elem_bytes;
    std::vector<uint8_t> ref(out_bytes, 0xAA);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            std::memcpy(ref.data() + frozen_swizzle_index_ref(x, y, w, h) * elem_bytes,
                        src.data() + size_t(y) * pitch + size_t(x) * elem_bytes, elem_bytes);
        }
    }

    std::vector<uint8_t> got(out_bytes, 0x55);
    radical::gfx::gxm::swizzle_blocks(got.data(), src.data(), w, h, pitch, elem_bytes);

    char label[128];
    std::snprintf(label, sizeof label, "swizzle %ux%u elem=%zu extra_pitch=%zu matches frozen reference", w, h,
                  elem_bytes, extra_pitch_bytes);
    expect(got == ref, label);

    // Exact inverse: unswizzle_blocks restores every element and leaves extra pitch padding untouched.
    std::vector<uint8_t> unswiz(pitch * h, 0xCC);
    radical::gfx::gxm::unswizzle_blocks(unswiz.data(), got.data(), w, h, pitch, elem_bytes);
    std::snprintf(label, sizeof label, "unswizzle %ux%u elem=%zu extra_pitch=%zu round-trips to src", w, h,
                  elem_bytes, extra_pitch_bytes);
    expect(unswiz == src, label);
}

void check_non_pot_safe(uint32_t w, uint32_t h, size_t elem_bytes) {
    // Non-power-of-two inputs (e.g. 6x6 where side=6 < 8 previously overran the 16-element stack buffer)
    // must fall back to the scalar path without overrunning stack or heap buffers.
    const size_t pitch = size_t(w) * elem_bytes;
    std::vector<uint8_t> src(pitch * h, 0x3C);
    size_t max_idx = 0;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            max_idx = std::max(max_idx, frozen_swizzle_index_ref(x, y, w, h));
    const size_t buf_elems = max_idx + 1;
    std::vector<uint8_t> ref(buf_elems * elem_bytes, 0xAA);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = src.data() + size_t(y) * pitch + size_t(x) * elem_bytes;
            const uint32_t tag = (y << 16) | x;
            for (size_t b = 0; b < elem_bytes; b++) p[b] = uint8_t((tag >> ((b & 3u) * 8u)) ^ (b * 19u + 7u));
            std::memcpy(ref.data() + frozen_swizzle_index_ref(x, y, w, h) * elem_bytes, p, elem_bytes);
        }
    }
    std::vector<uint8_t> got(buf_elems * elem_bytes, 0xAA);
    radical::gfx::gxm::swizzle_blocks(got.data(), src.data(), w, h, pitch, elem_bytes);
    char label[128];
    std::snprintf(label, sizeof label, "non-POT swizzle %ux%u elem=%zu falls back cleanly", w, h, elem_bytes);
    expect(got == ref, label);

    // Non-POT swizzle_index_ref is not injective when w != h, so check unswizzle_blocks against the scalar reference.
    std::vector<uint8_t> unswiz_ref(pitch * h, 0xEE);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            std::memcpy(unswiz_ref.data() + size_t(y) * pitch + size_t(x) * elem_bytes,
                        got.data() + frozen_swizzle_index_ref(x, y, w, h) * elem_bytes, elem_bytes);
    std::vector<uint8_t> unswiz(pitch * h, 0xEE);
    radical::gfx::gxm::unswizzle_blocks(unswiz.data(), got.data(), w, h, pitch, elem_bytes);
    std::snprintf(label, sizeof label, "non-POT unswizzle %ux%u elem=%zu falls back cleanly", w, h, elem_bytes);
    expect(unswiz == unswiz_ref, label);
}

}  // namespace

RADICAL_TEST_MAIN() {
    const uint32_t sizes[][2] = {
        {1, 1},     {1, 2},     {2, 1},     {2, 2},     {4, 4},     {4, 16},    {16, 4},
        {8, 8},     {8, 32},    {32, 8},    {16, 16},   {32, 16},   {16, 32},   {64, 64},
        {128, 64},  {64, 128},  {256, 256}, {512, 256}, {256, 512}, {512, 512},
        // Aspect ratios over 4:1 (8:1, 16:1, 32:1)
        {1, 16},    {16, 1},    {2, 32},    {32, 2},    {4, 32},    {32, 4},
        {8, 64},    {64, 8},    {16, 128},  {128, 16},  {8, 256},   {256, 8},
    };
    const size_t elems[] = {8, 16, 4, 2, 1};
    for (size_t elem : elems) {
        for (const auto& s : sizes) {
            check_case(s[0], s[1], elem, 0);
            if (s[0] <= 64 && s[1] <= 64) check_case(s[0], s[1], elem, elem * 3);
        }
    }
    // Common Vita texture dimensions: 1024x32 RGBA8 LUT, 1024x1024 A8/BC1/BC3.
    check_case(1024, 32, 4, 0);
    check_case(1024, 1024, 1, 0);
    check_case(1024, 1024, 8, 0);
    check_case(1024, 1024, 16, 0);
    // Non-power-of-two guard (6x6 previously overran the 16-element small-square stack buffer).
    for (size_t elem : {size_t(8), size_t(16)}) {
        check_non_pot_safe(6, 6, elem);
        check_non_pot_safe(6, 12, elem);
        check_non_pot_safe(12, 6, elem);
        check_non_pot_safe(3, 5, elem);
    }
    return radical::test::summary("gxm_swizzle");
}
