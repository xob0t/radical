// Font files and glyph rasterization (runtime/text/sfnt.h, raster.h), on fonts built in memory (test_fonts.h):
// - reading: cmap, advances, 'kern', simple, composite and quadratic glyf outlines, CFF charstrings with a local
//   subroutine and a cubic;
// - FreeType's unhinted scale (26.6 rounding) and bitmap box (the control box out to whole pixels);
// - coverage against an independent oracle: every pixel's exact area inside the outline, clipped polygon by polygon,
//   as floor(area * 256) clamped to 255 for clockwise outlines and one less on exact multiples of 1/256 for
//   counter-clockwise ones (FreeType's gray_hline), exactly for axis-aligned edges and within a level for slopes;
// - holes, Mono mode, the synthetic italic shear and bold's widening; glyphs taller than a coverage strip;
// - malformed data refused, not read out of bounds: truncated files, a composite fanning out past the budget, CFF
//   arithmetic overflowing, a box larger than the allowed bitmap (refused before allocating).
// Parity with FreeType itself on real fonts was checked outside the tests (see the PR): four TrueType pixel fonts
// identical glyph for glyph, a CFF font within 3 levels on sloped edges.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

#include "test_assert.h"
#include "test_fonts.h"
#include "text/raster.h"
#include "text/sfnt.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::text;
using radical::test::check;

namespace {

struct V {
    double x, y;
};

// Area of a polygon clipped to the unit pixel [px, px+1] x [py, py+1] (Sutherland-Hodgman).
double clipped_area(const std::vector<V>& poly, double px, double py) {
    std::vector<V> cur = poly;
    auto clip = [&](auto inside, auto cross) {
        std::vector<V> out;
        for (size_t i = 0; i < cur.size(); i++) {
            const V a = cur[i], b = cur[(i + 1) % cur.size()];
            const bool ia = inside(a), ib = inside(b);
            if (ia) out.push_back(a);
            if (ia != ib) out.push_back(cross(a, b));
        }
        cur = out;
    };
    auto at_x = [](V a, V b, double x) { return V{x, a.y + (b.y - a.y) * (x - a.x) / (b.x - a.x)}; };
    auto at_y = [](V a, V b, double y) { return V{a.x + (b.x - a.x) * (y - a.y) / (b.y - a.y), y}; };
    clip([&](V p) { return p.x >= px; }, [&](V a, V b) { return at_x(a, b, px); });
    clip([&](V p) { return p.x <= px + 1; }, [&](V a, V b) { return at_x(a, b, px + 1); });
    clip([&](V p) { return p.y >= py; }, [&](V a, V b) { return at_y(a, b, py); });
    clip([&](V p) { return p.y <= py + 1; }, [&](V a, V b) { return at_y(a, b, py + 1); });
    double a = 0;
    for (size_t i = 0; i < cur.size(); i++) {
        const V p = cur[i], q = cur[(i + 1) % cur.size()];
        a += p.x * q.y - q.x * p.y;
    }
    return a / 2;  // signed: the clip keeps the orientation
}

// The expected bitmap of polygons in font units (each contour with its own orientation), at a pixel size.
std::vector<int> oracle(const std::vector<std::vector<V>>& contours, int size, int left, int top, int w, int h) {
    const int32_t scale = scale_16_16(size, 1000);
    std::vector<std::vector<V>> px;
    for (auto& c : contours) {
        std::vector<V> pc;
        for (V p : c) pc.push_back({to_26_6(float(p.x), scale) / 64.0 - left, top - to_26_6(float(p.y), scale) / 64.0});
        px.push_back(pc);
    }
    std::vector<int> out(size_t(w) * h, 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double a = 0;  // y-down shoelace: clockwise in y-up comes out positive
            for (auto& c : px) a += clipped_area(c, x, y);
            const double v = std::floor(std::fabs(a) * 256.0 + 1e-9);
            int cov;
            if (a >= 0) cov = int(std::min(255.0, v));
            else {  // counter-clockwise: ~floor(-|a| * 256)
                const double f = std::floor(-std::fabs(a) * 256.0 + 1e-9);
                cov = f <= -256 ? 255 : int(-f) - 1;
            }
            out[size_t(y) * w + x] = cov;
        }
    return out;
}

int max_diff(const GlyphBitmap& bm, const std::vector<int>& want) {
    int m = 0;
    for (size_t i = 0; i < want.size() && i < bm.coverage.size(); i++) m = std::max(m, std::abs(int(bm.coverage[i]) - want[i]));
    return m;
}

GlyphBitmap render(const FontFace& f, uint32_t cp, int size, RasterParams p = {}) {
    Path path;
    f.outline(f.glyph_index(cp), path);
    p.pixel_size = size;
    GlyphBitmap bm;
    rasterize(path, f.metrics().units_per_em, p, bm);
    return bm;
}

const std::vector<V> kSquareCw = {{0, 0}, {0, 700}, {500, 700}, {500, 0}};
const std::vector<V> kSquareCcw = {{0, 0}, {500, 0}, {500, 700}, {0, 700}};

}  // namespace

RADICAL_TEST_MAIN() {
    // --- scaling -------------------------------------------------------------------------------------------------
    check(scale_16_16(21, 1000) == 88080, "scale: FT_DivFix(21 * 64, 1000) = %d", scale_16_16(21, 1000));
    check(to_26_6(700, scale_16_16(21, 1000)) == 941, "700 units at 21 px: 941/64 (14.7, rounded), got %d",
          to_26_6(700, scale_16_16(21, 1000)));
    check(to_26_6(-700, scale_16_16(21, 1000)) == -941, "negative coordinates round away from zero");
    check(advance_pixels(600, 21, 1000) == 12.59375f, "unhinted advance: 806/64 px, not rounded (%g)",
          double(advance_pixels(600, 21, 1000)));

    // --- TrueType ------------------------------------------------------------------------------------------------
    auto ttf = FontFace::parse(test_fonts::make_ttf());
    check(ttf != nullptr, "the TrueType font parses");
    if (!ttf) return test::summary("font_raster");
    check(!ttf->is_cff() && ttf->metrics().units_per_em == 1000 && ttf->metrics().ascender == 800 &&
              ttf->metrics().descender == -200,
          "head/hhea metrics");
    check(ttf->glyph_index('A') == 1 && ttf->glyph_index('F') == 6 && ttf->glyph_index(' ') == 7 &&
              ttf->glyph_index('Z') == 0 && ttf->glyph_index(0x1F600) == 0,
          "cmap format 4 lookups, missing characters give 0");
    check(ttf->advance(1) == 600 && ttf->advance(7) == 300, "hmtx advances");
    check(ttf->kerning(1, 2) == -50 && ttf->kerning(2, 1) == 0, "'kern' format 0 pair, ordered");
    {
        Path p;
        check(ttf->outline(7, p) && p.empty(), "the space has no outline");
        check(!ttf->outline(99, p), "a glyph past the font's count is refused");
    }

    // A clockwise square at 21 px: half-pixel right edge (10.5) and a fractional top (14.703125).
    {
        GlyphBitmap bm = render(*ttf, 'A', 21);
        check(bm.left == 0 && bm.top == 15 && bm.width == 11 && bm.height == 15,
              "bitmap box: control box out to whole pixels (left %d top %d %dx%d)", bm.left, bm.top, bm.width,
              bm.height);
        check(max_diff(bm, oracle({kSquareCw}, 21, bm.left, bm.top, bm.width, bm.height)) == 0,
              "clockwise square: exact area, floor(a*256)");
        check(bm.coverage[1 * 11 + 10] == 128, "the half-covered right column is 128 (clockwise), got %d",
              bm.coverage[1 * 11 + 10]);
        check(bm.coverage[0] == 180 && bm.coverage[10] == 90,
              "top row: 0.703125 covered -> 180, its corner 0.3515625 -> 90 (got %d, %d)", bm.coverage[0],
              bm.coverage[10]);
    }
    {
        GlyphBitmap bm = render(*ttf, 'B', 21);
        check(max_diff(bm, oracle({kSquareCcw}, 21, bm.left, bm.top, bm.width, bm.height)) == 0,
              "counter-clockwise square: one less on exact 1/256 multiples");
        check(bm.coverage[1 * 11 + 10] == 127, "the half-covered right column is 127 (counter-clockwise), got %d",
              bm.coverage[1 * 11 + 10]);
    }
    {
        GlyphBitmap bm = render(*ttf, 'C', 21);
        const std::vector<V> hole = {{100, 100}, {400, 100}, {400, 600}, {100, 600}};
        check(max_diff(bm, oracle({kSquareCw, hole}, 21, bm.left, bm.top, bm.width, bm.height)) == 0,
              "a square with a hole (inner contour reversed)");
        check(bm.coverage[7 * 11 + 5] == 0, "inside the hole is empty");
    }
    {
        GlyphBitmap bm = render(*ttf, 'D', 21);
        const int d = max_diff(bm, oracle({{{0, 0}, {250, 700}, {500, 0}}}, 21, bm.left, bm.top, bm.width, bm.height));
        check(d <= 1, "a triangle (sloped edges) within one level of the exact area, max diff %d", d);
    }
    {
        GlyphBitmap a = render(*ttf, 'A', 20), e = render(*ttf, 'E', 20);
        check(e.left == 2 && e.top == 15 && e.width == 10 && e.height == 14 && a.coverage == e.coverage,
              "composite: the component moved by (100, 50) units = (2, 1) px at 20 px");
    }
    {
        GlyphBitmap bm = render(*ttf, 'F', 40);
        // The quadratic's peak is at half the control point's height: 350 units = 14 px at 40 px.
        check(bm.height == 28 && bm.top == 28, "quadratic: the box spans the control point (height %d)", bm.height);
        int peak_row = -1;
        for (int y = 0; y < bm.height && peak_row < 0; y++)
            if (bm.coverage[size_t(y) * bm.width + bm.width / 2] > 0) peak_row = y;
        check(peak_row == 14, "quadratic: ink starts below the curve's peak, 14 px up (row %d)", peak_row);
    }
    {
        RasterParams p;
        p.mode = RasterMode::Mono;
        GlyphBitmap bm = render(*ttf, 'A', 21, p);
        bool binary = true;
        for (uint8_t v : bm.coverage) binary = binary && (v == 0 || v == 255);
        check(binary && bm.coverage[1 * 11 + 10] == 255 && bm.coverage[0] == 255 && bm.coverage[10] == 0,
              "Mono: on where half or more is covered");
    }
    {
        RasterParams p;
        p.oblique = true;
        GlyphBitmap upright = render(*ttf, 'A', 20), slanted = render(*ttf, 'A', 20, p);
        check(slanted.width == upright.width + 3 && slanted.left == 0,
              "italic: sheared right by 0.2126 of the height (14 px -> 3 more columns), width %d", slanted.width);
        RasterParams b;
        b.embolden = true;
        GlyphBitmap bold = render(*ttf, 'A', 20, b);
        check(bold.width == upright.width + embolden_pixels(20) && embolden_pixels(20) == 1,
              "bold: widened by a 24th of the size");
    }

    {
        // Taller than a coverage strip (64 rows): strips join seamlessly.
        GlyphBitmap bm = render(*ttf, 'C', 300);
        check(bm.height == 210 && max_diff(bm, oracle({kSquareCw, {{100, 100}, {400, 100}, {400, 600}, {100, 600}}}, 300,
                                                    bm.left, bm.top, bm.width, bm.height)) == 0,
              "a glyph over several coverage strips is exact (height %d)", bm.height);
        RasterParams small;
        small.max_side = 100;
        GlyphBitmap big = render(*ttf, 'A', 200, small);
        int l, t, w, h;
        Path p;
        ttf->outline(1, p);
        small.pixel_size = 200;
        check(big.width == 0 && big.coverage.empty() && !glyph_box(p, 1000, small, l, t, w, h),
              "a box over max_side is refused before anything is allocated");
        small.pixel_size = 100;
        check(glyph_box(p, 1000, small, l, t, w, h) && w == 50 && h == 70 && t == 70,
              "glyph_box: the box rasterize makes, without rasterizing");
        Path fan;
        check(!ttf->outline(8, fan), "a composite fanning out past the glyph budget is refused");
    }

    // --- CFF -----------------------------------------------------------------------------------------------------
    auto otf = FontFace::parse(test_fonts::make_otf());
    check(otf != nullptr && otf->is_cff(), "the OpenType CFF font parses");
    if (otf) {
        GlyphBitmap a = render(*otf, 'A', 21), b = render(*otf, 'B', 21);
        check(a.width == 11 && a.height == 15 &&
                  max_diff(a, oracle({kSquareCcw}, 21, a.left, a.top, a.width, a.height)) == 0,
              "CFF square through a local subroutine, counter-clockwise (PostScript's way)");
        check(max_diff(b, oracle({kSquareCw}, 21, b.left, b.top, b.width, b.height)) == 0,
              "CFF square drawn clockwise");
        GlyphBitmap c = render(*otf, 'C', 40);
        // The cubic (0,0) (0,700) (500,700) (500,0) peaks at 3/4 of 700 = 525 units = 21 px at 40 px.
        int peak_row = -1;
        for (int y = 0; y < c.height && peak_row < 0; y++)
            if (c.coverage[size_t(y) * c.width + c.width / 2] > 128) peak_row = y;
        check(c.top == 28 && peak_row == 7, "CFF cubic: control box 28 px tall, ink from 21 px up (row %d)", peak_row);
        Path p;
        check(otf->outline(7, p) && p.empty(), "CFF space: endchar only");
        check(!otf->outline(4, p), "CFF charstring arithmetic overflowing to a huge value is refused");
    }

    // --- CFF DICT precision, >16 MiB CID-keyed OTF, INDEX & Private validation -----------------------------------
    {
        // parse_cff_dict preserves exact 32-bit signed integers past float's 2^24 precision limit.
        test_fonts::Buf dict;
        test_fonts::dict_int(dict, 0x01000001);  // first odd int > 2^24
        dict.u8(17);
        test_fonts::dict_int(dict, 0x01447d83);  // exact odd FDArray offset from 22.6 MiB NotoSerifCJKsc
        dict.u8(12), dict.u8(36);
        test_fonts::dict_int(dict, 0x7fffffff);  // INT32_MAX
        dict.u8(12), dict.u8(37);
        test_fonts::dict_int(dict, -1);
        test_fonts::dict_int(dict, int(0x80000000u));  // INT32_MIN
        dict.u8(18);
        // BCD real: -12.5E-3 -> nibbles: e 1 2 a 5 c 3 f
        dict.u8(30), dict.u8(0xe1), dict.u8(0x2a), dict.u8(0x5c), dict.u8(0x3f), dict.u8(21);

        std::vector<detail::CffDictEntry> entries;
        check(detail::parse_cff_dict(dict.b.data(), uint32_t(dict.b.size()), entries) && entries.size() == 5,
              "parse_cff_dict parses 32-bit int and BCD real operands");
        if (entries.size() == 5) {
            check(entries[0].op == 17 && entries[0].args[0] == double(0x01000001u),
                  "parse_cff_dict preserves 0x01000001 exactly (got %.0f)", entries[0].args[0]);
            check(entries[1].op == 1236 && entries[1].args[0] == double(0x01447d83u),
                  "parse_cff_dict preserves 0x01447d83 exactly (got %.0f)", entries[1].args[0]);
            check(entries[2].op == 1237 && entries[2].args[0] == double(0x7fffffffu),
                  "parse_cff_dict preserves 0x7FFFFFFF exactly (got %.0f)", entries[2].args[0]);
            check(entries[3].op == 18 && entries[3].args[0] == -1.0 && entries[3].args[1] == -2147483648.0,
                  "parse_cff_dict preserves negative int32 operands");
            check(entries[4].op == 21 && std::fabs(entries[4].args[0] - (-0.0125)) < 1e-12,
                  "parse_cff_dict decodes BCD real in double");
        }

        // 1-byte (32..246), 2-byte positive (247..250), 2-byte negative (251..254), and 3-byte (28) integer boundaries.
        {
            const uint8_t int_bounds[] = {
                32, 246, 247, 0, 250, 255, 21,           // -107, 107, 108, 1131
                251, 0, 254, 255, 28, 0x80, 0x00, 28, 0x7f, 0xff, 21,  // -108, -1131, -32768, 32767
            };
            entries.clear();
            check(detail::parse_cff_dict(int_bounds, sizeof(int_bounds), entries) && entries.size() == 2 &&
                      entries[0].nargs == 4 && entries[1].nargs == 4 &&
                      entries[0].args[0] == -107.0 && entries[0].args[1] == 107.0 &&
                      entries[0].args[2] == 108.0 && entries[0].args[3] == 1131.0 &&
                      entries[1].args[0] == -108.0 && entries[1].args[1] == -1131.0 &&
                      entries[1].args[2] == -32768.0 && entries[1].args[3] == 32767.0,
                  "parse_cff_dict decodes 1/2/3-byte integer boundary values");
        }

        // Valid edge BCD reals: .5, 5., 0, -0.0, 1E-9999, 1230E-1, 0.001.
        {
            auto check_real = [](const std::vector<uint8_t>& bytes, double want, double tol, const char* label,
                                 bool check_neg_zero = false) {
                std::vector<uint8_t> d = bytes;
                d.push_back(21);
                std::vector<detail::CffDictEntry> e;
                const bool ok = detail::parse_cff_dict(d.data(), uint32_t(d.size()), e) && e.size() == 1 &&
                                e[0].nargs == 1 && std::fabs(e[0].args[0] - want) <= tol &&
                                (!check_neg_zero || std::signbit(e[0].args[0]));
                check(ok, "parse_cff_dict valid BCD real %s", label);
            };
            check_real({30, 0xa5, 0xff}, 0.5, 0.0, ".5");
            check_real({30, 0x5a, 0xff}, 5.0, 0.0, "5.");
            check_real({30, 0x0f}, 0.0, 0.0, "0");
            check_real({30, 0xe0, 0xa0, 0xff}, -0.0, 0.0, "-0.0", true);
            check_real({30, 0x1c, 0x99, 0x99, 0xff}, 0.0, 0.0, "1E-9999");
            check_real({30, 0x12, 0x30, 0xc1, 0xff}, 123.0, 0.0, "1230E-1");
            check_real({30, 0x0a, 0x00, 0x1f}, 0.001, 1e-15, "0.001");
        }

        // Malformed BCD reals are rejected.
        {
            auto check_bad_real = [](const std::vector<uint8_t>& bytes, const char* label) {
                std::vector<detail::CffDictEntry> e;
                check(!detail::parse_cff_dict(bytes.data(), uint32_t(bytes.size()), e),
                      "parse_cff_dict rejects malformed BCD real %s", label);
            };
            check_bad_real({30, 0x12, 0x34}, "unterminated");
            check_bad_real({30, 0x1d, 0xff, 21}, "reserved nibble 0xd");
            check_bad_real({30, 0x1b, 0xff, 21}, "1E");
            check_bad_real({30, 0x1c, 0xff, 21}, "1E-");
            check_bad_real({30, 0xaf, 21}, ".");
            check_bad_real({30, 0xef, 21}, "-");
            check_bad_real({30, 0xea, 0xff, 21}, "-.");
            check_bad_real({30, 0xee, 0x1f, 21}, "--1");
            check_bad_real({30, 0x1a, 0x2a, 0x3f, 21}, "1.2.3");
            check_bad_real({30, 0xff, 21}, "empty 30 0xff");
            check_bad_real({30, 0x1b, 0x99, 0x99, 0xff, 21}, "1E9999 overflow");
            check_bad_real({30, 0x1b, 0xe2, 0xff, 21}, "1E + 0xe + 2");
            check_bad_real({30, 0xb5, 0xff, 21}, "E5");
            check_bad_real({30, 0x1b, 0x2b, 0x3f, 21}, "1E2E3");
            check_bad_real({30, 0x1e, 0xe2, 0xff, 21}, "1--2");
        }

        // cff_dict_u32_in_range guards unsigned casts cleanly.
        uint32_t out_u32 = 0;
        check(detail::cff_dict_u32_in_range(double(0x01447d83u), 0x02000000u, out_u32) && out_u32 == 0x01447d83u,
              "cff_dict_u32_in_range accepts exact odd offset > 2^24");
        check(detail::cff_dict_u32_in_range(double(0x7fffffffu), 0x7fffffffu, out_u32) && out_u32 == 0x7fffffffu,
              "cff_dict_u32_in_range accepts 0x7FFFFFFF");
        check(!detail::cff_dict_u32_in_range(-1.0, 0x7fffffffu, out_u32), "negative offset rejected");
        check(!detail::cff_dict_u32_in_range(-2147483648.0, 0x7fffffffu, out_u32), "INT32_MIN offset rejected");
        check(!detail::cff_dict_u32_in_range(101.0, 100u, out_u32), "out-of-range offset rejected");
        check(!detail::cff_dict_u32_in_range(12.5, 100u, out_u32), "fractional offset rejected");
        check(!detail::cff_dict_u32_in_range(std::numeric_limits<double>::quiet_NaN(), 100u, out_u32), "NaN rejected");
        check(!detail::cff_dict_u32_in_range(std::numeric_limits<double>::infinity(), 100u, out_u32), "+Inf rejected");
        check(!detail::cff_dict_u32_in_range(-std::numeric_limits<double>::infinity(), 100u, out_u32), "-Inf rejected");
    }

    {
        // Synthetic >16 MiB CID-keyed OTF with odd FDArray (0x01447d83) and odd FD Private offsets, using callsubr.
        auto big_cid = FontFace::parse(test_fonts::make_large_cid_otf(0x01447d83u));
        check(big_cid != nullptr && big_cid->is_cff(),
              ">16 MiB CID-keyed OTF with odd FDArray/Private offsets parses");
        if (big_cid) {
            GlyphBitmap a = render(*big_cid, 'A', 21);
            check(a.width == 11 && a.height == 15 &&
                      max_diff(a, oracle({kSquareCcw}, 21, a.left, a.top, a.width, a.height)) == 0,
                  ">16 MiB CID-keyed OTF glyph using callsubr rasterizes cleanly (%dx%d)", a.width, a.height);
            GlyphBitmap b = render(*big_cid, 'B', 21);
            check(b.width == 11 && b.height == 15 &&
                      max_diff(b, oracle({kSquareCw}, 21, b.left, b.top, b.width, b.height)) == 0,
                  "CID FD with absent Private DICT (ps == 0) rasterizes cleanly (%dx%d)", b.width, b.height);
        }
    }

    {
        // Helper to build a minimal valid CFF table with customizable Name INDEX / Top DICT / Private / Subrs.
        auto make_custom_cff = [](std::vector<uint8_t> name_idx, bool include_private, bool corrupt_private,
                                  bool oob_private, bool corrupt_subrs, bool neg_charstrings, bool neg_subrs,
                                  bool dangling_fdarray) {
            test_fonts::Buf square_b;
            test_fonts::cff_num(square_b, 0), test_fonts::cff_num(square_b, 0), square_b.u8(21);
            test_fonts::cff_num(square_b, 0), test_fonts::cff_num(square_b, 700), square_b.u8(5);
            test_fonts::cff_num(square_b, 500), test_fonts::cff_num(square_b, 0), square_b.u8(5);
            test_fonts::cff_num(square_b, 0), test_fonts::cff_num(square_b, -700), square_b.u8(5);
            square_b.u8(14);
            test_fonts::Buf notdef;
            notdef.u8(14);
            const std::vector<uint8_t> cs_idx =
                test_fonts::cff_index({notdef.b, notdef.b, square_b.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b});
            const std::vector<uint8_t> empty = test_fonts::cff_index({});

            test_fonts::Buf priv;
            if (corrupt_private) {
                priv.u8(255);  // invalid DICT opcode
            } else if (neg_subrs) {
                test_fonts::dict_int(priv, -10), priv.u8(19);
            } else if (corrupt_subrs) {
                test_fonts::dict_int(priv, 6), priv.u8(19);  // points right after priv
            } else {
                test_fonts::dict_int(priv, 0), priv.u8(21);
            }

            test_fonts::Buf bad_subrs;
            if (corrupt_subrs) {
                // count = 1, off_size = 1, off(0) = 0 (invalid: must be 1), off(1) = 1
                bad_subrs.u16(1), bad_subrs.u8(1), bad_subrs.u8(0), bad_subrs.u8(1);
            }

            test_fonts::Buf top_probe;
            test_fonts::dict_int(top_probe, 0), top_probe.u8(17);
            if (include_private) test_fonts::dict_int(top_probe, 0), test_fonts::dict_int(top_probe, 0), top_probe.u8(18);
            if (dangling_fdarray) test_fonts::dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(36);
            const size_t top_size = test_fonts::cff_index({top_probe.b}).size();
            const size_t cs_off = 4 + name_idx.size() + top_size + empty.size() + empty.size();
            const size_t priv_off = cs_off + cs_idx.size();

            test_fonts::Buf top;
            test_fonts::dict_int(top, neg_charstrings ? -1 : int(cs_off)), top.u8(17);
            if (include_private) {
                const int ps = oob_private ? int(priv.b.size() + 64) : int(priv.b.size());
                test_fonts::dict_int(top, ps), test_fonts::dict_int(top, int(priv_off)), top.u8(18);
            }
            if (dangling_fdarray) test_fonts::dict_int(top, int(cs_off)), top.u8(12), top.u8(36);

            test_fonts::Buf out;
            out.u8(1), out.u8(0), out.u8(4), out.u8(4);
            out.bytes(name_idx);
            out.bytes(test_fonts::cff_index({top.b}));
            out.bytes(empty);
            out.bytes(empty);
            out.bytes(cs_idx);
            if (include_private) out.bytes(priv.b);
            if (corrupt_subrs) out.bytes(bad_subrs.b);
            return test_fonts::make_otf_from_cff(std::move(out.b));
        };

        const std::vector<uint8_t> good_name = test_fonts::cff_index({{'T'}});

        // Absent optional Private DICT (ps == 0) in non-CID font is still tolerated.
        auto no_priv = FontFace::parse(make_custom_cff(good_name, false, false, false, false, false, false, false));
        check(no_priv != nullptr && no_priv->is_cff(), "CFF font without optional Private DICT parses cleanly");
        if (no_priv) {
            GlyphBitmap b = render(*no_priv, 'B', 21);
            check(max_diff(b, oracle({kSquareCw}, 21, b.left, b.top, b.width, b.height)) == 0,
                  "CFF font without Private DICT renders direct charstrings");
        }

        // cff_read_index() invariant checks via Name INDEX.
        {
            test_fonts::Buf off0_zero;
            off0_zero.u16(1), off0_zero.u8(1), off0_zero.u8(0), off0_zero.u8(2), off0_zero.u8('T');
            check(FontFace::parse(make_custom_cff(off0_zero.b, false, false, false, false, false, false, false)) == nullptr,
                  "cff_read_index rejects off(0) == 0");

            test_fonts::Buf off0_two;
            off0_two.u16(1), off0_two.u8(1), off0_two.u8(2), off0_two.u8(3), off0_two.u8('T'), off0_two.u8('U');
            check(FontFace::parse(make_custom_cff(off0_two.b, false, false, false, false, false, false, false)) == nullptr,
                  "cff_read_index rejects off(0) == 2");

            test_fonts::Buf non_mono;
            non_mono.u16(3), non_mono.u8(1), non_mono.u8(1), non_mono.u8(4), non_mono.u8(2), non_mono.u8(5);
            non_mono.u8('A'), non_mono.u8('B'), non_mono.u8('C'), non_mono.u8('D');
            check(FontFace::parse(make_custom_cff(non_mono.b, false, false, false, false, false, false, false)) == nullptr,
                  "cff_read_index rejects non-monotone offsets");

            test_fonts::Buf oob_idx;
            oob_idx.u16(1), oob_idx.u8(4), oob_idx.u32(1), oob_idx.u32(0xffffffffu), oob_idx.u8('T');
            check(FontFace::parse(make_custom_cff(oob_idx.b, false, false, false, false, false, false, false)) == nullptr,
                  "cff_read_index rejects 0xFFFFFFFF offset without overflow");

            // Exact 1-byte-past-end offset in the last INDEX of the CFF table (CharStrings / Subrs).
            test_fonts::Buf oob_subrs_priv;
            test_fonts::dict_int(oob_subrs_priv, 6), oob_subrs_priv.u8(19);
            test_fonts::Buf notdef;
            notdef.u8(14);
            const std::vector<uint8_t> cs_idx =
                test_fonts::cff_index({notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b});
            const std::vector<uint8_t> empty = test_fonts::cff_index({});
            test_fonts::Buf top_p;
            test_fonts::dict_int(top_p, 0), top_p.u8(17);
            test_fonts::dict_int(top_p, 0), test_fonts::dict_int(top_p, 0), top_p.u8(18);
            const size_t cs_off = 4 + good_name.size() + test_fonts::cff_index({top_p.b}).size() + empty.size() * 2;
            const size_t priv_off = cs_off + cs_idx.size();
            test_fonts::Buf top;
            test_fonts::dict_int(top, int(cs_off)), top.u8(17);
            test_fonts::dict_int(top, int(oob_subrs_priv.b.size())), test_fonts::dict_int(top, int(priv_off)), top.u8(18);
            test_fonts::Buf cff_oob1;
            cff_oob1.u8(1), cff_oob1.u8(0), cff_oob1.u8(4), cff_oob1.u8(4);
            cff_oob1.bytes(good_name);
            cff_oob1.bytes(test_fonts::cff_index({top.b}));
            cff_oob1.bytes(empty);
            cff_oob1.bytes(empty);
            cff_oob1.bytes(cs_idx);
            cff_oob1.bytes(oob_subrs_priv.b);
            // Subrs INDEX at the very end: count=1, off_size=1, off(0)=1, off(1)=3 (needs 2 data bytes, only 1 present).
            cff_oob1.u16(1), cff_oob1.u8(1), cff_oob1.u8(1), cff_oob1.u8(3), cff_oob1.u8(11);
            check(FontFace::parse(test_fonts::make_otf_from_cff(std::move(cff_oob1.b))) == nullptr,
                  "cff_read_index rejects final offset 1 byte past CFF table end");

            test_fonts::Buf bad_offsize;
            bad_offsize.u16(1), bad_offsize.u8(5), bad_offsize.u8(1), bad_offsize.u8(2);
            check(FontFace::parse(make_custom_cff(bad_offsize.b, false, false, false, false, false, false, false)) == nullptr,
                  "cff_read_index rejects off_size outside 1..4");
        }

        // Private / Subrs / Top DICT errors propagate instead of silently succeeding with empty PrivateDicts.
        check(FontFace::parse(make_custom_cff(good_name, true, true, false, false, false, false, false)) == nullptr,
              "corrupt Private DICT fails FontFace::parse instead of silently pushing empty PrivateDict");
        check(FontFace::parse(make_custom_cff(good_name, true, false, true, false, false, false, false)) == nullptr,
              "out-of-bounds Private DICT fails FontFace::parse");
        check(FontFace::parse(make_custom_cff(good_name, true, false, false, true, false, false, false)) == nullptr,
              "corrupt Subrs INDEX in Private DICT fails FontFace::parse");
        check(FontFace::parse(make_custom_cff(good_name, false, false, false, false, true, false, false)) == nullptr,
              "negative CharStrings offset fails FontFace::parse");
        check(FontFace::parse(make_custom_cff(good_name, true, false, false, false, false, true, false)) == nullptr,
              "negative Subrs offset in Private DICT fails FontFace::parse");
        check(FontFace::parse(make_custom_cff(good_name, false, false, false, false, false, false, true)) == nullptr,
              "FDArray without FDSelect fails FontFace::parse");

        // Corrupt FD Private DICT inside a CID-keyed FDArray fails FontFace::parse.
        {
            test_fonts::Buf notdef;
            notdef.u8(14);
            const std::vector<uint8_t> cs_idx =
                test_fonts::cff_index({notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b});
            const std::vector<uint8_t> empty = test_fonts::cff_index({});
            test_fonts::Buf fdselect;
            fdselect.u8(3), fdselect.u16(1), fdselect.u16(0), fdselect.u8(0), fdselect.u16(8);
            test_fonts::Buf fd0_probe;
            test_fonts::dict_int(fd0_probe, 0), test_fonts::dict_int(fd0_probe, 0), fd0_probe.u8(18);
            const size_t fdarray_size = test_fonts::cff_index({fd0_probe.b}).size();
            test_fonts::Buf top_probe;
            test_fonts::dict_int(top_probe, 0), top_probe.u8(17);
            test_fonts::dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(36);
            test_fonts::dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(37);
            const size_t cs_off = 4 + good_name.size() + test_fonts::cff_index({top_probe.b}).size() + empty.size() * 2;
            const size_t fds_off = cs_off + cs_idx.size();
            const size_t fda_off = fds_off + fdselect.b.size();
            const size_t bad_priv_off = fda_off + fdarray_size;

            test_fonts::Buf top;
            test_fonts::dict_int(top, int(cs_off)), top.u8(17);
            test_fonts::dict_int(top, int(fda_off)), top.u8(12), top.u8(36);
            test_fonts::dict_int(top, int(fds_off)), top.u8(12), top.u8(37);
            test_fonts::Buf fd0;
            test_fonts::dict_int(fd0, 1), test_fonts::dict_int(fd0, int(bad_priv_off)), fd0.u8(18);

            test_fonts::Buf out;
            out.u8(1), out.u8(0), out.u8(4), out.u8(4);
            out.bytes(good_name);
            out.bytes(test_fonts::cff_index({top.b}));
            out.bytes(empty);
            out.bytes(empty);
            out.bytes(cs_idx);
            out.bytes(fdselect.b);
            out.bytes(test_fonts::cff_index({fd0.b}));
            out.u8(255);  // corrupt Private DICT byte
            check(FontFace::parse(test_fonts::make_otf_from_cff(std::move(out.b))) == nullptr,
                  "corrupt FD Private DICT inside CID-keyed FDArray fails FontFace::parse");
        }

        // FDSelect Format 0 / Format 3 validation (truncation, n_ranges == 0, first[0] != 0, non-monotone ranges).
        {
            auto make_cid_with_fdselect = [&](const std::vector<uint8_t>& fdselect_bytes) {
                test_fonts::Buf notdef;
                notdef.u8(14);
                const std::vector<uint8_t> cs_idx = test_fonts::cff_index(
                    {notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b, notdef.b});
                const std::vector<uint8_t> empty = test_fonts::cff_index({});
                test_fonts::Buf fd0;
                test_fonts::dict_int(fd0, 0), test_fonts::dict_int(fd0, 0), fd0.u8(18);
                const std::vector<uint8_t> fdarray = test_fonts::cff_index({fd0.b});
                test_fonts::Buf top_probe;
                test_fonts::dict_int(top_probe, 0), top_probe.u8(17);
                test_fonts::dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(36);
                test_fonts::dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(37);
                const size_t cs_off = 4 + good_name.size() + test_fonts::cff_index({top_probe.b}).size() + empty.size() * 2;
                const size_t fda_off = cs_off + cs_idx.size();
                const size_t fds_off = fda_off + fdarray.size();

                test_fonts::Buf top;
                test_fonts::dict_int(top, int(cs_off)), top.u8(17);
                test_fonts::dict_int(top, int(fda_off)), top.u8(12), top.u8(36);
                test_fonts::dict_int(top, int(fds_off)), top.u8(12), top.u8(37);

                test_fonts::Buf out;
                out.u8(1), out.u8(0), out.u8(4), out.u8(4);
                out.bytes(good_name);
                out.bytes(test_fonts::cff_index({top.b}));
                out.bytes(empty);
                out.bytes(empty);
                out.bytes(cs_idx);
                out.bytes(fdarray);
                out.bytes(fdselect_bytes);  // placed at end of CFF so truncation hits cff_len_
                return test_fonts::make_otf_from_cff(std::move(out.b));
            };

            // Valid Format 0 (8 glyphs) and Format 3 (sentinel != num_glyphs_ is allowed).
            check(FontFace::parse(make_cid_with_fdselect({0, 0, 0, 0, 0, 0, 0, 0, 0})) != nullptr,
                  "valid FDSelect Format 0 parses");
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 1, 0, 0, 0, 0, 10})) != nullptr,
                  "valid FDSelect Format 3 with sentinel > num_glyphs parses");

            // Truncated Format 0 (only 7 glyph entries for 8 glyphs).
            check(FontFace::parse(make_cid_with_fdselect({0, 0, 0, 0, 0, 0, 0, 0})) == nullptr,
                  "truncated FDSelect Format 0 is rejected");

            // Truncated Format 3 (header < 5 bytes, and missing sentinel byte).
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 1, 0})) == nullptr,
                  "FDSelect Format 3 shorter than 5 bytes is rejected");
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 1, 0, 0, 0, 0})) == nullptr,
                  "truncated FDSelect Format 3 missing sentinel is rejected");

            // Format 3 with n_ranges == 0 when num_glyphs_ > 0.
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 0, 0, 8})) == nullptr,
                  "FDSelect Format 3 with n_ranges == 0 is rejected");

            // Format 3 with first[0] != 0.
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 1, 0, 1, 0, 0, 8})) == nullptr,
                  "FDSelect Format 3 with first[0] != 0 is rejected");

            // Format 3 with non-monotone ranges (duplicate first, decreasing first, sentinel <= last first).
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 2, 0, 0, 0, 0, 0, 0, 0, 8})) == nullptr,
                  "FDSelect Format 3 with duplicate range first is rejected");
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 2, 0, 0, 0, 0, 4, 0, 0, 2})) == nullptr,
                  "FDSelect Format 3 with sentinel < last first is rejected");
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 2, 0, 0, 0, 0, 4, 0, 0, 4})) == nullptr,
                  "FDSelect Format 3 with sentinel == last first is rejected");
            check(FontFace::parse(make_cid_with_fdselect({3, 0, 3, 0, 0, 0, 0, 5, 0, 0, 3, 0, 0, 8})) == nullptr,
                  "FDSelect Format 3 with decreasing range first is rejected");
        }
    }

    // --- malformed data --------------------------------------------------------------------------------------------
    {
        std::vector<uint8_t> ttf_bytes = test_fonts::make_ttf();
        bool all_safe = true;
        for (size_t cut = 0; cut < ttf_bytes.size(); cut += 7) {
            std::vector<uint8_t> part(ttf_bytes.begin(), ttf_bytes.begin() + long(cut));
            auto f = FontFace::parse(part);
            if (!f) continue;
            for (uint32_t g = 0; g < f->glyph_count(); g++) {
                Path p;
                f->outline(g, p);
                GlyphBitmap bm;
                RasterParams rp;
                rasterize(p, f->metrics().units_per_em, rp, bm);
                all_safe = all_safe && bm.coverage.size() == size_t(bm.width) * bm.height;
            }
        }
        check(all_safe, "truncated fonts parse or are refused without reading out of bounds");
        std::vector<uint8_t> otf_bytes = test_fonts::make_otf();
        bool otf_safe = true;
        for (size_t cut = 0; cut < otf_bytes.size(); cut += 3) {
            std::vector<uint8_t> part(otf_bytes.begin(), otf_bytes.begin() + long(cut));
            auto f = FontFace::parse(part);
            if (!f) continue;
            for (uint32_t g = 0; g < f->glyph_count(); g++) {
                Path p;
                f->outline(g, p);
                GlyphBitmap bm;
                RasterParams rp;
                rasterize(p, f->metrics().units_per_em, rp, bm);
                otf_safe = otf_safe && bm.coverage.size() == size_t(bm.width) * bm.height;
            }
        }
        check(otf_safe, "truncated OTF/CFF fonts parse or are refused without reading out of bounds");
        check(FontFace::parse({}) == nullptr && FontFace::parse({0, 1, 0, 0}) == nullptr, "empty and tiny data refused");
    }
    return test::summary("font_raster");
}
