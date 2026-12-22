// A swizzled texture's memory image, made ahead of its upload (gfx::Device::DeviceImageFn). Pure C++, no VitaSDK
// headers, so host unit tests check it against the level-by-level upload (gxm_swizzle.h, gxm_mips.h).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "gfx/gxm/gxm_mips.h"
#include "gfx/gxm/gxm_swizzle.h"

namespace radical::gfx::gxm {

// Whether create_texture stores a texture (not a render target) of w x h swizzled: a block format (whose sides must
// then be powers of two), or power-of-two sides of at least 8.
inline bool stored_swizzled(int w, int h, bool block) {
    const bool pot = w > 0 && h > 0 && (w & (w - 1)) == 0 && (h & (h - 1)) == 0;
    return pot && (block || (w >= 8 && h >= 8));
}

// The bytes of a swizzled w x h texture's memory of `mips` levels (those it holds, chain_levels), or 0 for a texture
// create_texture stores linear.
inline size_t swizzled_image_bytes(int w, int h, int mips, bool block, size_t element_bytes) {
    if (!stored_swizzled(w, h, block) || element_bytes == 0) return 0;
    return chain_bytes(w, h, chain_levels(w, h, mips), block, element_bytes);
}

// The texture memory of a swizzled w x h texture of `mips` levels: `chain` holds mip 0 onward, each level tightly
// packed, `chain_size` bytes. `dst` (swizzled_image_bytes long) gets the levels the texture holds, each in Morton order
// at its level_offset: the bytes update_texture writes level by level. False if the chain is shorter than that.
inline bool write_swizzled_image(uint8_t* dst, size_t dst_size, int w, int h, int mips, bool block,
                                 size_t element_bytes, const uint8_t* chain, size_t chain_size) {
    const size_t bytes = swizzled_image_bytes(w, h, mips, block, element_bytes);
    if (!dst || !chain || bytes == 0 || dst_size < bytes || chain_size < bytes) return false;
    const int levels = chain_levels(w, h, mips);
    size_t pos = 0;
    for (int l = 0; l < levels; l++) {
        uint32_t ew, eh;
        level_elements(w, h, l, block, ew, eh);
        swizzle_blocks(dst + pos, chain + pos, ew, eh, size_t(ew) * element_bytes, element_bytes);
        pos += level_bytes(w, h, l, block, element_bytes);
    }
    return true;
}

inline bool swizzled_image(int w, int h, int mips, bool block, size_t element_bytes, const uint8_t* chain,
                           size_t chain_size, std::vector<uint8_t>& out) {
    out.resize(swizzled_image_bytes(w, h, mips, block, element_bytes));
    return write_swizzled_image(out.data(), out.size(), w, h, mips, block, element_bytes, chain, chain_size);
}

// Copies an already-GXM-swizzled mip chain's GXM levels (the first swizzled_image_bytes bytes, ignoring any trailing
// PC levels beyond chain_levels) into `dst` without re-swizzling.
inline bool write_preswizzled_image(uint8_t* dst, size_t dst_size, int w, int h, int mips, bool block,
                                    size_t element_bytes, const uint8_t* chain, size_t chain_size) {
    const size_t bytes = swizzled_image_bytes(w, h, mips, block, element_bytes);
    if (!dst || !chain || bytes == 0 || dst_size < bytes || chain_size < bytes) return false;
    std::memcpy(dst, chain, bytes);
    return true;
}

// Restores linear row order from a pre-swizzled mip chain of `mips` levels: levels 0..chain_levels-1 are unswizzled
// from Morton order, and any trailing PC levels beyond GXM's shorter-side mip limit are copied verbatim. `dst` and
// `chain` must not overlap.
inline bool write_unswizzled_chain(uint8_t* dst, size_t dst_size, int w, int h, int mips, bool block,
                                   size_t element_bytes, const uint8_t* chain, size_t chain_size) {
    if (!dst || !chain || dst == chain || mips < 1 || !stored_swizzled(w, h, block) || element_bytes == 0)
        return false;
    const size_t total = chain_bytes(w, h, mips, block, element_bytes);
    if (total == 0 || dst_size < total || chain_size < total) return false;
    const int levels = chain_levels(w, h, mips);
    size_t pos = 0;
    for (int l = 0; l < levels; l++) {
        uint32_t ew, eh;
        level_elements(w, h, l, block, ew, eh);
        unswizzle_blocks(dst + pos, chain + pos, ew, eh, size_t(ew) * element_bytes, element_bytes);
        pos += level_bytes(w, h, l, block, element_bytes);
    }
    if (pos < total) std::memcpy(dst + pos, chain + pos, total - pos);
    return true;
}

inline bool unswizzled_chain(int w, int h, int mips, bool block, size_t element_bytes, const uint8_t* chain,
                             size_t chain_size, std::vector<uint8_t>& out) {
    if (mips < 1 || !stored_swizzled(w, h, block) || element_bytes == 0) {
        out.clear();
        return false;
    }
    const size_t total = chain_bytes(w, h, mips, block, element_bytes);
    if (total == 0 || chain_size < total) {
        out.clear();
        return false;
    }
    out.resize(total);
    return write_unswizzled_chain(out.data(), out.size(), w, h, mips, block, element_bytes, chain, chain_size);
}

// A single-mip swizzled paletted texture's memory image: [palette_bytes | swizzled w x h index bytes].
// Returns 0 when the texture is stored linear (NPOT, < 8x8, mips != 1, or element_bytes == 0 such as P4).
inline size_t paletted_swizzled_image_bytes(int w, int h, int mips, size_t palette_bytes, size_t element_bytes) {
    if (mips != 1 || palette_bytes == 0 || element_bytes == 0 || !stored_swizzled(w, h, false)) return 0;
    return palette_bytes + swizzled_image_bytes(w, h, 1, false, element_bytes);
}

inline bool write_paletted_swizzled_image(uint8_t* dst, size_t dst_size, int w, int h, int mips, size_t palette_bytes,
                                          size_t element_bytes, const uint8_t* src, size_t src_size) {
    const size_t total = paletted_swizzled_image_bytes(w, h, mips, palette_bytes, element_bytes);
    if (!dst || !src || total == 0 || dst_size < total || src_size < total) return false;
    std::memcpy(dst, src, palette_bytes);
    return write_swizzled_image(dst + palette_bytes, dst_size - palette_bytes, w, h, 1, false, element_bytes,
                                src + palette_bytes, src_size - palette_bytes);
}

}  // namespace radical::gfx::gxm
