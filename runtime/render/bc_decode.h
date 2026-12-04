// Block-compressed texels decoded to RGBA8 on the CPU, for a device that can't sample a texture's block format or
// size (gfx::Device::texture_supported; GXM has no BC7, and its block formats need power-of-two sides). Uses bcdec
// (MIT or the Unlicense).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "gfx/device.h"

namespace radical::render::bc {

// Whether decode() takes the format: BC1, BC3, BC4, BC5, BC7.
bool decodable(gfx::Format f);

// One mip level of `width` x `height` texels, `size` bytes of 4x4 blocks in rows, into RGBA8 texels (rows top first,
// as the blocks are). BC4 gives (r, 0, 0, 255) and BC5 (r, g, 0, 255), as D3D samples them. With `shift` > 0 the
// result is downscaled on the way, a box filter, to max(1, width >> shift) x max(1, height >> shift): only that much
// is allocated, for a texture over the device's size limit with no smaller mip in its data. False (and `out` empty)
// for another format or too few bytes.
bool decode(gfx::Format f, int width, int height, const uint8_t* blocks, size_t size, std::vector<uint8_t>& out,
            int shift = 0);

}  // namespace radical::render::bc
