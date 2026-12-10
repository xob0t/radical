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

using namespace radical;
using namespace radical::text;
using radical::test::check;

namespace {

class FakeFont : public GlyphSource {
public:
    bool dynamic() const override { return true; }
    int base_size() const override { return 16; }
    void line_metrics(int size, float& asc, float& desc, float& lh) override {
        asc = size * 0.75f;
        desc = -size * 0.25f;
        lh = float(size);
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

int main() {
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
        check(l.lines.size() == 1 && l.lines[0].height == 16 && l.lines[0].top_y == 20 && l.lines[0].start_char_idx == 0,
              "a UILineInfo: height, top");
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
        TextLayout one = run(u"AB", s), trailing = run(u"AB\n", s);
        check(trailing.lines.size() == 2 && trailing.verts.size() == one.verts.size() &&
                  trailing.verts[0].position[1] == one.verts[0].position[1],
              "a final newline's empty line doesn't move a centred block");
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
        check(at(l, 0, -49, 18) && at(l, 4, -49, 18 - 32), "lineSpacing 2: the next baseline two lines down");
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
