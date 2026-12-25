// render/formats.h: what a texture over the device's size limit reads and keeps. fit_level picks the first mip that
// fits, mip_offset finds where it starts in the serialized chain (none for crunched chains), and decode() of data the
// caller gives up moves block formats into its output instead of copying them (and still expands the others).
#include <cstdio>
#include <vector>

#include "render/formats.h"

using namespace radical;
namespace fmt = radical::render::fmt;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

}  // namespace

int main() {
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
    // box_downsample_rgba8: 4x4 -> 2x2 -> 1x1 averages 2x2 quads with rounded division.
    {
        std::vector<uint8_t> img(4 * 4 * 4, 0);
        auto set_px = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            uint8_t* p = img.data() + (size_t(y) * 4u + size_t(x)) * 4u;
            p[0] = r; p[1] = g; p[2] = b; p[3] = a;
        };
        // Top-left 2x2: average of (0, 2, 4, 6) = 3; alpha 255
        set_px(0, 0, 0, 10, 20, 255);
        set_px(1, 0, 2, 10, 20, 255);
        set_px(0, 1, 4, 10, 20, 255);
        set_px(1, 1, 6, 10, 20, 255);
        // Remaining pixels: (100, 100, 100, 255)
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x)
                if (x >= 2 || y >= 2) set_px(x, y, 100, 100, 100, 255);
        int w = 4, h = 4;
        const bool ok1 = fmt::box_downsample_rgba8(img, w, h, 1);
        check(ok1 && w == 2 && h == 2 && img.size() == 16 &&
                  img[0] == 3 && img[1] == 10 && img[2] == 20 && img[3] == 255 &&
                  img[4] == 100 && img[8] == 100 && img[12] == 100,
              "box_downsample_rgba8: 4x4 -> 2x2 averages each 2x2 block");
        const bool ok2 = fmt::box_downsample_rgba8(img, w, h, 1);
        // (3 + 100 + 100 + 100 + 2) / 4 = 76
        check(ok2 && w == 1 && h == 1 && img.size() == 4 && img[0] == 76 && img[3] == 255,
              "box_downsample_rgba8: 2x2 -> 1x1 averages to single texel");
    }
    // box_downsample_rgba8: rejects mismatched buffer size without mutating dimensions.
    {
        std::vector<uint8_t> bad(12, 0);
        int w = 4, h = 4;
        check(!fmt::box_downsample_rgba8(bad, w, h, 1) && w == 4 && h == 4,
              "box_downsample_rgba8: mismatched buffer size fails cleanly");
    }

    std::printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail ? 1 : 0;
}
