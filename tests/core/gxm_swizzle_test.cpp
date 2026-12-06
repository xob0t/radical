// Unit tests for GXM tiled Morton block swizzler (runtime/gfx/gxm/gxm_swizzle.h).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gfx/gxm/gxm_swizzle.h"
#include "test_assert.h"

namespace {

using radical::test::expect;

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
            std::memcpy(ref.data() + radical::gfx::gxm::swizzle_index_ref(x, y, w, h) * elem_bytes,
                        src.data() + size_t(y) * pitch + size_t(x) * elem_bytes, elem_bytes);
        }
    }

    std::vector<uint8_t> got(out_bytes, 0x55);
    radical::gfx::gxm::swizzle_blocks(got.data(), src.data(), w, h, pitch, elem_bytes);

    char label[128];
    std::snprintf(label, sizeof label, "swizzle %ux%u elem=%zu extra_pitch=%zu matches reference", w, h, elem_bytes,
                  extra_pitch_bytes);
    expect(got == ref, label);
}

}  // namespace

int main() {
    const uint32_t sizes[][2] = {
        {1, 1},     {1, 2},     {2, 1},     {2, 2},     {4, 4},     {4, 16},    {16, 4},    {8, 8},
        {8, 32},    {32, 8},    {16, 16},   {32, 16},   {16, 32},   {64, 64},   {128, 64},  {64, 128},
        {256, 256}, {512, 256}, {256, 512}, {512, 512},
    };
    const size_t elems[] = {4, 8, 16, 2};
    for (size_t elem : elems) {
        for (const auto& s : sizes) {
            check_case(s[0], s[1], elem, 0);
            if (s[0] <= 64 && s[1] <= 64) check_case(s[0], s[1], elem, elem * 3);
        }
    }
    return radical::test::summary("gxm_swizzle");
}
