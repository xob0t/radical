// Unit tests for GXM's swizzled mip chain layout (runtime/gfx/gxm/gxm_mips.h).
#include <cstdint>
#include <cstdio>

#include "gfx/gxm/gxm_mips.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using radical::test::expect;
namespace gxm = radical::gfx::gxm;

}  // namespace

RADICAL_TEST_MAIN() {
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

    // --- Cubemap layout (SCE_GXM_TEXTURE_CUBE) ---
    // Non-mipmapped cubemaps (levels == 1 -> mipCount = 0 -> mip_count = 0xF) pack on 4-byte face boundaries.
    expect(gxm::cube_face_align(256, 1, false, 4) == 4, "non-mipmapped RGBA8 cube aligns faces to 4B");
    expect(gxm::cube_face_align(256, 1, true, 8) == 4, "non-mipmapped BC1 cube aligns faces to 4B");
    expect(gxm::cube_face_stride(64, 1, false, 4) == size_t(64) * 64 * 4, "non-mipmapped 64x64 RGBA8 face stride");
    expect(gxm::cube_bytes(64, 1, false, 4) == size_t(6) * 64 * 64 * 4, "non-mipmapped 64x64 RGBA8 total bytes");
    expect(gxm::cube_face_stride(1, 1, false, 1) == 4, "1x1 R8 face stride rounds up to 4B");

    // Mipmapped cubemaps (levels > 1) use 2048-byte face alignment above the SGX543 format thresholds.
    expect(gxm::cube_face_align(32, 6, true, 8) == 2048, "mipmapped 32x32 BC1 uses 2048B face align");
    expect(gxm::cube_face_align(16, 5, true, 8) == 4, "mipmapped 16x16 BC1 stays 4B face align");
    expect(gxm::cube_face_align(32, 6, false, 1) == 2048, "mipmapped 32x32 R8 uses 2048B face align");
    expect(gxm::cube_face_align(16, 5, false, 1) == 4, "mipmapped 16x16 R8 stays 4B face align");
    expect(gxm::cube_face_align(16, 5, false, 4) == 2048, "mipmapped 16x16 RGBA8 uses 2048B face align");
    expect(gxm::cube_face_align(8, 4, false, 4) == 4, "mipmapped 8x8 RGBA8 stays 4B face align");
    expect(gxm::cube_face_align(16, 5, false, 2) == 2048, "mipmapped 16x16 RG8/R16F uses 2048B face align");
    expect(gxm::cube_face_align(8, 4, false, 8) == 2048, "mipmapped 8x8 RGBA16F uses 2048B face align");
    expect(gxm::cube_face_align(4, 3, false, 8) == 4, "mipmapped 4x4 RGBA16F stays 4B face align");

    // Mipmapped cubemap faces reserve the full mip pyramid down to 1x1 even when fewer levels are uploaded.
    const size_t full_64_rgba = gxm::chain_bytes(64, 64, 7, false, 4);  // 64..1 = 21844 bytes -> 22528 aligned to 2048
    expect(full_64_rgba == 21844, "64x64 RGBA8 full pyramid raw size is 21844 bytes");
    expect(gxm::cube_face_stride(64, 7, false, 4) == 22528, "64x64 RGBA8 mipmapped face stride aligns to 2048B");
    expect(gxm::cube_face_stride(64, 3, false, 4) == 22528, "partial mip chain still reserves full pyramid stride");
    expect(gxm::cube_bytes(64, 7, false, 4) == size_t(6) * 22528, "64x64 RGBA8 mipmapped total is 6 * face_stride");
    expect(gxm::cube_level_offset(64, 7, 3, 2, false, 4) ==
               size_t(3) * 22528 + gxm::level_offset(64, 64, 2, false, 4),
           "cube_level_offset places (face, mip) at face * stride + level_offset");

    // BC1 64x64 mipmapped: mips 0..6 are 16x16, 8x8, 4x4, 2x2, 1x1, 1x1, 1x1 blocks * 8B = 2752B -> 4096B aligned.
    const size_t full_64_bc1 = gxm::chain_bytes(64, 64, 7, true, 8);
    expect(full_64_bc1 == (256 + 64 + 16 + 4 + 1 + 1 + 1) * size_t(8), "64x64 BC1 full pyramid raw size");
    expect(gxm::cube_face_stride(64, 7, true, 8) == 4096, "64x64 BC1 mipmapped face stride aligns to 4096B");
    return radical::test::summary("gxm_mips");
}
