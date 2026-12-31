// render/formats.h: what a texture over the device's size limit reads and keeps. fit_level picks the first mip that
// fits, mip_offset finds where it starts in the serialized chain (none for crunched chains), and decode() of data the
// caller gives up moves block formats into its output instead of copying them (and still expands the others).
#include <cstdio>
#include <vector>

#include "render/formats.h"
#include "test_runner.h"

using namespace radical;
namespace fmt = radical::render::fmt;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

}  // namespace

RADICAL_TEST_MAIN() {
    check(fmt::fit_level(8192, 8192, 4096) == 1, "fit_level: 8192x8192 under 4096 starts at mip 1");
    check(fmt::fit_level(8192, 1024, 4096) == 1, "fit_level: the longer side decides");
    check(fmt::fit_level(4096, 4096, 4096) == 0, "fit_level: a texture at the limit starts at mip 0");
    check(fmt::fit_level(16384, 2, 4096) == 2, "fit_level: 16384x2 under 4096 starts at mip 2");

    check(fmt::mip_offset(fmt::tex::BC7, 8192, 8192, 1) == size_t(8192) * 8192,
          "mip_offset: an 8192x8192 BC7 chain's mip 1 starts after 64 MiB");
    check(fmt::mip_offset(fmt::tex::DXT1, 8, 8, 2) == 32 + 8, "mip_offset: DXT1 8x8 mip 2 after 32 + 8 bytes");
    check(fmt::mip_offset(fmt::tex::RGBA32, 4, 2, 1) == 32, "mip_offset: RGBA32 4x2 mip 1 after 32 bytes");
    check(fmt::mip_offset(28, 8192, 8192, 1) == 0, "mip_offset: a crunched chain can't be entered part way");

    // BC7 8x8 with 2 mips (64 + 16 bytes) and 5 trailing bytes: moved, trimmed to the whole mips.
    {
        std::vector<uint8_t> data(64 + 16 + 5, 7);
        const uint8_t* before = data.data();
        gfx::Format f{};
        std::vector<uint8_t> out;
        const bool ok = fmt::decode(fmt::tex::BC7, 8, 8, 2, std::move(data), f, out);
        check(ok && f == gfx::Format::BC7 && out.size() == 80, "decode(moved BC7): two whole mips, 80 bytes");
        check(ok && out.data() == before, "decode(moved BC7): the input's buffer, not a copy");
    }
    // RGB24 2x1, one mip: expanded to RGBA8 as before.
    {
        std::vector<uint8_t> data = {1, 2, 3, 4, 5, 6};
        gfx::Format f{};
        std::vector<uint8_t> out;
        const bool ok = fmt::decode(fmt::tex::RGB24, 2, 1, 1, std::move(data), f, out);
        const std::vector<uint8_t> want = {1, 2, 3, 255, 4, 5, 6, 255};
        check(ok && f == gfx::Format::RGBA8 && out == want, "decode(moved RGB24): expanded to RGBA8");
    }
    // Too short for one mip: false, as decode() of a pointer.
    {
        std::vector<uint8_t> data(10, 0);
        gfx::Format f{};
        std::vector<uint8_t> out;
        check(!fmt::decode(fmt::tex::BC7, 8, 8, 1, std::move(data), f, out), "decode(moved BC7): short input fails");
    }
    // box_downsample_unorm: 4x4 RGBA8 -> 2x2 -> 1x1, and single-pass steps=2, verifying all 4 channels independently.
    {
        std::vector<uint8_t> img(4 * 4 * 4, 0);
        auto set_px = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            uint8_t* p = img.data() + (size_t(y) * 4u + size_t(x)) * 4u;
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
        };
        // Top-left 2x2: R avg=3, G avg=25, B avg=110, A avg=200
        set_px(0, 0, 0, 10, 100, 170);
        set_px(1, 0, 2, 20, 110, 190);
        set_px(0, 1, 4, 30, 110, 210);
        set_px(1, 1, 6, 40, 120, 230);
        // Other three quadrants: distinct constants per quadrant and channel
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                if (x >= 2 && y < 2) set_px(x, y, 40, 80, 120, 160);
                else if (x < 2 && y >= 2) set_px(x, y, 80, 120, 160, 200);
                else if (x >= 2 && y >= 2) set_px(x, y, 120, 160, 200, 240);
            }
        }
        std::vector<uint8_t> img_direct = img;
        const size_t orig_cap = img.capacity();
        int w = 4, h = 4;
        const bool ok1 = fmt::box_downsample_unorm(img, w, h, 4, 1);
        check(ok1 && w == 2 && h == 2 && img.size() == 16 && img.capacity() >= orig_cap &&
                  img[0] == 3 && img[1] == 25 && img[2] == 110 && img[3] == 200 &&
                  img[4] == 40 && img[5] == 80 && img[6] == 120 && img[7] == 160 &&
                  img[8] == 80 && img[9] == 120 && img[10] == 160 && img[11] == 200 &&
                  img[12] == 120 && img[13] == 160 && img[14] == 200 && img[15] == 240,
              "box_downsample_unorm: 4x4 -> 2x2 averages all 4 channels independently and preserves capacity");
        int w2 = 4, h2 = 4;
        const bool ok_direct = fmt::box_downsample_unorm(img_direct, w2, h2, 4, 2);
        // True 16-pixel average: R=(12+160+320+480)/16=60.75->61, G=(100+320+480+640)/16=96.25->96,
        // B=(440+480+640+800)/16=147.5->148, A=(800+640+800+960)/16=200
        check(ok_direct && w2 == 1 && h2 == 1 && img_direct.size() == 4 &&
                  img_direct[0] == 61 && img_direct[1] == 96 && img_direct[2] == 148 && img_direct[3] == 200,
              "box_downsample_unorm: single-pass steps=2 avoids multi-step rounding drift");
    }
    // Odd dimensions (3x3 -> 1x1 folds all 9 pixels, not just top-left 2x2) and non-square (4x2, 1x4).
    {
        std::vector<uint8_t> odd3(3 * 3, 0);
        odd3[8] = 90;  // bottom-right corner at (2,2) must be included in the 1x1 average (90/9 = 10)
        int w = 3, h = 3;
        check(fmt::box_downsample_unorm(odd3, w, h, 1, 1) && w == 1 && h == 1 && odd3.size() == 1 && odd3[0] == 10,
              "box_downsample_unorm: odd 3x3 A8/R8 folds trailing row and column into 1x1");
        std::vector<uint8_t> strip = {10, 20, 30, 40, 50, 60, 70, 80};  // 1x4 RG8
        w = 1; h = 4;
        check(fmt::box_downsample_unorm(strip, w, h, 2, 1) && w == 1 && h == 2 && strip.size() == 4 &&
                  strip[0] == 20 && strip[1] == 30 && strip[2] == 60 && strip[3] == 70,
              "box_downsample_unorm: 1x4 RG8 -> 1x2 averages vertically");
        // Oversized steps clamps to 1x1 without extra work; steps=0 is a no-op.
        std::vector<uint8_t> keep = strip;
        check(fmt::box_downsample_unorm(strip, w, h, 2, 0) && strip == keep && w == 1 && h == 2,
              "box_downsample_unorm: steps=0 is a no-op");
        check(fmt::box_downsample_unorm(strip, w, h, 2, 10) && w == 1 && h == 1 && strip.size() == 2 &&
                  strip[0] == 40 && strip[1] == 50,
              "box_downsample_unorm: oversized steps clamps cleanly to 1x1");
    }
    // Invalid inputs fail cleanly without mutating width/height.
    {
        std::vector<uint8_t> bad(12, 0);
        int w = 4, h = 4;
        check(!fmt::box_downsample_unorm(bad, w, h, 4, 1) && w == 4 && h == 4,
              "box_downsample_unorm: mismatched buffer size fails cleanly");
        std::vector<uint8_t> okbuf(16, 0);
        w = 2; h = 2;
        check(!fmt::box_downsample_unorm(okbuf, w, h, 3, 1) && !fmt::box_downsample_unorm(okbuf, w, h, 4, -1) &&
                  w == 2 && h == 2,
              "box_downsample_unorm: invalid channels or negative steps fail cleanly");
    }

    std::printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail ? 1 : 0;
}
