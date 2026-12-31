// render/formats.h: what a texture over the device's size limit reads and keeps. fit_level picks the first mip that
// fits, mip_offset finds where it starts in the serialized chain (none for crunched chains), and decode() of data the
// caller gives up moves block formats into its output instead of copying them (and still expands the others).
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <vector>

#include "render/bc_decode.h"
#include "render/formats.h"
#include "test_runner.h"

using namespace radical;
namespace fmt = radical::render::fmt;
namespace bc = radical::render::bc;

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

    // decoded_mip_size: passthrough formats, expand formats, invalid/crunched/overflow rejection.
    {
        check(fmt::decoded_mip_size(fmt::tex::DXT1, 4, 4) == 8, "decoded_mip_size: DXT1 4x4 == 8");
        check(fmt::decoded_mip_size(fmt::tex::DXT1, 5, 5) == 32, "decoded_mip_size: DXT1 5x5 == 32");
        check(fmt::decoded_mip_size(fmt::tex::DXT5, 8, 8) == 64, "decoded_mip_size: DXT5 8x8 == 64");
        check(fmt::decoded_mip_size(fmt::tex::RGBA32, 4, 2) == 32, "decoded_mip_size: RGBA32 4x2 == 32");
        check(fmt::decoded_mip_size(fmt::tex::Alpha8, 7, 5) == 35, "decoded_mip_size: Alpha8 7x5 == 35");
        check(fmt::decoded_mip_size(fmt::tex::RGB24, 4, 2) == 32 && fmt::mip_size(fmt::tex::RGB24, 4, 2) == 24,
              "decoded_mip_size: RGB24 expands to RGBA8 (32 bytes vs 24 source bytes)");
        check(fmt::decoded_mip_size(fmt::tex::ARGB32, 4, 2) == 32, "decoded_mip_size: ARGB32 4x2 == 32");
        check(fmt::decoded_mip_size(fmt::tex::RGB565, 4, 2) == 32, "decoded_mip_size: RGB565 4x2 == 32");
        check(fmt::decoded_mip_size(fmt::tex::RGBA4444, 4, 2) == 32, "decoded_mip_size: RGBA4444 4x2 == 32");
        check(fmt::decoded_mip_size(fmt::tex::R16, 4, 2) == 32, "decoded_mip_size: R16 4x2 == 32");
        check(fmt::decoded_mip_size(fmt::tex::RGBA32, 0, 4) == 0 && fmt::decoded_mip_size(fmt::tex::RGBA32, 4, 0) == 0 &&
                  fmt::decoded_mip_size(fmt::tex::RGBA32, -4, 4) == 0,
              "decoded_mip_size: non-positive dimensions return 0");
        check(fmt::decoded_mip_size(28, 8, 8) == 0 && fmt::decoded_mip_size(29, 8, 8) == 0 &&
                  fmt::decoded_mip_size(999, 8, 8) == 0,
              "decoded_mip_size: crunched and unknown formats return 0");
        check(fmt::decoded_mip_size(fmt::tex::RGBAFloat, INT_MAX, INT_MAX) == 0 &&
                  fmt::decoded_mip_size(fmt::tex::RGBAHalf, INT_MAX, INT_MAX) == 0,
              "decoded_mip_size: overflowing dimensions return 0");
    }

    // decode_mip_stream_into: passthrough (DXT5, RGBA32, Alpha8) + multi-chunk expanded (RGB24, ARGB32) + rejections.
    {
        auto verify_into = [](int32_t tf, int w, int h, const char* label) {
            const size_t src_n = fmt::mip_size(tf, w, h);
            const size_t dst_n = fmt::decoded_mip_size(tf, w, h);
            if (src_n == 0 || dst_n == 0 || src_n > (1u << 20)) {
                check(false, label);
                return;
            }
            const uint64_t base_off = 37;
            std::vector<uint8_t> blob(size_t(base_off) + src_n + 19, 0xCC);
            uint8_t* p = blob.data() + size_t(base_off);
            for (size_t i = 0; i < src_n; ++i) p[i] = uint8_t((i * 73u + 19u) & 0xFFu);
            int read_calls = 0;
            fmt::DataReader reader = [&](uint64_t off, void* dst, size_t len) {
                read_calls++;
                if (off > blob.size() || len > blob.size() - off) return false;
                if (len) std::memcpy(dst, blob.data() + off, len);
                return true;
            };
            std::vector<uint8_t> ref;
            const bool ok_ref = fmt::decode_mip_stream(tf, w, h, base_off, reader, ref);
            std::vector<uint8_t> into(dst_n + 8, 0xAA);
            const bool ok_into = fmt::decode_mip_stream_into(tf, w, h, base_off, reader, into.data(), dst_n);
            const bool sentinel_ok = std::all_of(into.begin() + ptrdiff_t(dst_n), into.end(),
                                                 [](uint8_t b) { return b == 0xAA; });
            check(ok_ref && ok_into && ref.size() == dst_n &&
                      std::memcmp(ref.data(), into.data(), dst_n) == 0 && sentinel_ok,
                  label);

            // Undersized buffer & null destination must reject without calling reader.
            read_calls = 0;
            check(!fmt::decode_mip_stream_into(tf, w, h, base_off, reader, into.data(), dst_n - 1) &&
                      !fmt::decode_mip_stream_into(tf, w, h, base_off, reader, nullptr, dst_n) && read_calls == 0,
                  "decode_mip_stream_into: rejects undersized or null destination without reading");
        };
        verify_into(fmt::tex::DXT5, 16, 12, "decode_mip_stream_into: DXT5 passthrough parity");
        verify_into(fmt::tex::RGBA32, 9, 7, "decode_mip_stream_into: RGBA32 passthrough parity");
        verify_into(fmt::tex::Alpha8, 17, 13, "decode_mip_stream_into: Alpha8 passthrough parity");
        // 64x32 = 2048 pixels > 1024-pixel internal chunk to exercise multi-chunk expansion.
        verify_into(fmt::tex::RGB24, 64, 32, "decode_mip_stream_into: RGB24 multi-chunk expand parity");
        verify_into(fmt::tex::ARGB32, 64, 32, "decode_mip_stream_into: ARGB32 multi-chunk expand parity");

        // Overflowing dimensions & reader failure reject cleanly.
        fmt::DataReader fail_reader = [](uint64_t, void*, size_t) { return false; };
        uint8_t tiny[16] = {};
        check(!fmt::decode_mip_stream_into(fmt::tex::RGBAFloat, INT_MAX, INT_MAX, 0, fail_reader, tiny, sizeof tiny),
              "decode_mip_stream_into: rejects overflowing dimensions");
        check(!fmt::decode_mip_stream_into(fmt::tex::RGBA32, 2, 2, 0, fail_reader, tiny, sizeof tiny),
              "decode_mip_stream_into: propagates reader failure");
    }

    // bc::decoded_size & bc::decode_stream_into parity + rejection.
    {
        // 8x8 BC1 (4 blocks = 32 bytes): solid red RGB565 (0xF800) in every block.
        std::vector<uint8_t> blocks(32, 0);
        for (int b = 0; b < 4; ++b) {
            blocks[size_t(b) * 8 + 0] = 0x00;
            blocks[size_t(b) * 8 + 1] = 0xF8;
        }
        bc::BlockReader reader = [&](uint64_t off, void* dst, size_t len) {
            if (off > blocks.size() || len > blocks.size() - off) return false;
            std::memcpy(dst, blocks.data() + off, len);
            return true;
        };
        const size_t full_n = bc::decoded_size(gfx::Format::BC1, 8, 8, 0);
        const size_t half_n = bc::decoded_size(gfx::Format::BC1, 8, 8, 1);
        check(full_n == 8u * 8u * 4u && half_n == 4u * 4u * 4u, "bc::decoded_size: full and shifted sizes");
        std::vector<uint8_t> ref_full, ref_half;
        std::vector<uint8_t> into_full(full_n, 0), into_half(half_n, 0);
        check(bc::decode_stream(gfx::Format::BC1, 8, 8, blocks.size(), reader, ref_full, 0) &&
                  bc::decode_stream_into(gfx::Format::BC1, 8, 8, blocks.size(), reader, into_full.data(),
                                         into_full.size(), 0) &&
                  ref_full == into_full,
              "bc::decode_stream_into: shift=0 exact parity");
        check(bc::decode_stream(gfx::Format::BC1, 8, 8, blocks.size(), reader, ref_half, 1) &&
                  bc::decode_stream_into(gfx::Format::BC1, 8, 8, blocks.size(), reader, into_half.data(),
                                         into_half.size(), 1) &&
                  ref_half == into_half,
              "bc::decode_stream_into: shift=1 exact parity");
        check(!bc::decode_stream_into(gfx::Format::BC1, 8, 8, blocks.size(), reader, into_full.data(), full_n - 1, 0) &&
                  !bc::decode_stream_into(gfx::Format::BC1, 8, 8, blocks.size(), reader, nullptr, full_n, 0),
              "bc::decode_stream_into: rejects undersized or null destination");
    }

    std::printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail ? 1 : 0;
}
