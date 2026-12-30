#include "text/layout.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace radical::text {

namespace {

constexpr float kFitEpsilon = 0.001f;

uint8_t color_byte(float c) {  // Color -> Color32: Mathf.Round(Clamp01(c) * 255)
    return uint8_t(std::nearbyint(std::clamp(c, 0.0f, 1.0f) * 255.0f));
}

// Whole pixels, down (with a hair of slack for float noise): line origins and baselines land where the Unity 6 player
// puts them, measured on Mother Russia Bleeds' chapter card (Molot, centred) and HUD name (PIXELA CYR, right-aligned,
// middle), which then match it pixel for pixel.
float snap_px(float v) { return std::floor(v + 1e-4f); }

struct Item {
    uint32_t cp = 0;
    int src = 0;  // UTF-16 index of its first unit
    int len = 1;  // UTF-16 units
    int size = 0;
    int style = 0;
    uint8_t color[4] = {255, 255, 255, 255};
    bool tag = false;  // part of a rich text tag: draws nothing, takes no room
};

// --- rich text -------------------------------------------------------------------------------------------------------

struct NamedColor {
    const char* name;
    uint32_t rgba;
};
constexpr NamedColor kColors[] = {
    {"aqua", 0x00ffffff},     {"black", 0x000000ff},  {"blue", 0x0000ffff},      {"brown", 0xa52a2aff},
    {"cyan", 0x00ffffff},     {"darkblue", 0x0000a0ff}, {"fuchsia", 0xff00ffff}, {"green", 0x008000ff},
    {"grey", 0x808080ff},     {"lightblue", 0xadd8e6ff}, {"lime", 0x00ff00ff},   {"magenta", 0xff00ffff},
    {"maroon", 0x800000ff},   {"navy", 0x000080ff},   {"olive", 0x808000ff},     {"orange", 0xffa500ff},
    {"purple", 0x800080ff},   {"red", 0xff0000ff},    {"silver", 0xc0c0c0ff},    {"teal", 0x008080ff},
    {"white", 0xffffffff},    {"yellow", 0xffff00ff},
};

struct Tag {
    std::string name;  // lower case: b, i, size, color, material
    std::string value;
    bool closing = false;
    int end = 0;  // index after '>'
};

char lower(char16_t c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : char(c); }

// A tag at `at` ('<'), well formed and of a kind legacy text knows.
bool parse_tag(std::u16string_view t, int at, Tag& tag) {
    const int n = int(t.size());
    int i = at + 1;
    if (i < n && t[i] == u'/') tag.closing = true, i++;
    while (i < n && ((t[i] >= u'a' && t[i] <= u'z') || (t[i] >= u'A' && t[i] <= u'Z'))) tag.name += lower(t[i++]);
    if (tag.name != "b" && tag.name != "i" && tag.name != "size" && tag.name != "color" && tag.name != "material")
        return false;
    if (i < n && t[i] == u'=') {
        if (tag.closing) return false;
        i++;
        while (i < n && t[i] != u'>' && t[i] != u'<') {
            if (t[i] != u'"' && t[i] != u'\'') {
                if (t[i] > 0x7f) return false;
                tag.value += char(t[i]);
            }
            i++;
        }
    }
    if (i >= n || t[i] != u'>') return false;
    const bool needs_value = tag.name == "size" || tag.name == "color" || tag.name == "material";
    if (!tag.closing && needs_value == tag.value.empty()) return false;
    tag.end = i + 1;
    return true;
}

// The opening tags that a closing tag of their kind closes later: each closer pairs with the nearest open tag of its
// kind before it (one pass, so a closer can't count for several openers).
std::vector<bool> closed_openers(std::u16string_view t) {
    std::vector<bool> closed(t.size(), false);
    std::map<std::string, std::vector<int>> open;  // per kind, the unclosed openers' positions
    for (int i = 0, n = int(t.size()); i < n; i++) {
        if (t[i] != u'<') continue;
        Tag tag;
        if (!parse_tag(t, i, tag)) continue;
        std::vector<int>& stack = open[tag.name];
        if (!tag.closing) {
            stack.push_back(i);
        } else if (!stack.empty()) {
            closed[size_t(stack.back())] = true;
            stack.pop_back();
        }
        i = tag.end - 1;
    }
    return closed;
}

bool parse_color(const std::string& v, uint8_t out[4]) {
    if (!v.empty() && v[0] == '#') {
        const size_t digits = v.size() - 1;
        if (digits != 6 && digits != 8) return false;
        uint32_t x = 0;
        for (size_t k = 1; k < v.size(); k++) {
            const char c = v[k];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                        : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            x = x << 4 | uint32_t(d);
        }
        if (digits == 6) x = x << 8 | 0xff;
        out[0] = uint8_t(x >> 24), out[1] = uint8_t(x >> 16), out[2] = uint8_t(x >> 8), out[3] = uint8_t(x);
        return true;
    }
    std::string l;
    for (char c : v) l += lower(char16_t(c));
    for (const NamedColor& nc : kColors)
        if (l == nc.name) {
            out[0] = uint8_t(nc.rgba >> 24), out[1] = uint8_t(nc.rgba >> 16), out[2] = uint8_t(nc.rgba >> 8);
            out[3] = uint8_t(nc.rgba);
            return true;
        }
    return false;
}

// Plain text for typographic punctuation, used when the font has no glyph for it.
const char* ascii_stand_in(uint32_t c) {
    switch (c) {
        case 0x2026: return "...";
        case 0x2018: case 0x2019: case 0x201b: case 0x2032: return "'";
        case 0x201c: case 0x201d: case 0x201e: case 0x2033: return "\"";
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: return "-";
        case 0x00a0: case 0x2007: case 0x2009: case 0x202f: return " ";
        default: return nullptr;
    }
}

// --- layout ----------------------------------------------------------------------------------------------------------

struct Line {
    int first = 0, end = 0;  // items [first, end)
    float width = 0;         // by advance
    float ink_left = 0, ink_right = 0;
    bool has_ink = false;
    float ascent = 0, descent = 0, height = 0, advance = 0;
};

struct Placed {
    GlyphQuad g;
    float x = 0;  // pen within its line
    float kern = 0;
};

class Layouter {
public:
    Layouter(GlyphSource& font, std::u16string_view text, const TextSettings& s) : font_(font), text_(text), s_(s) {}

    bool run(TextLayout& out) {
        const bool dyn = font_.dynamic();
        scale_ = s_.scale_factor > 0 ? s_.scale_factor : 1.0f;
        width_ = s_.extents_x * scale_;
        height_ = s_.extents_y * scale_;
        int size = font_.base_size();
        if (dyn) size = to_px(s_.font_size > 0 ? s_.font_size : font_.base_size());
        if (dyn && s_.best_fit) size = best_fit_size();
        measure(size);
        emit(out);
        out.font_size_used = dyn ? int(std::floor(size / scale_ + 0.5f)) : size;
        return true;
    }

private:
    // A dynamic font's pixel size at the canvas scale, truncated as Unity's TextGenerator does: a size-40 text on a
    // canvas scaled by 2/3 (1280x720 against a 1920x1080 reference) renders at 26 px, not 27.
    int to_px(float size) const { return std::clamp(int(size * scale_), 1, 1000); }

    // Items at a base pixel size: characters with their rich text state, tags marked.
    void build_items(int base_size) {
        items_.clear();
        struct State {
            int size, style;
            uint8_t color[4];
        };
        State cur{base_size, s_.style & 3, {color_byte(s_.color.r), color_byte(s_.color.g), color_byte(s_.color.b),
                                            color_byte(s_.color.a)}};
        std::vector<std::pair<std::string, State>> stack;  // the open tags, each with the state before it
        const int n = int(text_.size());
        const std::vector<bool> closed = s_.rich_text ? closed_openers(text_) : std::vector<bool>();
        for (int i = 0; i < n;) {
            if (s_.rich_text && text_[i] == u'<') {
                Tag tag;
                bool taken = false;
                if (parse_tag(text_, i, tag)) {
                    if (tag.closing && !stack.empty() && stack.back().first == tag.name) {
                        cur = stack.back().second;
                        stack.pop_back();
                        taken = true;
                    } else if (!tag.closing && closed[size_t(i)]) {
                        State next = cur;
                        if (tag.name == "b") next.style |= kStyleBold;
                        else if (tag.name == "i") next.style |= kStyleItalic;
                        else if (tag.name == "size") {
                            const float v = float(std::atof(tag.value.c_str()));
                            if (font_.dynamic() && v > 0) next.size = to_px(v);
                        } else if (tag.name == "color") {
                            parse_color(tag.value, next.color);
                        }
                        stack.emplace_back(tag.name, cur);
                        cur = next;
                        taken = true;
                    }
                }
                if (taken) {
                    for (int k = i; k < tag.end; k++) {
                        Item it;
                        it.cp = text_[k];
                        it.src = k;
                        it.tag = true;
                        it.size = cur.size;
                        items_.push_back(it);
                    }
                    i = tag.end;
                    continue;
                }
            }
            Item it;
            it.src = i;
            uint32_t c = text_[i];
            if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && text_[i + 1] >= 0xdc00 && text_[i + 1] < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (text_[i + 1] - 0xdc00);
                it.len = 2;
            } else if (c >= 0xd800 && c < 0xe000) {
                c = 0xfffd;
            }
            it.cp = c;
            it.size = cur.size;
            it.style = cur.style;
            std::memcpy(it.color, cur.color, 4);
            i += it.len;
            // Typographic punctuation the font lacks is drawn with plain ASCII from the same font. Unity's player
            // would take the glyph from an operating system font instead, which Radical doesn't have.
            if (const char* plain = ascii_stand_in(c)) {
                GlyphQuad probe;
                if (!font_.measure(c, it.size, it.style, probe) || !probe.found) {
                    for (const char* p = plain; *p; p++) {
                        Item sub = it;
                        sub.cp = uint32_t(uint8_t(*p));
                        if (p != plain) sub.len = 0;  // the stand-ins after the first take no UTF-16 unit
                        items_.push_back(sub);
                    }
                    continue;
                }
            }
            items_.push_back(it);
        }
    }

    bool drawable(const Item& it) const { return !it.tag && it.cp != u'\n' && (it.cp >= 0x20 || it.cp == u'\t'); }

    // Breaks the items into lines at `size`, with every glyph's metrics and pen position.
    void measure(int size) {
        build_items(size);
        placed_.assign(items_.size(), Placed{});
        for (size_t k = 0; k < items_.size(); k++)
            if (drawable(items_[k])) font_.measure(items_[k].cp, items_[k].size, items_[k].style, placed_[k].g);
        lines_.clear();
        const bool wrap = s_.horizontal_overflow == 0 && width_ > 0;
        const int n = int(items_.size());
        int start = 0;
        while (start <= n) {
            float pen = 0;
            int last_space = -1;
            int prev = -1;  // the previous drawn item, for kerning
            int k = start;
            int line_end = n, next = n + 1;
            for (; k < n; k++) {
                const Item& it = items_[k];
                if (it.cp == u'\n' && !it.tag) {
                    line_end = k + 1;  // the newline belongs to the line it ends
                    next = k + 1;
                    break;
                }
                if (!drawable(it)) continue;
                Placed& p = placed_[k];
                p.kern = 0;
                if (prev >= 0 && items_[prev].size == it.size && p.g.found && placed_[prev].g.found)
                    p.kern = font_.kerning(items_[prev].cp, it.cp, it.size);
                const float adv = p.g.found ? p.g.advance : 0;
                if (wrap && it.cp != u' ' && pen + p.kern + adv > width_ + kFitEpsilon && has_content(start, k)) {
                    if (last_space >= start) {
                        line_end = last_space;  // the space is dropped
                        next = last_space + 1;
                    } else {
                        line_end = k;
                        next = k;
                    }
                    break;
                }
                p.x = pen + p.kern;
                pen = p.x + adv;
                if (it.cp == u' ') last_space = k;
                prev = k;
            }
            if (k >= n) line_end = n, next = n + 1;
            lines_.push_back(make_line(start, line_end, size));
            start = next;
        }
    }

    bool has_content(int from, int to) const {
        for (int k = from; k < to; k++)
            if (drawable(items_[k])) return true;
        return false;
    }

    Line make_line(int first, int end, int size) {
        Line l;
        l.first = first;
        l.end = end;
        int line_size = 0;
        bool any = false;
        for (int k = first; k < end; k++) {
            if (!drawable(items_[k])) continue;
            const Placed& p = placed_[k];
            line_size = std::max(line_size, items_[k].size);
            any = true;
            if (p.g.found) l.width = std::max(l.width, p.x + p.g.advance);
            if (p.g.found && !p.g.empty()) {
                const float a = p.x + p.g.x0, b = p.x + p.g.x1;
                l.ink_left = l.has_ink ? std::min(l.ink_left, a) : a;
                l.ink_right = l.has_ink ? std::max(l.ink_right, b) : b;
                l.has_ink = true;
            }
        }
        if (!any) line_size = size;
        font_.line_metrics(line_size, l.ascent, l.descent, l.height, l.advance);
        return l;
    }

    struct YBounds {
        float min_y = 0;  // lowest line bottom relative to line 0's top (<= 0)
        float max_y = 0;  // highest line top relative to line 0's top (>= 0)
        float height() const { return max_y - min_y; }
    };

    // Vertical span [min_y, max_y] of the first `count` lines relative to line 0's top (y up).
    // Every kept line (including an empty trailing line after '\n') contributes [line_top - height, line_top].
    // With negative lineSpacing, subsequent lines step upward (line_top > 0) and raise max_y above 0.
    YBounds block_y_bounds(size_t count) const {
        if (count == 0) return {};
        float line_top = 0;
        float min_y = -lines_[0].height;
        float max_y = 0;
        for (size_t i = 1; i < count; i++) {
            line_top += (lines_[i].ascent - lines_[i - 1].ascent) - lines_[i].advance * s_.line_spacing;
            min_y = std::min(min_y, line_top - lines_[i].height);
            max_y = std::max(max_y, line_top);
        }
        return {min_y, max_y};
    }

    size_t fitting_lines() const {
        if (s_.vertical_overflow != 0) return lines_.size();
        // Unity's VerticalWrapMode.Truncate checks only downward extent from line 0's top (-min_y <= height_),
        // so upward-stepping negative lineSpacing lines fit as long as line 0's box fits.
        size_t k = 0;
        while (k < lines_.size() && -block_y_bounds(k + 1).min_y <= height_ + kFitEpsilon) k++;
        return k;
    }

    int best_fit_size() {
        int lo = to_px(float(std::max(0, s_.min_size))), hi = to_px(float(std::max(s_.min_size, s_.max_size)));
        auto fits = [&](int size) {
            measure(size);
            if (-block_y_bounds(lines_.size()).min_y > height_ + kFitEpsilon) return false;
            for (const Line& l : lines_)
                if (l.width > width_ + kFitEpsilon) return false;
            return true;
        };
        int best = lo;
        while (lo <= hi) {
            const int mid = (lo + hi) / 2;
            if (fits(mid)) best = mid, lo = mid + 1;
            else hi = mid - 1;
        }
        return best;
    }

    void emit(TextLayout& out) {
        out = TextLayout{};
        const size_t kept = fitting_lines();
        const YBounds bounds = block_y_bounds(kept);
        const float rect_left = -s_.pivot_x * width_;
        const float rect_bottom = -s_.pivot_y * height_;
        const float rect_top = rect_bottom + height_;
        const int halign = s_.anchor % 3, valign = s_.anchor / 3;
        float top = rect_top - bounds.max_y;
        if (valign == 1) top = rect_bottom + height_ * 0.5f - (bounds.min_y + bounds.max_y) * 0.5f;
        else if (valign == 2) top = rect_bottom - bounds.min_y;

        // Every glyph to draw is made ready first; their texture coordinates are read after, once none can move.
        for (size_t li = 0; li < lines_.size() && li < kept; li++)
            for (int k = lines_[li].first; k < lines_[li].end && k < int(items_.size()); k++) {
                const Item& it = items_[size_t(k)];
                if (!drawable(it) || !placed_[size_t(k)].g.found || placed_[size_t(k)].g.empty()) continue;
                GlyphQuad ready;
                font_.glyph(it.cp, it.size, it.style, ready);
            }

        out.chars.assign(text_.size() + 1, UICharInfo{0, 0, 0});
        float block_left = 0, block_width = 0;
        bool any_line = false;
        float baseline = top;
        float pen_end_x = rect_left, pen_end_y = snap_px(top);
        for (size_t li = 0; li < lines_.size(); li++) {
            const Line& l = lines_[li];
            const bool shown = li < kept;
            // Baselines: the first an ascent below the top, then each line's advance times the spacing.
            baseline = li == 0 ? top - l.ascent : baseline - l.advance * s_.line_spacing;
            const float base = snap_px(baseline);
            const float width = s_.align_by_geometry && l.has_ink ? l.ink_right - l.ink_left : l.width;
            float x = rect_left;
            if (halign == 1) x += (width_ - width) * 0.5f;
            else if (halign == 2) x += width_ - width;
            if (s_.align_by_geometry && l.has_ink) x -= l.ink_left;
            x = snap_px(x);
            const float line_top = base + l.ascent;
            if (shown) {
                out.lines.push_back(UILineInfo{l.first < int(items_.size()) ? items_[size_t(l.first)].src
                                                                            : int32_t(text_.size()),
                                               int32_t(std::floor(l.height + 0.5f)), line_top,
                                               l.advance * s_.line_spacing - l.height});
                const float lx = s_.align_by_geometry && l.has_ink ? x + l.ink_left : x;
                block_left = any_line ? std::min(block_left, lx) : lx;
                block_width = std::max(block_width, width);
                any_line = true;
            }
            float pen = 0;
            for (int k = l.first; k < l.end && k < int(items_.size()); k++) {
                const Item& it = items_[size_t(k)];
                const Placed& p = placed_[size_t(k)];
                const float cx = drawable(it) ? x + p.x : x + pen;
                const float adv = drawable(it) && p.g.found ? p.g.advance : 0;
                if (drawable(it)) pen = p.x + adv;
                for (int u = 0; u < it.len && size_t(it.src + u) < text_.size(); u++)
                    out.chars[size_t(it.src + u)] = UICharInfo{cx, line_top, u == 0 ? adv : 0};
                if (!shown || !drawable(it) || !p.g.found || p.g.empty()) continue;
                GlyphQuad g;  // its texture coordinates, now that every glyph of the text is in place
                if (!font_.glyph(it.cp, it.size, it.style, g) || g.empty()) continue;
                const float xs[4] = {cx + g.x0, cx + g.x1, cx + g.x1, cx + g.x0};
                const float ys[4] = {base + g.y1, base + g.y1, base + g.y0, base + g.y0};
                for (int c = 0; c < 4; c++) {
                    UIVertex v{};
                    v.position[0] = xs[c];
                    v.position[1] = ys[c];
                    v.normal[2] = -1.0f;
                    v.tangent[0] = 1.0f;
                    v.tangent[3] = -1.0f;
                    std::memcpy(v.color, it.color, 4);
                    v.uv0[0] = g.u[c];
                    v.uv0[1] = g.v[c];
                    out.verts.push_back(v);
                }
            }
            if (l.end <= int(items_.size())) {
                pen_end_x = x + pen;
                pen_end_y = line_top;
            }
        }
        // Characters in no line (a space dropped at a wrap) sit at the end of the text.
        std::vector<bool> in_line(items_.size(), false);
        for (const Line& l : lines_)
            for (int k = l.first; k < l.end && k < int(items_.size()); k++) in_line[size_t(k)] = true;
        for (size_t k = 0; k < items_.size(); k++)
            if (!in_line[k]) out.chars[size_t(items_[k].src)] = UICharInfo{pen_end_x, pen_end_y, 0};
        out.chars.back() = UICharInfo{pen_end_x, pen_end_y, 0};
        if (any_line) {
            out.extents[0] = block_left;
            out.extents[1] = top + bounds.min_y;
            out.extents[2] = block_width;
            out.extents[3] = bounds.height();
        }
    }

    GlyphSource& font_;
    std::u16string_view text_;
    const TextSettings& s_;
    float scale_ = 1, width_ = 0, height_ = 0;
    std::vector<Item> items_;
    std::vector<Placed> placed_;
    std::vector<Line> lines_;
};

}  // namespace

bool layout_text(GlyphSource& font, std::u16string_view text, const TextSettings& s, TextLayout& out) {
    out = TextLayout{};
    if (text.empty()) {
        out.chars.push_back(UICharInfo{0, 0, 0});
        return true;
    }
    Layouter l(font, text, s);
    return l.run(out);
}

}  // namespace radical::text
