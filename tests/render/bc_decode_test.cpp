// render/bc_decode.h: block formats decoded to RGBA8 on the CPU (the GXM fallback for BC7 and sides that aren't
// powers of two): sizes that aren't multiples of 4, BC1, BC4, BC5 and a BC7 mode 6 block, and short input.
#include <cstdio>
#include <cstring>
#include <vector>

#include "render/bc_decode.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

bool all_texels(const std::vector<uint8_t>& px, int r, int g, int b, int a) {
    for (size_t i = 0; i + 3 < px.size(); i += 4)
        if (px[i] != r || px[i + 1] != g || px[i + 2] != b || px[i + 3] != a) return false;
    return !px.empty();
}

void set_bits(uint8_t* block, int first, int count) {
    for (int i = first; i < first + count; i++) block[i / 8] |= uint8_t(1u << (i % 8));
}

}  // namespace

RADICAL_TEST_MAIN() {
    std::vector<uint8_t> out;

    // BC1: colour 0 pure red (565 0xF800), colour 1 blue, every index 0. A 5x3 image takes 2x1 blocks.
    {
        const uint8_t block[8] = {0x00, 0xF8, 0x1F, 0x00, 0, 0, 0, 0};
        std::vector<uint8_t> blocks;
        for (int i = 0; i < 2; i++) blocks.insert(blocks.end(), block, block + 8);
        const bool ok = render::bc::decode(gfx::Format::BC1, 5, 3, blocks.data(), blocks.size(), out);
        check(ok && out.size() == 5 * 3 * 4 && all_texels(out, 255, 0, 0, 255), "BC1 5x3: every texel red, opaque");
        check(!render::bc::decode(gfx::Format::BC1, 5, 3, blocks.data(), blocks.size() - 1, out) && out.empty(),
              "BC1 with a byte short is refused");
    }
    // BC4: both endpoints 200, so every texel is 200 in red.
    {
        const uint8_t block[8] = {200, 200, 0, 0, 0, 0, 0, 0};
        const bool ok = render::bc::decode(gfx::Format::BC4, 4, 4, block, 8, out);
        check(ok && all_texels(out, 200, 0, 0, 255), "BC4: (r, 0, 0, 255)");
    }
    // BC5: red endpoints 10, green endpoints 250.
    {
        uint8_t block[16] = {};
        block[0] = block[1] = 10;
        block[8] = block[9] = 250;
        const bool ok = render::bc::decode(gfx::Format::BC5, 4, 4, block, 16, out);
        check(ok && all_texels(out, 10, 250, 0, 255), "BC5: (r, g, 0, 255)");
    }
    // BC7 mode 6: R0, R1, A0, A1 all ones, G and B zero, both p-bits set: (255, 1, 1, 255) everywhere. 7x7 texels.
    {
        uint8_t block[16] = {};
        block[0] = 0x40;          // mode 6
        set_bits(block, 7, 14);   // R0, R1
        set_bits(block, 49, 14);  // A0, A1
        set_bits(block, 63, 2);   // P0, P1
        std::vector<uint8_t> blocks;
        for (int i = 0; i < 4; i++) blocks.insert(blocks.end(), block, block + 16);
        const bool ok = render::bc::decode(gfx::Format::BC7, 7, 7, blocks.data(), blocks.size(), out);
        check(ok && out.size() == 7 * 7 * 4 && all_texels(out, 255, 1, 1, 255), "BC7 mode 6, 7x7");
    }
    // Downscaled on decode: a 16x8 BC1 image, left half red and right half blue (blocks 0-1 red, 2-3 blue in each
    // block row), halved and quartered. Each output texel averages only its own colour, so the halves stay apart.
    {
        const uint8_t red[8] = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0}, blue[8] = {0x1F, 0x00, 0x1F, 0x00, 0, 0, 0, 0};
        std::vector<uint8_t> blocks;
        for (int by = 0; by < 2; by++)
            for (int bx = 0; bx < 4; bx++) blocks.insert(blocks.end(), bx < 2 ? red : blue, (bx < 2 ? red : blue) + 8);
        auto halves = [&](int w, int h) {
            if (out.size() != size_t(w) * h * 4) return false;
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    const uint8_t* p = &out[(size_t(y) * w + x) * 4];
                    const bool left = x < w / 2;
                    if (p[0] != (left ? 255 : 0) || p[1] != 0 || p[2] != (left ? 0 : 255) || p[3] != 255) return false;
                }
            return true;
        };
        bool ok = render::bc::decode(gfx::Format::BC1, 16, 8, blocks.data(), blocks.size(), out, 1);
        check(ok && halves(8, 4), "BC1 16x8 downscaled by 2: 8x4, halves kept");
        ok = render::bc::decode(gfx::Format::BC1, 16, 8, blocks.data(), blocks.size(), out, 2);
        check(ok && halves(4, 2), "BC1 16x8 downscaled by 4: 4x2, halves kept");
        ok = render::bc::decode(gfx::Format::BC1, 16, 8, blocks.data(), blocks.size(), out, 5);
        check(ok && out.size() == 4 && out[0] == 128 && out[2] == 128, "BC1 16x8 downscaled past 1: 1x1, the average");
    }
    const std::vector<uint8_t> texels(64, 0);
    check(!render::bc::decode(gfx::Format::RGBA8, 4, 4, texels.data(), texels.size(), out), "RGBA8 isn't a block format");
    std::printf("%d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
