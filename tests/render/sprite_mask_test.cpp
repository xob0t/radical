// The SpriteMask stencil rules (render/sprite.h): masks with the same sorting range share a stencil bit, and a
// renderer with a mask interaction tests the bits of the ranges that hold its sorting key (back < key <= front).
#include <cstdint>
#include <cstdio>
#include <vector>

#include "render/sprite.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

int64_t key(int32_t layer, int32_t order) { return (int64_t(layer) << 32) + order; }

}  // namespace

int main() {
    std::vector<SpriteMaskRange> ranges;
    const uint8_t a = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120));
    const uint8_t b = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120));
    const uint8_t all = sprite_mask_range_bit(ranges, INT64_MIN, INT64_MAX);
    expect(a == 0x80 && b == a && all == 0x40 && ranges.size() == 2, "the same range shares a bit; a new one takes the next");
    sprite_mask_range_bit(ranges, key(0, 0), key(0, 1));
    sprite_mask_range_bit(ranges, key(0, 1), key(0, 2));
    const uint8_t extra = sprite_mask_range_bit(ranges, key(0, 2), key(0, 3));
    expect(extra == 0x10, "past four ranges, the last bit is shared");

    std::vector<SpriteMaskRange> one;
    sprite_mask_range_bit(one, key(2, 99), key(2, 120));
    gfx::StencilState st;
    expect(sprite_mask_stencil(0, key(2, 100), one, &st) && !st.enabled, "no interaction: no test");
    expect(sprite_mask_stencil(1, key(2, 100), one, &st) && st.enabled && st.read_mask == 0x80 && st.front.comp == 6 &&
               st.write_mask == 0,
           "inside, in range: draws where the bit is set (NotEqual 0), writes nothing");
    expect(sprite_mask_stencil(2, key(2, 120), one, &st) && st.enabled && st.front.comp == 3,
           "outside, at the range's front (included): draws where the bit is clear (Equal 0)");
    expect(!sprite_mask_stencil(1, key(2, 99), one, &st), "inside, at the range's back (excluded): never shows");
    expect(!sprite_mask_stencil(1, key(1, 0), one, &st), "inside, on another layer: never shows");
    expect(sprite_mask_stencil(2, key(1, 0), one, &st) && !st.enabled, "outside, out of every range: shows untested");
    std::vector<SpriteMaskRange> both;
    sprite_mask_range_bit(both, key(2, 99), key(2, 120));
    sprite_mask_range_bit(both, INT64_MIN, INT64_MAX);
    expect(sprite_mask_stencil(1, key(2, 100), both, &st) && st.read_mask == 0xc0, "two ranges holding it: both bits");

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
