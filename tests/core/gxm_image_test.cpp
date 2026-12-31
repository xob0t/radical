// Unit tests for a swizzled texture's memory image made ahead of its upload (runtime/gfx/gxm/gxm_image.h): the same
// bytes update_texture writes level by level (gxm_swizzle.h at gxm_mips.h's offsets).
#include <cstdint>
#include <cstdio>
#include <vector>

#include "gfx/gxm/gxm_image.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using radical::test::expect;
namespace gxm = radical::gfx::gxm;

// What update_texture writes for each level of `chain` into a texture's memory.
std::vector<uint8_t> level_by_level(int w, int h, int mips, bool block, size_t eb, const std::vector<uint8_t>& chain) {
    const int levels = gxm::chain_levels(w, h, mips);
    std::vector<uint8_t> mem(gxm::chain_bytes(w, h, levels, block, eb), 0xcd);
    size_t pos = 0;
    for (int l = 0; l < levels; l++) {
        uint32_t ew, eh;
        gxm::level_elements(w, h, l, block, ew, eh);
        gxm::swizzle_blocks(mem.data() + gxm::level_offset(w, h, l, block, eb), chain.data() + pos, ew, eh,
                            size_t(ew) * eb, eb);
        pos += gxm::level_bytes(w, h, l, block, eb);
    }
    return mem;
}

std::vector<uint8_t> pattern(size_t n) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; i++) v[i] = uint8_t((i * 2654435761u) >> 13);
    return v;
}

void check(int w, int h, int mips, bool block, size_t eb, const char* what) {
    // The pack's chain: every level it has (at most to 1x1), tightly packed.
    size_t chain_size = 0;
    for (int l = 0; l < mips; l++) chain_size += gxm::level_bytes(w, h, l, block, eb);
    const std::vector<uint8_t> chain = pattern(chain_size);
    std::vector<uint8_t> image;
    const bool ok = gxm::swizzled_image(w, h, mips, block, eb, chain.data(), chain.size(), image);
    expect(ok, what);
    const std::vector<uint8_t> want = level_by_level(w, h, mips, block, eb, chain);
    expect(ok && image == want, what);

    // Pre-swizzled full chain: GXM levels swizzled + trailing PC levels beyond chain_levels preserved verbatim.
    std::vector<uint8_t> preswizzled = image;
    if (chain.size() > image.size())
        preswizzled.insert(preswizzled.end(), chain.begin() + ptrdiff_t(image.size()), chain.end());

    // write_preswizzled_image copies the exact GXM levels (ignoring trailing PC levels) without re-swizzling.
    std::vector<uint8_t> copied(image.size(), 0xab);
    expect(gxm::write_preswizzled_image(copied.data(), copied.size(), w, h, mips, block, eb, preswizzled.data(),
                                        preswizzled.size()) &&
               copied == want,
           what);

    // unswizzled_chain restores the full linear mip chain including trailing PC levels.
    std::vector<uint8_t> restored;
    expect(gxm::unswizzled_chain(w, h, mips, block, eb, preswizzled.data(), preswizzled.size(), restored) &&
               restored == chain,
           what);
}

}  // namespace

RADICAL_TEST_MAIN() {
    check(4096, 2048, 1, true, 8, "DXT1 4096x2048, one level");
    check(2048, 1024, 12, true, 16, "DXT5 2048x1024, a chain longer than GXM keeps");
    check(1024, 2048, 12, true, 16, "DXT5 1024x2048 portrait, a chain longer than GXM keeps");
    check(64, 64, 7, true, 8, "DXT1 64x64 to 1x1 (levels under a block)");
    check(64, 16, 7, true, 16, "DXT5 64x16 landscape with trailing PC levels");
    check(16, 64, 7, true, 8, "DXT1 16x64 portrait with trailing PC levels");
    check(8, 4, 4, true, 8, "DXT1 8x4 tiny landscape with trailing PC level");
    check(4, 8, 4, true, 16, "DXT5 4x8 tiny portrait with trailing PC level");
    check(4, 4, 3, true, 8, "DXT1 4x4 tiny square to 1x1");
    check(1024, 1024, 11, false, 4, "RGBA8 1024x1024, full chain");
    check(512, 256, 3, false, 2, "RGBA4 512x256, three levels");
    check(8, 2048, 4, false, 1, "A8 8x2048 (tall)");
    check(256, 256, 1, false, 1, "A8 256x256");
    std::vector<uint8_t> out;
    const std::vector<uint8_t> chain = pattern(4096);
    expect(!gxm::swizzled_image(100, 64, 1, false, 4, chain.data(), chain.size(), out), "not a power of two: linear");
    expect(!gxm::swizzled_image(4, 4, 1, false, 4, chain.data(), chain.size(), out), "under 8x8: linear");
    expect(gxm::swizzled_image(4, 4, 1, true, 8, chain.data(), chain.size(), out), "a 4x4 block texture is swizzled");
    expect(!gxm::swizzled_image(64, 64, 1, false, 4, chain.data(), 100, out), "a chain too short is refused");
    expect(!gxm::stored_swizzled(1024, 768, true), "block formats need powers of two");
    expect(!gxm::unswizzled_chain(64, 16, 7, true, 16, chain.data(), 100, out), "short chain refused by unswizzled_chain");
    expect(!gxm::write_unswizzled_chain(const_cast<uint8_t*>(chain.data()), chain.size(), 16, 16, 1, true, 8,
                                        chain.data(), chain.size()),
           "in-place alias refused by write_unswizzled_chain");
    expect(!gxm::write_preswizzled_image(out.data(), 0, 16, 16, 1, true, 8, chain.data(), chain.size()),
           "short dst refused by write_preswizzled_image");
    // Paletted POT P8 staged image: [1024B palette | Morton-swizzled w*h indices].
    {
        const int w = 16, h = 16;
        const size_t pal = 1024;
        const size_t total = gxm::paletted_swizzled_image_bytes(w, h, 1, pal, 1);
        expect(total == pal + size_t(w) * h, "POT P8 staged image bytes");
        const std::vector<uint8_t> src = pattern(total);
        std::vector<uint8_t> dst(total, 0xcd);
        expect(gxm::write_paletted_swizzled_image(dst.data(), dst.size(), w, h, 1, pal, 1, src.data(), src.size()),
               "POT P8 staged image writes");
        expect(std::equal(src.begin(), src.begin() + ptrdiff_t(pal), dst.begin()), "POT P8 staged image keeps palette");
        const std::vector<uint8_t> idx(src.begin() + ptrdiff_t(pal), src.end());
        const std::vector<uint8_t> want = level_by_level(w, h, 1, false, 1, idx);
        expect(std::equal(want.begin(), want.end(), dst.begin() + ptrdiff_t(pal)), "POT P8 staged image swizzles indices");
        expect(gxm::paletted_swizzled_image_bytes(17, 9, 1, pal, 1) == 0, "NPOT P8 has no swizzled image");
        expect(gxm::paletted_swizzled_image_bytes(4, 4, 1, pal, 1) == 0, "small POT P8 (<8) has no swizzled image");
        expect(gxm::paletted_swizzled_image_bytes(16, 16, 2, pal, 1) == 0, "paletted mips!=1 has no swizzled image");
        expect(gxm::paletted_swizzled_image_bytes(16, 16, 1, 64, 0) == 0, "P4 (elem_bytes 0) has no swizzled image");
        expect(!gxm::write_paletted_swizzled_image(dst.data(), dst.size(), w, h, 1, pal, 1, src.data(), total - 1),
               "truncated P8 source is refused");
    }
    return radical::test::summary("gxm_image");
}
