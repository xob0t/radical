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
#include <vector>

#include "test_assert.h"
#include "test_fonts.h"
#include "text/raster.h"
#include "text/sfnt.h"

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

int main() {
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
        check(FontFace::parse({}) == nullptr && FontFace::parse({0, 1, 0, 0}) == nullptr, "empty and tiny data refused");
    }
    return test::summary("font_raster");
}
