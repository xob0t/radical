// Block-compressed texels decoded to RGBA8 on the CPU, for a device that can't sample a texture's block format or
// size (gfx::Device::texture_supported; GXM has no BC7, and its block formats need power-of-two sides). Uses bcdec
// (MIT or the Unlicense).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "gfx/device.h"

namespace radical::render::bc {

// Whether decode() takes the format: BC1, BC3, BC4, BC5, BC7.
bool decodable(gfx::Format f);

// Reads `len` bytes starting at `offset` (relative to the start of the mip's block data) into `dst`.
using BlockReader = std::function<bool(uint64_t offset, void* dst, size_t len)>;

// One mip level of `width` x `height` texels, `size` bytes of 4x4 blocks in rows, into RGBA8 texels (rows top first,
// as the blocks are). BC4 gives (r, 0, 0, 255) and BC5 (r, g, 0, 255), as D3D samples them. With `shift` > 0 the
// result is downscaled on the way, a box filter, to max(1, width >> shift) x max(1, height >> shift): only that much
// is allocated, for a texture over the device's size limit with no smaller mip in its data. False (and `out` empty)
// for another format or too few bytes.
bool decode(gfx::Format f, int width, int height, const uint8_t* blocks, size_t size, std::vector<uint8_t>& out,
            int shift = 0);

// Decoded RGBA8 byte size for `width` x `height` shifted right by `shift`, or 0 on invalid/overflowing arguments.
size_t decoded_size(gfx::Format f, int width, int height, int shift = 0);

// Same as decode(), reading one row of 4x4 blocks at a time through `read_blocks` so the compressed blocks are never
// buffered in memory alongside the decoded RGBA8 output.
bool decode_stream(gfx::Format f, int width, int height, size_t size, const BlockReader& read_blocks,
                   std::vector<uint8_t>& out, int shift = 0);

// Same as decode_stream(), writing RGBA8 output directly into caller-owned `dst[0..dst_bytes)` (`dst_bytes` >=
// `decoded_size(f, width, height, shift)`).
bool decode_stream_into(gfx::Format f, int width, int height, size_t size, const BlockReader& read_blocks,
                        uint8_t* dst, size_t dst_bytes, int shift = 0);

}  // namespace radical::render::bc
