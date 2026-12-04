// Unity Crunch v2 (.crn) transcoder to raw BC1/BC3/BC4 blocks for TextureFormat::DXT1Crunched (28)
// and DXT5Crunched (29).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "gfx/device.h"

namespace radical::render::crunch {

// Decodes a Unity Crunch v2 blob (all mip levels, or up to `max_mips`) into contiguous BCn mip
// data in `out`, setting `out_format` (BC1, BC3, or BC4). `expect_width`/`expect_height` are the holding
// texture's declared size (the blob must match them; 0 skips the check). The blob is untrusted: returns false
// on unsupported, corrupt, truncated or oversized data (decoded output is capped at 384 MiB).
bool decode(const uint8_t* data, size_t size, int expect_width, int expect_height, int max_mips,
            gfx::Format& out_format, std::vector<uint8_t>& out);

}  // namespace radical::render::crunch
