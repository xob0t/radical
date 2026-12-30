// Legacy text layout: what UnityEngine.TextGenerator.Populate produces for UI.Text (and TextMesh), from a string,
// a font and the generation settings, in pixels relative to the rect's pivot.
//
// The rules, as Unity's legacy generator behaves:
// - size: the font size times the scale factor (the canvas's), rounded to whole pixels; a font without font data
//   (a "custom" font of character rects) draws at its own size, and its extents are in its own pixels;
// - rich text: <b>, <i>, <size=N>, <color=#RRGGBB[AA]|name> and <material=N> (ignored); a tag only counts when it is
//   well formed and an opening tag is closed later; anything else is drawn as text. Tags draw nothing;
// - pen: each glyph's advance (whole pixels for a dynamic font) plus the 'kern' pair adjustment;
// - wrapping (HorizontalWrapMode.Wrap): at the last space before the line runs past the rect's width, the space
//   dropped; a word longer than the line is broken between characters; '\n' always breaks;
// - lines: first baseline one ascent below line 0's top; a line's own height is ascent - descent (the glyph box),
//   and each subsequent baseline steps by the font's line advance (ascent - descent + line gap, for the largest size
//   on that line) times lineSpacing; with VerticalWrapMode.Truncate, lines whose downward extent exceeds the rect's
//   height are dropped; every kept line (including an empty trailing line after '\n') contributes its vertical span
//   [line_top - height, line_top] to the block's [min_y, max_y] bounds (so negative lineSpacing extends max_y > 0);
// - alignment: each line by its advance width (alignByGeometry: by its glyphs' ink), the block by its [min_y, max_y]
//   vertical span (Upper puts max_y at rect_top, Middle centers (min_y + max_y)/2, Lower puts min_y at rect_bottom);
//   line origins and baselines are floored to whole pixels (relative to the pivot);
// - best fit: the largest size between the minimum and maximum that fits the rect;
// - characters the font lacks draw nothing; typographic punctuation it lacks (ellipsis, curly quotes, dashes, odd
//   spaces) draws as the ASCII it stands for, where Unity's player would use an operating system font;
// - output: four vertices per drawn glyph (upper left, upper right, lower right, lower left), none for spaces, tags
//   or characters the font lacks; a UICharInfo per UTF-16 unit plus one for the end; a UILineInfo per line.
#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace radical::text {

// UnityEngine.FontStyle.
enum FontStyleBits : int { kStyleBold = 1, kStyleItalic = 2 };

// A glyph as layout sees it, in pixels: the quad relative to the pen on the baseline (y up), and its texture
// coordinates (upper left, upper right, lower right, lower left).
struct GlyphQuad {
    bool found = false;  // the font has the character (a space is found, with an empty quad)
    float advance = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // left, bottom, right, top
    float u[4] = {0, 0, 0, 0}, v[4] = {0, 0, 0, 0};
    bool empty() const { return x1 <= x0 || y1 <= y0; }
};

class GlyphSource {
public:
    virtual ~GlyphSource() = default;
    virtual bool dynamic() const = 0;
    virtual int base_size() const = 0;  // the font's own size
    // The line's metrics at a pixel size: ascent (up from the baseline), descent (negative), single-line height
    // (ascent - descent when descent is populated, or line_advance otherwise), and line advance (baseline-to-baseline
    // step at lineSpacing == 1, including any line gap).
    virtual void line_metrics(int size, float& ascent, float& descent, float& line_height, float& line_advance) = 0;
    // The glyph at a size and style, made ready to draw (a dynamic font renders and places it in its texture). Its
    // texture coordinates are valid until the next call that makes a glyph.
    virtual bool glyph(uint32_t codepoint, int size, int style, GlyphQuad& out) = 0;
    // The glyph's metrics and box without making it ready to draw (texture coordinates unset): what measuring lines
    // and best-fit trials use, so only the glyphs drawn take room in a font's texture.
    virtual bool measure(uint32_t codepoint, int size, int style, GlyphQuad& out) {
        return glyph(codepoint, size, style, out);
    }
    virtual float kerning(uint32_t left, uint32_t right, int size) = 0;
};

struct Color4 {
    float r = 1, g = 1, b = 1, a = 1;
};

// TextGenerator.Populate's settings, as the managed side passes them.
struct TextSettings {
    Color4 color;
    int font_size = 0;
    float scale_factor = 1;
    float line_spacing = 1;
    int style = 0;
    bool rich_text = true;
    bool best_fit = false;
    int min_size = 10, max_size = 40;
    int vertical_overflow = 0;    // 0 Truncate, 1 Overflow
    int horizontal_overflow = 0;  // 0 Wrap, 1 Overflow
    int anchor = 0;               // TextAnchor: 0 UpperLeft ... 8 LowerRight
    float extents_x = 0, extents_y = 0;
    float pivot_x = 0.5f, pivot_y = 0.5f;
    bool align_by_geometry = false;
};

// UnityEngine.UIVertex, UICharInfo and UILineInfo as the managed side lays them out.
struct UIVertex {
    float position[3];
    float normal[3];
    float tangent[4];
    uint8_t color[4];
    float uv0[4], uv1[4], uv2[4], uv3[4];
};
static_assert(sizeof(UIVertex) == 108, "UnityEngine.UIVertex layout");
struct UICharInfo {
    float cursor_x, cursor_y;
    float char_width;
};
static_assert(sizeof(UICharInfo) == 12, "UnityEngine.UICharInfo layout");
struct UILineInfo {
    int32_t start_char_idx;
    int32_t height;
    float top_y;
    float leading;
};
static_assert(sizeof(UILineInfo) == 16, "UnityEngine.UILineInfo layout");

struct TextLayout {
    std::vector<UIVertex> verts;
    std::vector<UICharInfo> chars;
    std::vector<UILineInfo> lines;
    float extents[4] = {0, 0, 0, 0};  // x, y, width, height
    int font_size_used = 0;
};

// Lays the text out (UTF-16, as the managed string holds it). False with nothing generated if the font can't draw.
bool layout_text(GlyphSource& font, std::u16string_view text, const TextSettings& s, TextLayout& out);

}  // namespace radical::text
