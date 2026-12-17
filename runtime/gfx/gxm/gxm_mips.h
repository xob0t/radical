// GXM's mip chain layout for swizzled textures. Pure C++, no VitaSDK headers, so host unit tests check it.
//
// A swizzled texture's levels follow each other in memory without padding, largest first. Each level is its own
// power-of-two size (in 4x4 blocks for the block formats, rounded up to one whole block) in the Morton order
// gxm_swizzle.h writes. The chain ends where the shorter side reaches 1: a 1024x512 texture has at most 10 levels,
// where Unity's chain (and D3D's) goes on to 1x1 with 11. GXM samples only the levels it has, so the last ones of a
// longer chain are left out. (Vita3K walks the same layout: renderer/src/texture/cache.cpp, texture_source_size.)
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace radical::gfx::gxm {

// The levels a w x h swizzled texture can hold, of `wanted` (at least 1).
inline int chain_levels(int w, int h, int wanted) {
    int shorter = std::max(1, std::min(w, h));
    int most = 0;
    while (shorter) {
        most++;
        shorter >>= 1;
    }
    return std::clamp(wanted, 1, most);
}

// Level `level`'s size in elements: 4x4 blocks for a block format, else pixels.
inline void level_elements(int w, int h, int level, bool block, uint32_t& ew, uint32_t& eh) {
    const uint32_t lw = uint32_t(std::max(1, w >> level)), lh = uint32_t(std::max(1, h >> level));
    ew = block ? (lw + 3) / 4 : lw;
    eh = block ? (lh + 3) / 4 : lh;
}

// Bytes of level `level`; `element_bytes` is a block's bytes for a block format, a pixel's otherwise.
inline size_t level_bytes(int w, int h, int level, bool block, size_t element_bytes) {
    uint32_t ew, eh;
    level_elements(w, h, level, block, ew, eh);
    return size_t(ew) * eh * element_bytes;
}

// Where level `level` starts.
inline size_t level_offset(int w, int h, int level, bool block, size_t element_bytes) {
    size_t off = 0;
    for (int l = 0; l < level; l++) off += level_bytes(w, h, l, block, element_bytes);
    return off;
}

// Bytes of the first `levels` levels.
inline size_t chain_bytes(int w, int h, int levels, bool block, size_t element_bytes) {
    return level_offset(w, h, levels, block, element_bytes);
}

// Cubemap face alignment for SCE_GXM_TEXTURE_CUBE (PowerVR SGX543 / Vita3K texture_source_size).
// A non-mipmapped cubemap (levels <= 1, passed to sceGxmTextureInitCube with mipCount = 0 so
// mip_count == 0xF) packs faces on 4-byte boundaries. A mipmapped cubemap (levels > 1, mipCount =
// levels so mip_count != 0xF) aligns each face's full mip pyramid to 2048 bytes once the face is
// large enough for its format.
inline size_t cube_face_align(int side, int levels, bool block, size_t element_bytes) {
    if (levels <= 1) return 4;
    const bool cond1 = side >= 32 && (block || element_bytes <= 1);
    const bool cond2 = side >= 16 && !block && (element_bytes == 2 || element_bytes == 4);
    const bool cond3 = side >= 8 && !block && element_bytes == 8;
    return (cond1 || cond2 || cond3) ? size_t(2048) : size_t(4);
}

// Byte stride between consecutive cubemap faces (+X, -X, +Y, -Y, +Z, -Z).
// Mipmapped cubemaps reserve space for the full mip pyramid down to 1x1 even when fewer levels are
// uploaded (SGX543 addresses faces using the full pyramid size).
inline size_t cube_face_stride(int side, int levels, bool block, size_t element_bytes) {
    const int layout_levels = levels > 1 ? chain_levels(side, side, 32) : 1;
    const size_t raw = chain_bytes(side, side, layout_levels, block, element_bytes);
    const size_t align = cube_face_align(side, levels, block, element_bytes);
    return (raw + align - 1) & ~(align - 1);
}

// Total bytes for all 6 faces of a square power-of-two cubemap.
inline size_t cube_bytes(int side, int levels, bool block, size_t element_bytes) {
    return size_t(6) * cube_face_stride(side, levels, block, element_bytes);
}

// Byte offset of (face, mip) within a cubemap's GPU memory buffer.
inline size_t cube_level_offset(int side, int levels, int face, int mip, bool block, size_t element_bytes) {
    return size_t(face) * cube_face_stride(side, levels, block, element_bytes) +
           level_offset(side, side, mip, block, element_bytes);
}

}  // namespace radical::gfx::gxm
