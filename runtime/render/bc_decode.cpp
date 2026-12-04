#include "render/bc_decode.h"

#include <algorithm>
#include <cstring>

#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#include "bcdec.h"

namespace radical::render::bc {

bool decodable(gfx::Format f) {
    return f == gfx::Format::BC1 || f == gfx::Format::BC3 || f == gfx::Format::BC4 || f == gfx::Format::BC5 ||
           f == gfx::Format::BC7;
}

bool decode(gfx::Format f, int width, int height, const uint8_t* blocks, size_t size, std::vector<uint8_t>& out) {
    out.clear();
    if (!decodable(f) || width <= 0 || height <= 0) return false;
    const int bw = (width + 3) / 4, bh = (height + 3) / 4;
    const size_t block_bytes = (f == gfx::Format::BC1 || f == gfx::Format::BC4) ? 8 : 16;
    if (size < size_t(bw) * size_t(bh) * block_bytes) return false;
    out.assign(size_t(width) * size_t(height) * 4, 0);
    uint8_t rgba[4 * 4 * 4];
    uint8_t r[4 * 4], rg[4 * 4 * 2];
    for (int by = 0; by < bh; by++)
        for (int bx = 0; bx < bw; bx++) {
            const uint8_t* b = blocks + (size_t(by) * bw + bx) * block_bytes;
            switch (f) {
                case gfx::Format::BC1: bcdec_bc1(b, rgba, 16); break;
                case gfx::Format::BC3: bcdec_bc3(b, rgba, 16); break;
                case gfx::Format::BC7: bcdec_bc7(b, rgba, 16); break;
                case gfx::Format::BC4:
                    bcdec_bc4(b, r, 4);
                    for (int i = 0; i < 16; i++) rgba[i * 4] = r[i], rgba[i * 4 + 1] = 0, rgba[i * 4 + 2] = 0, rgba[i * 4 + 3] = 255;
                    break;
                default:  // BC5
                    bcdec_bc5(b, rg, 8);
                    for (int i = 0; i < 16; i++)
                        rgba[i * 4] = rg[i * 2], rgba[i * 4 + 1] = rg[i * 2 + 1], rgba[i * 4 + 2] = 0, rgba[i * 4 + 3] = 255;
                    break;
            }
            // The block's texels inside the image (the last row and column of blocks may hang over).
            const int x0 = bx * 4, y0 = by * 4;
            const int cw = std::min(4, width - x0), ch = std::min(4, height - y0);
            for (int y = 0; y < ch; y++)
                std::memcpy(&out[(size_t(y0 + y) * width + x0) * 4], &rgba[y * 16], size_t(cw) * 4);
        }
    return true;
}

}  // namespace radical::render::bc
