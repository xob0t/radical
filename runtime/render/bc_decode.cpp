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

namespace {

// One block's 16 texels as RGBA8, rows of 4.
void decode_block(gfx::Format f, const uint8_t* b, uint8_t rgba[64]) {
    uint8_t r[4 * 4], rg[4 * 4 * 2];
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
}

template <class RowFn>
bool decode_rows(gfx::Format f, int width, int height, size_t size, RowFn&& get_row, std::vector<uint8_t>& out,
                 int shift) {
    out.clear();
    if (!decodable(f) || width <= 0 || height <= 0 || shift < 0 || shift > 30) return false;
    const int bw = (width + 3) / 4, bh = (height + 3) / 4;
    const size_t block_bytes = (f == gfx::Format::BC1 || f == gfx::Format::BC4) ? 8 : 16;
    const size_t row_bytes = size_t(bw) * block_bytes;
    if (size < row_bytes * size_t(bh)) return false;
    uint8_t rgba[4 * 4 * 4];
    if (shift == 0) {
        out.assign(size_t(width) * size_t(height) * 4, 0);
        for (int by = 0; by < bh; by++) {
            const uint8_t* row_blocks = get_row(by, row_bytes);
            if (!row_blocks) {
                out.clear();
                return false;
            }
            for (int bx = 0; bx < bw; bx++) {
                decode_block(f, row_blocks + size_t(bx) * block_bytes, rgba);
                // The block's texels inside the image (the last row and column of blocks may hang over).
                const int x0 = bx * 4, y0 = by * 4;
                const int cw = std::min(4, width - x0), ch = std::min(4, height - y0);
                for (int y = 0; y < ch; y++)
                    std::memcpy(&out[(size_t(y0 + y) * width + x0) * 4], &rgba[y * 16], size_t(cw) * 4);
            }
        }
        return true;
    }
    // Downscaled: one row of blocks at a time into a strip, each texel summed into its output texel; an output row
    // is written once every input row that falls in it has been summed.
    const int ow = std::max(1, width >> shift), oh = std::max(1, height >> shift);
    out.assign(size_t(ow) * size_t(oh) * 4, 0);
    std::vector<uint8_t> strip(size_t(width) * 4 * 4);
    std::vector<uint32_t> sum(size_t(ow) * 4), count(static_cast<size_t>(ow));
    int row = -1;  // the output row being summed
    auto flush = [&]() {
        if (row < 0) return;
        uint8_t* o = &out[size_t(row) * ow * 4];
        for (int x = 0; x < ow; x++)
            for (int c = 0; c < 4; c++) o[x * 4 + c] = count[x] ? uint8_t((sum[size_t(x) * 4 + c] + count[x] / 2) / count[x]) : 0;
        std::fill(sum.begin(), sum.end(), 0u);
        std::fill(count.begin(), count.end(), 0u);
    };
    for (int by = 0; by < bh; by++) {
        const uint8_t* row_blocks = get_row(by, row_bytes);
        if (!row_blocks) {
            out.clear();
            return false;
        }
        const int y0 = by * 4, ch = std::min(4, height - y0);
        for (int bx = 0; bx < bw; bx++) {
            decode_block(f, row_blocks + size_t(bx) * block_bytes, rgba);
            const int x0 = bx * 4, cw = std::min(4, width - x0);
            for (int y = 0; y < ch; y++) std::memcpy(&strip[(size_t(y) * width + x0) * 4], &rgba[y * 16], size_t(cw) * 4);
        }
        for (int y = 0; y < ch; y++) {
            const int oy = std::min((y0 + y) >> shift, oh - 1);
            if (oy != row) {
                flush();
                row = oy;
            }
            const uint8_t* s = &strip[size_t(y) * width * 4];
            for (int x = 0; x < width; x++) {
                const int ox = std::min(x >> shift, ow - 1);
                for (int c = 0; c < 4; c++) sum[size_t(ox) * 4 + c] += s[x * 4 + c];
                count[ox]++;
            }
        }
    }
    flush();
    return true;
}

}  // namespace

bool decode(gfx::Format f, int width, int height, const uint8_t* blocks, size_t size, std::vector<uint8_t>& out,
            int shift) {
    if (!blocks) {
        out.clear();
        return false;
    }
    return decode_rows(
        f, width, height, size,
        [blocks](int by, size_t row_bytes) -> const uint8_t* { return blocks + size_t(by) * row_bytes; },
        out, shift);
}

bool decode_stream(gfx::Format f, int width, int height, size_t size, const BlockReader& read_blocks,
                   std::vector<uint8_t>& out, int shift) {
    if (!read_blocks) {
        out.clear();
        return false;
    }
    std::vector<uint8_t> row_buf;
    return decode_rows(
        f, width, height, size,
        [&](int by, size_t row_bytes) -> const uint8_t* {
            if (row_buf.size() != row_bytes) row_buf.resize(row_bytes);
            return read_blocks(uint64_t(by) * row_bytes, row_buf.data(), row_bytes) ? row_buf.data() : nullptr;
        },
        out, shift);
}

}  // namespace radical::render::bc
