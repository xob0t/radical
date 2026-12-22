// Fast GXM Morton texture swizzler: pure C++, no VitaSDK headers so it can be unit-tested on PC.
//
// GXM's swizzled layout for a power-of-two image of w x h elements (4x4 BC blocks, or pixels):
// Morton order with y in the even bits and x in the odd bits over squares of side = min(w, h),
// laid out in order along the longer side.
//
// To avoid scattered 8/16-byte writes into uncached write-combining CDRAM, tiles of 8x8 elements
// (or the full square when side < 8) are swizzled in a small stack buffer in L1 cache and copied
// sequentially to dst in strictly increasing Morton order.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace radical::gfx::gxm {

// Reference scalar index (used directly for small/misc checks and verified against the tiled path).
inline size_t swizzle_index_ref(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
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

namespace detail {

// Extracts the even bits (0, 2, 4, 6) of an 8-bit integer into bits (0, 1, 2, 3).
constexpr uint8_t compact_even_byte(uint8_t v) {
    return uint8_t(((v >> 0) & 1u) | (((v >> 2) & 1u) << 1) | (((v >> 4) & 1u) << 2) | (((v >> 6) & 1u) << 3));
}

struct MortonLut {
    uint8_t compact[256]{};
    constexpr MortonLut() {
        for (int i = 0; i < 256; i++) compact[i] = compact_even_byte(uint8_t(i));
    }
};

inline constexpr MortonLut kMortonLut{};

inline uint32_t compact_even(uint32_t v) {
    return uint32_t(kMortonLut.compact[v & 0xffu]) | (uint32_t(kMortonLut.compact[(v >> 8) & 0xffu]) << 4) |
           (uint32_t(kMortonLut.compact[(v >> 16) & 0xffu]) << 8);
}

inline constexpr uint8_t kMortonY8[8] = {0, 1, 4, 5, 16, 17, 20, 21};
inline constexpr uint8_t kMortonX8[8] = {0, 2, 8, 10, 32, 34, 40, 42};

template <size_t ElemBytes>
inline void copy_elem(uint8_t* dst, const uint8_t* src) {
    std::memcpy(dst, src, ElemBytes);
}

template <size_t ElemBytes>
inline void swizzle_tiled_fixed(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h, size_t src_pitch) {
    const uint32_t side = std::min(w, h);
    const uint32_t num_squares = (w > h) ? (w / side) : (h / side);
    const size_t square_elems = size_t(side) * size_t(side);

    if (side >= 8) {
        const uint32_t tiles_per_side = side >> 3;
        const uint32_t num_tiles = tiles_per_side * tiles_per_side;
        alignas(16) uint8_t tile[64 * ElemBytes];
        for (uint32_t sq = 0; sq < num_squares; sq++) {
            const uint32_t ox = (w > h) ? (sq * side) : 0;
            const uint32_t oy = (w > h) ? 0 : (sq * side);
            uint8_t* dst_sq = dst + size_t(sq) * square_elems * ElemBytes;
            for (uint32_t tm = 0; tm < num_tiles; tm++) {
                const uint32_t ty = compact_even(tm) << 3;
                const uint32_t tx = compact_even(tm >> 1) << 3;
                const uint8_t* src_tile = src + size_t(oy + ty) * src_pitch + size_t(ox + tx) * ElemBytes;
                for (uint32_t y = 0; y < 8; y++) {
                    const uint32_t my = kMortonY8[y];
                    const uint8_t* srow = src_tile + size_t(y) * src_pitch;
                    for (uint32_t x = 0; x < 8; x++) {
                        copy_elem<ElemBytes>(tile + size_t(my | kMortonX8[x]) * ElemBytes, srow + size_t(x) * ElemBytes);
                    }
                }
                std::memcpy(dst_sq + size_t(tm) * (64 * ElemBytes), tile, 64 * ElemBytes);
            }
        }
        return;
    }

    // Small squares (side is 1, 2, or 4): stage each square in cache, then write sequentially to dst.
    alignas(16) uint8_t sq_buf[16 * ElemBytes];
    for (uint32_t sq = 0; sq < num_squares; sq++) {
        const uint32_t ox = (w > h) ? (sq * side) : 0;
        const uint32_t oy = (w > h) ? 0 : (sq * side);
        const uint8_t* src_sq = src + size_t(oy) * src_pitch + size_t(ox) * ElemBytes;
        for (uint32_t y = 0; y < side; y++) {
            const uint32_t my = kMortonY8[y];
            const uint8_t* srow = src_sq + size_t(y) * src_pitch;
            for (uint32_t x = 0; x < side; x++) {
                copy_elem<ElemBytes>(sq_buf + size_t(my | kMortonX8[x]) * ElemBytes, srow + size_t(x) * ElemBytes);
            }
        }
        std::memcpy(dst + size_t(sq) * square_elems * ElemBytes, sq_buf, square_elems * ElemBytes);
    }
}

template <size_t ElemBytes>
inline void unswizzle_tiled_fixed(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h, size_t dst_pitch) {
    const uint32_t side = std::min(w, h);
    const uint32_t num_squares = (w > h) ? (w / side) : (h / side);
    const size_t square_elems = size_t(side) * size_t(side);

    if (side >= 8) {
        const uint32_t tiles_per_side = side >> 3;
        const uint32_t num_tiles = tiles_per_side * tiles_per_side;
        for (uint32_t sq = 0; sq < num_squares; sq++) {
            const uint32_t ox = (w > h) ? (sq * side) : 0;
            const uint32_t oy = (w > h) ? 0 : (sq * side);
            const uint8_t* src_sq = src + size_t(sq) * square_elems * ElemBytes;
            for (uint32_t tm = 0; tm < num_tiles; tm++) {
                const uint32_t ty = compact_even(tm) << 3;
                const uint32_t tx = compact_even(tm >> 1) << 3;
                const uint8_t* src_tile = src_sq + size_t(tm) * (64 * ElemBytes);
                uint8_t* dst_tile = dst + size_t(oy + ty) * dst_pitch + size_t(ox + tx) * ElemBytes;
                for (uint32_t y = 0; y < 8; y++) {
                    const uint32_t my = kMortonY8[y];
                    uint8_t* drow = dst_tile + size_t(y) * dst_pitch;
                    for (uint32_t x = 0; x < 8; x++) {
                        copy_elem<ElemBytes>(drow + size_t(x) * ElemBytes, src_tile + size_t(my | kMortonX8[x]) * ElemBytes);
                    }
                }
            }
        }
        return;
    }

    // Small squares (side is 1, 2, or 4).
    for (uint32_t sq = 0; sq < num_squares; sq++) {
        const uint32_t ox = (w > h) ? (sq * side) : 0;
        const uint32_t oy = (w > h) ? 0 : (sq * side);
        const uint8_t* src_sq = src + size_t(sq) * square_elems * ElemBytes;
        uint8_t* dst_sq = dst + size_t(oy) * dst_pitch + size_t(ox) * ElemBytes;
        for (uint32_t y = 0; y < side; y++) {
            const uint32_t my = kMortonY8[y];
            uint8_t* drow = dst_sq + size_t(y) * dst_pitch;
            for (uint32_t x = 0; x < side; x++) {
                copy_elem<ElemBytes>(drow + size_t(x) * ElemBytes, src_sq + size_t(my | kMortonX8[x]) * ElemBytes);
            }
        }
    }
}

}  // namespace detail

// Swizzles a linear power-of-two array of (w x h) elements of `elem_bytes` each from `src`
// (row pitch `src_pitch` bytes) into `dst` in GXM's Morton layout. Non-power-of-two dimensions
// fall back to the scalar reference path so the tiled stack buffers are never overrun.
inline void swizzle_blocks(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h, size_t src_pitch,
                           size_t elem_bytes) {
    if (!dst || !src || w == 0 || h == 0 || elem_bytes == 0) return;
    const bool pot = (w & (w - 1u)) == 0 && (h & (h - 1u)) == 0;
    if (pot) {
        switch (elem_bytes) {
            case 1:
                detail::swizzle_tiled_fixed<1>(dst, src, w, h, src_pitch);
                return;
            case 2:
                detail::swizzle_tiled_fixed<2>(dst, src, w, h, src_pitch);
                return;
            case 4:
                detail::swizzle_tiled_fixed<4>(dst, src, w, h, src_pitch);
                return;
            case 8:
                detail::swizzle_tiled_fixed<8>(dst, src, w, h, src_pitch);
                return;
            case 16:
                detail::swizzle_tiled_fixed<16>(dst, src, w, h, src_pitch);
                return;
            default:
                break;
        }
    }
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            std::memcpy(dst + swizzle_index_ref(x, y, w, h) * elem_bytes,
                        src + size_t(y) * src_pitch + size_t(x) * elem_bytes, elem_bytes);
}

// Restores a linear (row pitch `dst_pitch` bytes) array of (w x h) elements of `elem_bytes` each from
// GXM's Morton layout in `src` (the exact inverse of swizzle_blocks). `dst` and `src` must not overlap.
inline void unswizzle_blocks(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h, size_t dst_pitch,
                             size_t elem_bytes) {
    if (!dst || !src || w == 0 || h == 0 || elem_bytes == 0) return;
    const bool pot = (w & (w - 1u)) == 0 && (h & (h - 1u)) == 0;
    if (pot) {
        switch (elem_bytes) {
            case 1:
                detail::unswizzle_tiled_fixed<1>(dst, src, w, h, dst_pitch);
                return;
            case 2:
                detail::unswizzle_tiled_fixed<2>(dst, src, w, h, dst_pitch);
                return;
            case 4:
                detail::unswizzle_tiled_fixed<4>(dst, src, w, h, dst_pitch);
                return;
            case 8:
                detail::unswizzle_tiled_fixed<8>(dst, src, w, h, dst_pitch);
                return;
            case 16:
                detail::unswizzle_tiled_fixed<16>(dst, src, w, h, dst_pitch);
                return;
            default:
                break;
        }
    }
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            std::memcpy(dst + size_t(y) * dst_pitch + size_t(x) * elem_bytes,
                        src + swizzle_index_ref(x, y, w, h) * elem_bytes, elem_bytes);
}

}  // namespace radical::gfx::gxm
