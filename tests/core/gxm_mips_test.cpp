// Unit tests for GXM's swizzled mip chain layout (runtime/gfx/gxm/gxm_mips.h).
#include <cstdint>
#include <cstdio>

#include "gfx/gxm/gxm_mips.h"
#include "test_assert.h"

namespace {

using radical::test::expect;
namespace gxm = radical::gfx::gxm;

}  // namespace

int main() {
    // The chain ends where the shorter side reaches 1 (Vita3K's get_upload_mip: bit_width(min(w, h))).
    expect(gxm::chain_levels(1024, 512, 11) == 10, "1024x512 holds 10 of Unity's 11 levels");
    expect(gxm::chain_levels(1024, 1024, 11) == 11, "1024x1024 holds all 11");
    expect(gxm::chain_levels(256, 256, 1) == 1, "one level asked, one held");
    expect(gxm::chain_levels(256, 256, 0) == 1, "at least one level");
    expect(gxm::chain_levels(8, 2048, 12) == 4, "8x2048 holds 4");
    // RGBA8 1024x512: levels of 512 KiB pixels each a quarter of the one before.
    expect(gxm::level_bytes(1024, 512, 0, false, 4) == size_t(1024) * 512 * 4, "RGBA8 level 0");
    expect(gxm::level_offset(1024, 512, 1, false, 4) == size_t(1024) * 512 * 4, "RGBA8 level 1 follows level 0");
    expect(gxm::level_bytes(1024, 512, 9, false, 4) == size_t(2) * 1 * 4, "RGBA8 last level 2x1");
    // BC3 (16-byte blocks): a level smaller than a block takes one block.
    expect(gxm::level_bytes(64, 64, 0, true, 16) == size_t(16) * 16 * 16, "BC3 64x64: 16x16 blocks");
    expect(gxm::level_bytes(64, 64, 5, true, 16) == 16, "BC3 2x2 level: one block");
    expect(gxm::level_bytes(64, 64, 6, true, 16) == 16, "BC3 1x1 level: one block");
    size_t sum = 0;
    for (int l = 0; l < 7; l++) sum += gxm::level_bytes(64, 64, l, true, 16);
    expect(gxm::chain_bytes(64, 64, 7, true, 16) == sum, "chain bytes sum the levels");
    uint32_t ew = 0, eh = 0;
    gxm::level_elements(2048, 1024, 3, true, ew, eh);
    expect(ew == 64 && eh == 32, "BC 2048x1024 level 3: 64x32 blocks");
    gxm::level_elements(2048, 1024, 3, false, ew, eh);
    expect(ew == 256 && eh == 128, "RGBA 2048x1024 level 3: 256x128 pixels");
    // A full chain adds about a third to level 0.
    const size_t l0 = gxm::level_bytes(2048, 1024, 0, false, 4);
    const size_t all = gxm::chain_bytes(2048, 1024, gxm::chain_levels(2048, 1024, 12), false, 4);
    expect(all > l0 && all - l0 <= l0 / 3 + 64, "a chain adds at most a third");
    return radical::test::summary("gxm_mips");
}
