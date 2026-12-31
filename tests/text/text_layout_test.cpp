// TextGenerator's layout (runtime/text/layout.h) over a fake font with round metrics: glyphs half the size wide,
// a quarter for the space, ascent 3/4, descent -1/4, line height = size.
// - placement: the first baseline an ascent below the block top; anchors (upper/middle/lower, left/center/right);
//   line origins and baselines on whole pixels; alignByGeometry by ink;
// - wrapping at spaces, inside a word too long for the line, at '\n'; Overflow doesn't wrap;
// - VerticalWrapMode.Truncate drops the lines that don't fit; lineSpacing; the scale factor; best fit;
// - rich text: b, i, size, color (hex and names), nesting; unclosed tags drawn as text; richText off;
// - kerning, missing characters, punctuation stand-ins, a final newline, surrogate pairs, empty text, vertex colours;
// - texture coordinates taken after every glyph of the text is in place (a font texture can move glyphs while it
//   grows).
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <tuple>

#include "test_assert.h"
#include "text/layout.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::text;
using radical::test::check;

namespace {

class FakeFont : public GlyphSource {
public:
    float line_gap_ratio = 0.0f;  // extra line gap as a fraction of size (e.g. 0.2 for TrajanPro's 3.2 / 16)
    bool dynamic() const override { return true; }
    int base_size() const override { return 16; }
    void line_metrics(int size, float& asc, float& desc, float& lh, float& la) override {
        asc = size * 0.75f;
        desc = -size * 0.25f;
        lh = asc - desc;
        la = lh + size * line_gap_ratio;
    }
    bool glyph(uint32_t cp, int size, int style, GlyphQuad& out) override {
        out = GlyphQuad{};
        if (cp == 'Z' || cp == 0x2026) return false;  // not in the font
        auto key = std::make_tuple(cp, size, style);
        if (!seen.count(key)) seen[key] = ++epoch;
        requests.push_back(key);
        out.found = true;
        if (cp == ' ') {
            out.advance = size / 4.0f;
            return true;
        }
        out.advance = size / 2.0f;
        out.x0 = 1;
        out.x1 = size / 2.0f - 1;
        out.y0 = 0;
        out.y1 = size * 0.625f;
        for (int i = 0; i < 4; i++) out.u[i] = float(epoch), out.v[i] = float(i);
        return true;
    }
    float kerning(uint32_t l, uint32_t r, int) override { return l == 'A' && r == 'V' ? -2.0f : 0.0f; }

    std::map<std::tuple<uint32_t, int, int>, int> seen;
    std::vector<std::tuple<uint32_t, int, int>> requests;
    int epoch = 0;
};

TextSettings base() {
    TextSettings s;
    s.font_size = 16;
    s.extents_x = 100;
    s.extents_y = 40;
    s.pivot_x = s.pivot_y = 0.5f;
    s.horizontal_overflow = 0;
    s.vertical_overflow = 1;
    return s;
}

TextLayout run(const std::u16string& t, const TextSettings& s, FakeFont* f = nullptr) {
    FakeFont local;
    TextLayout out;
    layout_text(f ? *f : local, t, s, out);
    return out;
}

bool at(const TextLayout& l, size_t v, float x, float y) {
    return v < l.verts.size() && l.verts[v].position[0] == x && l.verts[v].position[1] == y;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // Placement: upper left of a 100 x 40 rect around its centre.
    {
        TextLayout l = run(u"AB", base());
        check(l.verts.size() == 8, "two glyphs, four vertices each (%d)", int(l.verts.size()));
        // Rect left -50, top 20; baseline 20 - 12 = 8; A's quad (1..7, 0..10).
        check(at(l, 0, -49, 18) && at(l, 1, -43, 18) && at(l, 2, -43, 8) && at(l, 3, -49, 8),
              "upper left, upper right, lower right, lower left");
        check(at(l, 4, -41, 18), "the second glyph one advance on");
        check(l.chars.size() == 3 && l.chars[1].cursor_x == -42 && l.chars[1].char_width == 8 && l.chars[2].cursor_x == -34,
              "a UICharInfo per character plus the end");
        check(l.lines.size() == 1 && l.lines[0].height == 16 && l.lines[0].top_y == 20 && l.lines[0].start_char_idx == 0 &&
                  l.lines[0].leading == 0,
              "a UILineInfo: height, top, leading");
        check(l.extents[0] == -50 && l.extents[1] == 4 && l.extents[2] == 16 && l.extents[3] == 16,
              "rect extents: the block (%g %g %g %g)", l.extents[0], l.extents[1], l.extents[2], l.extents[3]);
        check(l.verts[0].normal[2] == -1 && l.verts[0].tangent[0] == 1 && l.verts[0].tangent[3] == -1,
              "UIVertex normal and tangent as UIVertex.simpleVert");
    }
    {
        TextSettings s = base();
        s.anchor = 4;  // MiddleCenter: x -50 + (100 - 16) / 2 = -8; top 0 + 8; baseline -4
        TextLayout l = run(u"AB", s);
        check(at(l, 0, -7, 6), "middle center");
        // In Overflow mode, a trailing '\n' creates a second line that expands the block height (matching Unity).
        TextLayout one = run(u"AB", s), trailing = run(u"AB\n", s);
        check(trailing.lines.size() == 2 && trailing.verts.size() == one.verts.size() &&
                  trailing.verts[0].position[1] == one.verts[0].position[1] + 8.0f &&
                  trailing.extents[3] == 32.0f,
              "Overflow trailing newline shifts Middle block up by half a line (%g vs %g, h=%g)",
              trailing.verts[0].position[1], one.verts[0].position[1], trailing.extents[3]);
        // In Truncate mode inside a 1-line rect, the trailing empty line is truncated so the block centres as 1 line.
        TextSettings trunc = s;
        trunc.vertical_overflow = 0;
        trunc.extents_y = 20;
        TextLayout trunc_trailing = run(u"AB\n", trunc);
        check(trunc_trailing.lines.size() == 1 && trunc_trailing.verts.size() == one.verts.size() &&
                  trunc_trailing.verts[0].position[1] == one.verts[0].position[1],
              "Truncate in 1-line rect drops trailing empty line so block centres as one line");
        s.anchor = 8;  // LowerRight: x 34; top -20 + 16; baseline -16
        l = run(u"AB", s);
        check(at(l, 0, 35, -6), "lower right");
        s.anchor = 1;
        s.pivot_x = 0;
        s.extents_x = 17;  // centred at 0.5: floored
        l = run(u"AB", s);
        check(at(l, 0, 1, 18), "line origins floored to whole pixels");
    }
    {
        TextSettings s = base();
        s.align_by_geometry = true;
        TextLayout l = run(u"A", s);
        check(at(l, 0, -50, 18), "alignByGeometry: the ink, not the advance, at the left edge");
    }

    // Wrapping.
    {
        TextSettings s = base();
        s.extents_x = 30;
        TextLayout l = run(u"AA AA", s);
        check(l.lines.size() == 2 && l.lines[1].start_char_idx == 3 && l.verts.size() == 16,
              "wrap at the last space; the space dropped");
        check(at(l, 8, -14, 18 - 16), "the second line one line height down, at the left edge again");
        s.horizontal_overflow = 1;
        check(run(u"AA AA", s).lines.size() == 1, "Overflow: no wrapping");
        s.horizontal_overflow = 0;
        s.extents_x = 20;
        check(run(u"AAAAA", s).lines.size() == 3, "a word longer than the line breaks between characters");
        check(run(u"A\nB", base()).lines.size() == 2 && run(u"A\nB", base()).lines[1].start_char_idx == 2,
              "'\\n' breaks");
        check(run(u"A\n", base()).lines.size() == 2, "a trailing newline starts an empty line");
    }

    // Vertical overflow and spacing.
    {
        TextSettings s = base();
        s.vertical_overflow = 0;
        s.extents_y = 20;
        TextLayout l = run(u"A\nB", s);
        check(l.lines.size() == 1 && l.verts.size() == 4, "Truncate: the second line doesn't fit 20 px");
        s.extents_y = 10;
        check(run(u"A", s).verts.empty(), "Truncate: nothing when even one line doesn't fit");
        s = base();
        s.line_spacing = 2;
        l = run(u"A\nB", s);
        check(at(l, 0, -49, 18) && at(l, 4, -49, 18 - 32) && l.lines[0].leading == 16,
              "lineSpacing 2: the next baseline two lines down");
    }

    // Positive lineGap (e.g. TrajanPro: fontSize 16, ascent 12, descent -4, lineSpacing 19.2 => lineGap 3.2 = 0.2*size).
    {
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
        FakeFont gap_font;
        gap_font.line_gap_ratio = 0.2f;  // height = 1.0 * size, line_advance = 1.2 * size

        // 1. Single-line preferredHeight / rectExtents.height is (ascent - descent) * scale, NOT lineSpacing * scale.
        {
            TextSettings s = base();
            s.font_size = 42;
            s.extents_x = 500;
            s.extents_y = 0;
            s.vertical_overflow = 1;  // Overflow (as TextGenerator.GetPreferredHeight sets)
            TextLayout l = run(u"Are you sure?", s, &gap_font);
            check(l.lines.size() == 1 && l.lines[0].height == 42 && near(l.lines[0].leading, 8.4f),
                  "positive lineGap 1-line UILineInfo: height=42, leading=8.4 (%d, %g)",
                  l.lines.empty() ? -1 : l.lines[0].height, l.lines.empty() ? -1.0f : l.lines[0].leading);
            check(near(l.extents[3], 42.0f),
                  "positive lineGap 1-line preferredHeight at 42pt is 42.0, not 50.4 (%g)", l.extents[3]);

            // lineSpacing multiplier does not inflate a single line's height, only its leading to a following line.
            s.line_spacing = 1.5f;
            l = run(u"Are you sure?", s, &gap_font);
            check(near(l.extents[3], 42.0f) && near(l.lines[0].leading, 33.6f),
                  "positive lineGap 1-line with lineSpacing 1.5: height still 42.0, leading 33.6 (%g, %g)",
                  l.extents[3], l.lines[0].leading);
        }

        // 2. Single-line VerticalWrapMode.Truncate inside a tight rect (41.151 px for 36 pt where height=36, advance=43.2).
        {
            TextSettings s = base();
            s.font_size = 36;
            s.extents_x = 200;
            s.extents_y = 41.151f;
            s.vertical_overflow = 0;  // Truncate
            TextLayout l = run(u"Yes", s, &gap_font);
            check(l.lines.size() == 1 && l.verts.size() == 12 && near(l.extents[3], 36.0f),
                  "positive lineGap Truncate keeps 36pt line in 41.151px rect (%d lines, %d verts)",
                  int(l.lines.size()), int(l.verts.size()));

            // Still truncates when the rect is genuinely shorter than the single-line box (36 px).
            s.extents_y = 35.0f;
            l = run(u"Yes", s, &gap_font);
            check(l.lines.empty() && l.verts.empty(),
                  "positive lineGap Truncate drops 36pt line in 35px rect");
        }

        // 3. Multi-line layout uses line_advance * lineSpacing between consecutive lines.
        {
            TextSettings s = base();
            s.font_size = 42;
            s.extents_x = 500;
            s.extents_y = 200;
            s.vertical_overflow = 1;
            TextLayout l = run(u"A\nB", s, &gap_font);
            // top = 100; baseline 0 = 100 - 31.5 = 68.5 -> snap 68; baseline 1 = 68.5 - 50.4 = 18.1 -> snap 18.
            // Glyph y0 = 0, so lower-left vertex y == snapped baseline.
            check(l.lines.size() == 2 && near(l.extents[3], 92.4f),
                  "positive lineGap 2 lines at 42pt: block height = 42 + 50.4 = 92.4 (%g)", l.extents[3]);
            check(l.verts.size() == 8 && l.verts[3].position[1] == 68.0f && l.verts[7].position[1] == 18.0f,
                  "positive lineGap 2 lines baselines: 68 and 18 (%g, %g)",
                  l.verts[3].position[1], l.verts[7].position[1]);

            l = run(u"A\nB\nC", s, &gap_font);
            check(l.lines.size() == 3 && near(l.extents[3], 142.8f),
                  "positive lineGap 3 lines at 42pt: block height = 42 + 2*50.4 = 142.8 (%g)", l.extents[3]);

            s.line_spacing = 1.5f;
            l = run(u"A\nB", s, &gap_font);
            // baseline 0 = 68.5 -> 68; baseline 1 = 68.5 - 50.4 * 1.5 = -7.1 -> snap -8.
            check(near(l.extents[3], 117.6f) && near(l.lines[0].leading, 33.6f) &&
                      l.verts[3].position[1] == 68.0f && l.verts[7].position[1] == -8.0f,
                  "positive lineGap 2 lines with lineSpacing 1.5: height 117.6, leading 33.6, baselines 68/-8 (%g, %g)",
                  l.extents[3], l.verts[7].position[1]);

            // Multi-line Truncate at 36 pt: 1 line = 36, 2 lines = 36 + 43.2 = 79.2.
            s = base();
            s.font_size = 36;
            s.extents_x = 500;
            s.extents_y = 75.0f;
            s.vertical_overflow = 0;
            l = run(u"A\nB", s, &gap_font);
            check(l.lines.size() == 1 && l.verts.size() == 4,
                  "positive lineGap Truncate at 36pt keeps 1 of 2 lines in 75px rect");
            s.extents_y = 79.2f;
            l = run(u"A\nB", s, &gap_font);
            check(l.lines.size() == 2 && l.verts.size() == 8,
                  "positive lineGap Truncate at 36pt keeps both lines in 79.2px rect");
        }

        // 4. Vertical alignment (Upper, Middle, Lower) with positive lineGap (no phantom gap below last line).
        {
            TextSettings s = base();
            s.font_size = 40;  // ascent = 30, descent = -10, height = 40, advance = 48
            s.extents_x = 100;
            s.extents_y = 100;  // rect_bottom = -50, rect_top = 50
            s.vertical_overflow = 1;

            s.anchor = 0;  // UpperLeft: top = 50, baseline = 20
            TextLayout l = run(u"A", s, &gap_font);
            check(l.verts[3].position[1] == 20.0f && l.extents[1] == 10.0f && l.extents[3] == 40.0f,
                  "positive lineGap Upper 1-line: baseline 20, extents y=10 h=40 (%g %g %g)",
                  l.verts[3].position[1], l.extents[1], l.extents[3]);

            s.anchor = 3;  // MiddleLeft: top = 0 + 20 = 20, baseline = -10 (centered on 40px, not 48px)
            l = run(u"A", s, &gap_font);
            check(l.verts[3].position[1] == -10.0f && l.extents[1] == -20.0f && l.extents[3] == 40.0f,
                  "positive lineGap Middle 1-line: baseline -10, extents y=-20 h=40 (%g %g %g)",
                  l.verts[3].position[1], l.extents[1], l.extents[3]);

            s.anchor = 6;  // LowerLeft: top = -50 + 40 = -10, baseline = -40 (descent at -50 = rect_bottom)
            l = run(u"A", s, &gap_font);
            check(l.verts[3].position[1] == -40.0f && l.extents[1] == -50.0f && l.extents[3] == 40.0f,
                  "positive lineGap Lower 1-line: baseline -40, extents y=-50 h=40 (%g %g %g)",
                  l.verts[3].position[1], l.extents[1], l.extents[3]);

            // Two lines (total = 40 + 48 = 88) in 100px rect:
            s.anchor = 3;  // MiddleLeft: top = 44, baseline 0 = 14, baseline 1 = -34
            l = run(u"A\nB", s, &gap_font);
            check(l.verts[3].position[1] == 14.0f && l.verts[7].position[1] == -34.0f &&
                      l.extents[1] == -44.0f && l.extents[3] == 88.0f,
                  "positive lineGap Middle 2-line: baselines 14/-34, extents y=-44 h=88");

            s.anchor = 6;  // LowerLeft: top = -50 + 88 = 38, baseline 0 = 8, baseline 1 = -40 (descent at -50)
            l = run(u"A\nB", s, &gap_font);
            check(l.verts[3].position[1] == 8.0f && l.verts[7].position[1] == -40.0f &&
                      l.extents[1] == -50.0f && l.extents[3] == 88.0f,
                  "positive lineGap Lower 2-line: baselines 8/-40, extents y=-50 h=88");
        }

        // 5. bestFit with positive lineGap (single-line uses line_height; multi-line uses line_height + (n-1)*advance).
        {
            TextSettings s = base();
            s.best_fit = true;
            s.min_size = 10;
            s.max_size = 60;
            s.extents_x = 1000;
            s.extents_y = 40;
            TextLayout l = run(u"AB", s, &gap_font);
            check(l.font_size_used == 40,
                  "positive lineGap bestFit 1-line in 40px rect picks 40, not 33 (%d)", l.font_size_used);

            s.extents_y = 88;  // 40 + 48 = 88 fits; 41 + 49.2 = 90.2 does not
            l = run(u"A\nB", s, &gap_font);
            check(l.font_size_used == 40,
                  "positive lineGap bestFit 2-line in 88px rect picks 40 (%d)", l.font_size_used);
        }

        // 6. Scale factor with positive lineGap (e.g. Vita 0.5x canvas scale on the tight Truncate case).
        {
            TextSettings s = base();
            s.font_size = 36;
            s.scale_factor = 0.5f;  // size = 18 px, height_ = 20.5755 px; line_height = 18 <= 20.5755
            s.extents_x = 200;
            s.extents_y = 41.151f;
            s.vertical_overflow = 0;
            TextLayout l = run(u"Yes", s, &gap_font);
            check(l.lines.size() == 1 && l.verts.size() == 12 && near(l.extents[3], 18.0f),
                  "positive lineGap Truncate at 0.5x scale keeps 1 line (%d lines, %g px)",
                  int(l.lines.size()), l.extents[3]);
        }

        // 7. line_spacing == 0.0f: single line keeps its line_height, subsequent lines add 0 advance (overlap on the
        //    same baseline), and leading is -line_height.
        {
            TextSettings s = base();
            s.font_size = 42;
            s.extents_x = 500;
            s.extents_y = 200;
            s.vertical_overflow = 1;
            s.line_spacing = 0.0f;

            TextLayout l = run(u"A", s, &gap_font);
            check(l.lines.size() == 1 && l.lines[0].height == 42 && near(l.lines[0].leading, -42.0f) &&
                      near(l.extents[3], 42.0f),
                  "line_spacing==0 single line: height=42, leading=-42, extents.h=42 (%d, %g, %g)",
                  l.lines.empty() ? -1 : l.lines[0].height, l.lines.empty() ? 0.0f : l.lines[0].leading,
                  l.extents[3]);

            l = run(u"A\nB", s, &gap_font);
            check(l.lines.size() == 2 && near(l.extents[3], 42.0f) && l.verts.size() == 8 &&
                      l.verts[3].position[1] == 68.0f && l.verts[7].position[1] == 68.0f &&
                      near(l.lines[0].leading, -42.0f) && near(l.lines[1].leading, -42.0f),
                  "line_spacing==0 multi-line: baselines coincide at 68, extents.h=42, leading=-42 (%g, %g, %g)",
                  l.verts.size() >= 8 ? l.verts[7].position[1] : -999.0f, l.extents[3],
                  l.lines.size() >= 2 ? l.lines[1].leading : 0.0f);

            s.vertical_overflow = 0;  // Truncate
            s.extents_y = 42.0f;
            l = run(u"A\nB", s, &gap_font);
            check(l.lines.size() == 2 && l.verts.size() == 8,
                  "line_spacing==0 Truncate fits both lines when rect height == line_height (%d lines)",
                  int(l.lines.size()));

            s.extents_y = 41.0f;
            l = run(u"A\nB", s, &gap_font);
            check(l.lines.empty() && l.verts.empty(),
                  "line_spacing==0 Truncate drops all lines when rect height < line_height");
        }
    }

    // Negative lineSpacing and trailing empty lines: vertical [min_y, max_y] bounds, alignment, extents, Truncate, BestFit.
    {
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-2f; };
        auto snap = [](float v) { return std::floor(v + 1e-4f); };

        // 1. Exhaustive matrix: lineGap (0 and >0) x text (single, trailing '\n', double '\n', multi-line)
        //    x lineSpacing (-2, -1, -0.33, 0, 0.5, 1, 2) x valign (Upper, Middle, Lower).
        struct Case {
            const char16_t* text;
            const char* label;
            size_t expected_lines;
            size_t expected_glyphs;
        };
        const Case cases[] = {
            {u"A", "A", 1, 1},
            {u"A\n", "A\\n", 2, 1},
            {u"A\n\n", "A\\n\\n", 3, 1},
            {u"A\nB", "A\\nB", 2, 2},
            {u"A\nB\n", "A\\nB\\n", 3, 2},
            {u"\n", "\\n", 2, 0},
        };
        const float spacings[] = {-2.0f, -1.0f, -0.33f, 0.0f, 0.5f, 1.0f, 2.0f};
        const float gap_ratios[] = {0.0f, 0.2f};
        for (float gap_ratio : gap_ratios) {
            FakeFont f;
            f.line_gap_ratio = gap_ratio;
            const int sz = 40;
            const float asc = sz * 0.75f;
            const float h = float(sz);
            const float adv = h + sz * gap_ratio;
            for (const Case& c : cases) {
                for (float ls : spacings) {
                    const float step = adv * ls;
                    float min_y = -h;
                    float max_y = 0.0f;
                    float rel_top = 0.0f;
                    for (size_t i = 1; i < c.expected_lines; i++) {
                        rel_top -= step;
                        min_y = std::min(min_y, rel_top - h);
                        max_y = std::max(max_y, rel_top);
                    }
                    const float expected_h = max_y - min_y;
                    for (int valign = 0; valign < 3; valign++) {
                        TextSettings s = base();
                        s.font_size = sz;
                        s.line_spacing = ls;
                        s.extents_x = 500;
                        s.extents_y = 200;  // rect_bottom = -100, rect_top = +100
                        s.vertical_overflow = 1;
                        s.anchor = valign * 3;  // UpperLeft, MiddleLeft, LowerLeft
                        TextLayout l = run(c.text, s, &f);

                        float expected_top = 100.0f - max_y;
                        if (valign == 1) expected_top = -(min_y + max_y) * 0.5f;
                        else if (valign == 2) expected_top = -100.0f - min_y;

                        check(l.lines.size() == c.expected_lines && l.verts.size() == c.expected_glyphs * 4,
                              "y-bounds matrix (%s gap=%g ls=%g v=%d): lines=%d verts=%d",
                              c.label, gap_ratio, ls, valign, int(l.lines.size()), int(l.verts.size()));
                        check(near(l.extents[1], expected_top + min_y) && near(l.extents[3], expected_h),
                              "y-bounds extents (%s gap=%g ls=%g v=%d): y=%g (exp %g), h=%g (exp %g)",
                              c.label, gap_ratio, ls, valign, l.extents[1], expected_top + min_y,
                              l.extents[3], expected_h);

                        // Alignment invariants on rectExtents:
                        if (valign == 0)
                            check(near(l.extents[1] + l.extents[3], 100.0f),
                                  "Upper aligns block max_y to rect_top (%s ls=%g)", c.label, ls);
                        else if (valign == 1)
                            check(near(l.extents[1] + l.extents[3] * 0.5f, 0.0f),
                                  "Middle centers block in rect (%s ls=%g)", c.label, ls);
                        else
                            check(near(l.extents[1], -100.0f),
                                  "Lower aligns block min_y to rect_bottom (%s ls=%g)", c.label, ls);

                        // Line 0 baseline & top_y match expected_top.
                        const float exp_base0 = snap(expected_top - asc);
                        check(near(l.lines[0].top_y, exp_base0 + asc),
                              "line 0 top_y (%s gap=%g ls=%g v=%d): %g vs %g",
                              c.label, gap_ratio, ls, valign, l.lines[0].top_y, exp_base0 + asc);
                        if (c.expected_glyphs >= 1)
                            check(l.verts[3].position[1] == exp_base0,
                                  "glyph 0 baseline (%s gap=%g ls=%g v=%d): %g vs %g",
                                  c.label, gap_ratio, ls, valign, l.verts[3].position[1], exp_base0);
                        if (c.expected_glyphs >= 2) {
                            const float exp_base1 = snap(expected_top - asc - step);
                            check(l.verts[7].position[1] == exp_base1,
                                  "glyph 1 baseline (%s gap=%g ls=%g v=%d): %g vs %g",
                                  c.label, gap_ratio, ls, valign, l.verts[7].position[1], exp_base1);
                        }
                    }
                }
            }
        }

        // 2. Explicit negative lineSpacing (-0.33) trailing-newline alignment spot checks with lineGap > 0.
        {
            FakeFont gap_font;
            gap_font.line_gap_ratio = 0.2f;

            // h=50, adv=60, ls=-0.33 -> [min_y, max_y] = [-50, +19.8], height = 69.8.
            // Middle: top shifts by -0.5 * 19.8 = -9.9 px (from +25.0 to +15.1; snapped baseline -13 -> -23).
            TextSettings s = base();
            s.font_size = 50;
            s.line_spacing = -0.33f;
            s.extents_x = 500;
            s.extents_y = 200;
            s.vertical_overflow = 1;
            s.anchor = 4;  // MiddleCenter
            TextLayout plain = run(u"A", s, &gap_font);
            TextLayout nl = run(u"A\n", s, &gap_font);
            check(near(nl.extents[3], 69.8f) && near(nl.extents[1], -34.9f) &&
                      plain.verts[3].position[1] == -13.0f && nl.verts[3].position[1] == -23.0f,
                  "h=50 adv=60 ls=-0.33 Middle shifts down by 10 snapped px (-13 -> -23, h=%g)", nl.extents[3]);

            // Upper: max_y = +19.8 sits at rect_top (+100), so line 0 shifts down by -19.8 px (top=80.2).
            s.anchor = 0;  // UpperLeft
            nl = run(u"A\n", s, &gap_font);
            check(near(nl.extents[1] + nl.extents[3], 100.0f) && nl.verts[3].position[1] == 42.0f &&
                      near(nl.lines[1].top_y, 99.5f),
                  "h=50 adv=60 ls=-0.33 Upper shifts line 0 down by -max_y (base=%g, line1.top=%g)",
                  nl.verts[3].position[1], nl.lines[1].top_y);

            // Lower: h=51, adv=61.2, ls=-0.33 -> min_y = -51, 0.0 px shift relative to single-line "A".
            s.font_size = 51;
            s.anchor = 6;  // LowerLeft
            plain = run(u"A", s, &gap_font);
            nl = run(u"A\n", s, &gap_font);
            check(nl.verts[3].position[1] == plain.verts[3].position[1] && near(nl.extents[1], -100.0f) &&
                      near(nl.extents[3], 51.0f + 61.2f * 0.33f),
                  "h=51 adv=61.2 ls=-0.33 Lower has 0 px shift (%g vs %g, h=%g)",
                  nl.verts[3].position[1], plain.verts[3].position[1], nl.extents[3]);
        }

        // 3. Truncate with negative, zero, and positive lineSpacing (downward extent -min_y <= height_).
        for (float gap_ratio : gap_ratios) {
            FakeFont f;
            f.line_gap_ratio = gap_ratio;
            const float adv = 40.0f * (1.0f + gap_ratio);

            // Negative lineSpacing: upward-stepping lines fit whenever line 0 fits (extents_y >= 40),
            // even when extents_y < bounds.height() (e.g. 50 < 55.84 or 50 < 88).
            for (float ls : {-1.0f, -0.33f}) {
                for (const char16_t* txt : {u"A\n", u"A\nB"}) {
                    TextSettings s = base();
                    s.font_size = 40;
                    s.line_spacing = ls;
                    s.extents_x = 500;
                    s.extents_y = 39.0f;
                    s.vertical_overflow = 0;  // Truncate
                    s.anchor = 3;             // MiddleLeft
                    check(run(txt, s, &f).lines.empty(),
                          "Truncate negative ls=%g gap=%g drops all lines when rect < h_0", ls, gap_ratio);

                    s.extents_y = 40.0f;
                    TextLayout l = run(txt, s, &f);
                    check(l.lines.size() == 2 && near(l.extents[3], 40.0f + adv * (-ls)),
                          "Truncate negative ls=%g gap=%g keeps both lines at rect == h_0 (%d lines, h=%g)",
                          ls, gap_ratio, int(l.lines.size()), l.extents[3]);
                }
            }

            // Positive lineSpacing (+1.0): "A\n" truncates to 1 line when rect < h_0 + adv, keeps 2 when >= h_0 + adv.
            TextSettings s = base();
            s.font_size = 40;
            s.line_spacing = 1.0f;
            s.extents_x = 500;
            s.vertical_overflow = 0;
            s.anchor = 3;  // MiddleLeft
            s.extents_y = 40.0f + adv - 1.0f;
            TextLayout tr1 = run(u"A\n", s, &f);
            TextLayout single = run(u"A", s, &f);
            check(tr1.lines.size() == 1 && tr1.verts[3].position[1] == single.verts[3].position[1] &&
                      near(tr1.extents[3], 40.0f),
                  "Truncate ls=+1 gap=%g drops trailing empty line in tight rect (1 line, centered)", gap_ratio);

            s.extents_y = 40.0f + adv;
            TextLayout tr2 = run(u"A\n", s, &f);
            check(tr2.lines.size() == 2 && near(tr2.extents[3], 40.0f + adv) &&
                      tr2.verts[3].position[1] > single.verts[3].position[1],
                  "Truncate ls=+1 gap=%g keeps trailing empty line when 2 lines fit (%d lines, h=%g)",
                  gap_ratio, int(tr2.lines.size()), tr2.extents[3]);
        }

        // 4. BestFit with negative, zero, and positive lineSpacing + trailing newlines.
        {
            FakeFont gap_font;
            gap_font.line_gap_ratio = 0.2f;
            TextSettings s = base();
            s.best_fit = true;
            s.min_size = 10;
            s.max_size = 60;
            s.extents_x = 500;
            s.extents_y = 60;
            s.vertical_overflow = 0;

            for (float ls : {-1.0f, -0.33f, 0.0f}) {
                s.line_spacing = ls;
                for (const char16_t* txt : {u"A", u"A\n", u"A\n\n", u"A\nB", u"A\nB\n"}) {
                    TextLayout l = run(txt, s, &gap_font);
                    check(l.font_size_used == 60,
                          "BestFit ls=%g picks 60 in 60px rect (got %d)", ls, l.font_size_used);
                }
            }

            s.line_spacing = 1.0f;
            check(run(u"A", s, &gap_font).font_size_used == 60, "BestFit ls=+1 'A' picks 60");
            check(run(u"A\n", s, &gap_font).font_size_used == 27,
                  "BestFit ls=+1 'A\\n' picks 27 (27 + 32.4 = 59.4 <= 60)");
            check(run(u"A\nB", s, &gap_font).font_size_used == 27, "BestFit ls=+1 'A\\nB' picks 27");
            check(run(u"A\n\n", s, &gap_font).font_size_used == 17,
                  "BestFit ls=+1 'A\\n\\n' picks 17 (17 + 2*20.4 = 57.8 <= 60)");
            check(run(u"A\nB\n", s, &gap_font).font_size_used == 17, "BestFit ls=+1 'A\\nB\\n' picks 17");
        }

        // 5. Mixed <size=N> rich-text lines with negative and positive lineSpacing.
        {
            FakeFont gap_font;
            gap_font.line_gap_ratio = 0.2f;
            TextSettings s = base();
            s.font_size = 40;
            s.extents_x = 500;
            s.extents_y = 200;  // rect [-100, +100]
            s.vertical_overflow = 1;
            s.rich_text = true;

            // Line 0: <size=20>A</size> (asc=15, h=20); Line 1: <size=60>B</size> (asc=45, h=60, adv=72).
            // With ls = -1.0: line 1 baseline = base0 + 72 -> line_top_1 = (45 - 15) + 72 = +102, bot_1 = +42.
            // Bounds: min_y = -20, max_y = +102, height = 122.
            s.line_spacing = -1.0f;
            s.anchor = 0;  // UpperLeft
            TextLayout l = run(u"<size=20>A</size>\n<size=60>B</size>", s, &gap_font);
            check(near(l.extents[3], 122.0f) && near(l.extents[1] + l.extents[3], 100.0f) &&
                      near(l.lines[1].top_y, 100.0f),
                  "mixed <size=N> ls=-1 Upper: h=122, line1.top_y=100 (h=%g, top1=%g)",
                  l.extents[3], l.lines.size() >= 2 ? l.lines[1].top_y : -999.0f);

            s.anchor = 6;  // LowerLeft: min_y = -20 at rect_bottom = -100 -> top_0 = -80.
            l = run(u"<size=20>A</size>\n<size=60>B</size>", s, &gap_font);
            check(near(l.extents[1], -100.0f) && near(l.extents[3], 122.0f) && near(l.lines[0].top_y, -80.0f),
                  "mixed <size=N> ls=-1 Lower: extents.y=-100, line0.top_y=-80 (%g, %g)",
                  l.extents[1], l.lines.empty() ? -999.0f : l.lines[0].top_y);
        }
    }

    // Scale factor and best fit.
    {
        FakeFont f;
        TextSettings s = base();
        s.scale_factor = 2;
        TextLayout l = run(u"A", s, &f);
        check(std::get<1>(f.requests.front()) == 32 && at(l, 0, -99, 2 * 20 - 24 + 20),
              "scale 2: glyphs at 32 px in a 200 x 80 px rect");
        FakeFont g;
        s = base();
        s.font_size = 40;
        s.scale_factor = 1280.0f / 1920.0f;  // 1280x720 against a 1920x1080 reference
        run(u"A", s, &g);
        check(std::get<1>(g.requests.front()) == 26, "scale 2/3: size 40 renders at 26 px (truncated, as Unity's), "
              "not 27 (%d)", std::get<1>(g.requests.front()));
        s = base();
        s.best_fit = true;
        s.min_size = 10;
        s.max_size = 40;
        s.extents_y = 20;
        l = run(u"AAAA", s);
        check(l.font_size_used == 20, "best fit: the largest size whose block fits (%d)", l.font_size_used);
    }

    // Rich text.
    {
        FakeFont f;
        TextLayout l = run(u"<b>A</b>B", base(), &f);
        check(l.verts.size() == 8 && l.chars.size() == 10, "tags draw nothing but keep their UICharInfo");
        check(f.seen.count({'A', 16, 1}) && f.seen.count({'B', 16, 0}), "<b> renders bold, then back to normal");
        check(at(l, 4, -41, 18), "tags take no room");
        l = run(u"<color=#ff000080>A</color>", base());
        check(l.verts[0].color[0] == 255 && l.verts[0].color[1] == 0 && l.verts[0].color[3] == 128, "<color=#RRGGBBAA>");
        l = run(u"<color=orange>A</color>", base());
        check(l.verts[0].color[0] == 255 && l.verts[0].color[1] == 165 && l.verts[0].color[2] == 0, "<color=name>");
        FakeFont g;
        run(u"<size=32>A</size><b><i>B</i></b>", base(), &g);
        check(g.seen.count({'A', 32, 0}) && g.seen.count({'B', 16, 3}), "<size=N>, nested <b><i>");
        check(run(u"<b>A", base()).verts.size() == 16, "an unclosed tag is drawn as text");
        check(run(u"<q>A</q>", base()).verts.size() == 32, "an unknown tag is drawn as text");
        check(run(u"<b>A<b>B</b>", base()).verts.size() == 20,
              "one closing tag closes one opening tag: the first <b> is drawn as text");
        TextSettings s = base();
        s.rich_text = false;
        check(run(u"<b>A</b>", s).verts.size() == 32, "richText off: tags are text");
    }

    // Glyph details.
    {
        TextLayout l = run(u"AV", base());
        check(at(l, 4, -50 + 6 + 1, 18), "kerning moves the second glyph");
        l = run(u"AZB", base());
        check(l.verts.size() == 8 && at(l, 4, -41, 18), "a missing character draws nothing and takes no room");
        FakeFont f;
        l = run(u"A\U0001F600B", base(), &f);
        check(l.chars.size() == 5 && f.seen.count({0x1F600, 16, 0}), "a surrogate pair is one character");
        l = run(u"A\u2026B", base());
        check(l.verts.size() == 20 && l.chars.size() == 4 && at(l, 16, -50 + 32 + 1, 18),
              "an ellipsis the font lacks draws as three periods (%d vertices)", int(l.verts.size()));
        l = run(u"A\u2019", base());
        check(l.verts.size() == 8, "a curly apostrophe the font lacks draws as '");
        l = run(u"", base());
        check(l.verts.empty() && l.chars.size() == 1 && l.lines.empty(), "empty text");
        TextSettings s = base();
        s.color = Color4{0.5f, 1.0f, 0.0f, 0.25f};
        l = run(u"A", s);
        check(l.verts[0].color[0] == 128 && l.verts[0].color[1] == 255 && l.verts[0].color[3] == 64,
              "vertex colour: Color32 of the settings' colour");
    }
    {
        FakeFont f;
        TextLayout l = run(u"AB", base(), &f);
        bool final_uv = true;
        for (const UIVertex& v : l.verts) final_uv = final_uv && v.uv0[0] == float(f.epoch);
        check(final_uv && f.epoch == 2, "texture coordinates read after every glyph is in place");
    }
    return test::summary("text_layout");
}
