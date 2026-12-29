// Tiny TrueType and OpenType (CFF) fonts built in memory for the text tests: no font files in the repo.
//
// Both have units_per_em 1000, ascender 800, descender -200, line gap 0, and these glyphs:
//   1 'A': a 500 x 700 square at the origin, outer contour clockwise (TrueType's way)
//   2 'B': the same square drawn counter-clockwise
//   3 'C': a 500 x 700 square with a 100..400 x 100..600 hole (TrueType only)
//   4 'D': a triangle (0,0) (500,0) (250,700) (TrueType only)
//   5 'E': a composite of 'A' moved by (100, 50) (TrueType only)
//   6 'F': a quadratic bump: on (0,0), off (250,700), on (500,0) (TrueType only)
//   7 ' ': no outline
//   8 'G': a composite of eight 9s, each a composite of eight 'A's (73 glyphs to read: over the reader's budget)
// Advances: 600 for every glyph, 300 for the space. 'kern': A then B is -50.
// The CFF font has glyphs 1, 2 and 7 ('A' and 'B' as squares drawn with a local subroutine), 3 'C' as a cubic, and
// 4 'D' whose charstring arithmetic overflows (30000 * 30000 * 30000) before a moveto.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace radical::test_fonts {

class Buf {
public:
    std::vector<uint8_t> b;
    void u8(int v) { b.push_back(uint8_t(v)); }
    void u16(int v) { u8(v >> 8), u8(v); }
    void i16(int v) { u16(v & 0xffff); }
    void u32(uint32_t v) { u16(int(v >> 16)), u16(int(v & 0xffff)); }
    void tag(const char* t) { for (int i = 0; i < 4; i++) u8(t[i]); }
    void bytes(const std::vector<uint8_t>& o) { b.insert(b.end(), o.begin(), o.end()); }
    void pad4() { while (b.size() % 4) u8(0); }
};

struct Table {
    const char* tag;
    std::vector<uint8_t> data;
};

inline std::vector<uint8_t> sfnt(uint32_t version, std::vector<Table> tables) {
    Buf out;
    out.u32(version);
    out.u16(int(tables.size()));
    out.u16(0), out.u16(0), out.u16(0);
    uint32_t offset = 12 + 16 * uint32_t(tables.size());
    std::vector<uint32_t> offsets;
    for (const Table& t : tables) {
        offsets.push_back(offset);
        offset += (uint32_t(t.data.size()) + 3) & ~3u;
    }
    for (size_t i = 0; i < tables.size(); i++) {
        out.tag(tables[i].tag);
        out.u32(0);
        out.u32(offsets[i]);
        out.u32(uint32_t(tables[i].data.size()));
    }
    for (const Table& t : tables) {
        out.bytes(t.data);
        out.pad4();
    }
    return out.b;
}

inline std::vector<uint8_t> common_head(bool long_loca) {
    Buf h;
    h.u32(0x00010000), h.u32(0x00010000), h.u32(0), h.u32(0x5F0F3CF5);
    h.u16(0), h.u16(1000);  // flags, unitsPerEm
    for (int i = 0; i < 16; i++) h.u8(0);  // created, modified
    h.i16(0), h.i16(-200), h.i16(600), h.i16(800);  // bbox
    h.u16(0), h.u16(8), h.i16(2), h.i16(long_loca ? 1 : 0), h.i16(0);
    return h.b;
}

inline std::vector<uint8_t> common_hhea(int nmetrics, int ascender = 800, int descender = -200, int line_gap = 0) {
    Buf h;
    h.u32(0x00010000);
    h.i16(ascender), h.i16(descender), h.i16(line_gap);  // ascender, descender, lineGap
    h.u16(600), h.i16(0), h.i16(0), h.i16(600), h.i16(1), h.i16(0), h.i16(0);
    for (int i = 0; i < 4; i++) h.i16(0);
    h.i16(0), h.u16(nmetrics);
    return h.b;
}

inline std::vector<uint8_t> common_maxp(int nglyphs, bool cff) {
    Buf m;
    m.u32(cff ? 0x00005000 : 0x00010000);
    m.u16(nglyphs);
    if (!cff)
        for (int i = 0; i < 13; i++) m.u16(i == 0 ? 64 : 0);
    return m.b;
}

// cmap format 4 mapping each character to its glyph.
inline std::vector<uint8_t> common_cmap(const std::vector<std::pair<int, int>>& map) {
    Buf sub;
    // One segment per character, plus the final 0xFFFF one.
    const int segs = int(map.size()) + 1;
    sub.u16(4), sub.u16(16 + segs * 8), sub.u16(0);
    sub.u16(segs * 2), sub.u16(0), sub.u16(0), sub.u16(0);
    for (auto& m : map) sub.u16(m.first);
    sub.u16(0xffff);
    sub.u16(0);
    for (auto& m : map) sub.u16(m.first);
    sub.u16(0xffff);
    for (auto& m : map) sub.i16((m.second - m.first) & 0xffff);
    sub.u16(1);
    for (int i = 0; i < segs; i++) sub.u16(0);
    Buf c;
    c.u16(0), c.u16(1);
    c.u16(3), c.u16(1), c.u32(12);
    c.bytes(sub.b);
    return c.b;
}

inline std::vector<uint8_t> common_hmtx(int nglyphs, int space_glyph) {
    Buf h;
    for (int g = 0; g < nglyphs; g++) h.u16(g == space_glyph ? 300 : 600), h.i16(0);
    return h.b;
}

inline std::vector<uint8_t> common_kern() {
    Buf k;
    k.u16(0), k.u16(1);
    k.u16(0), k.u16(6 + 8 + 6), k.u16(0x0001);
    k.u16(1), k.u16(6), k.u16(0), k.u16(0);
    k.u16(1), k.u16(2), k.i16(-50);
    return k.b;
}

// A simple glyph from contours of (x, y, on-curve) points, every coordinate as a 16-bit value.
struct P {
    int x, y;
    bool on = true;
};
inline std::vector<uint8_t> simple_glyph(const std::vector<std::vector<P>>& contours) {
    Buf g;
    g.i16(int(contours.size()));
    g.i16(0), g.i16(0), g.i16(500), g.i16(700);
    int end = -1;
    for (auto& c : contours) g.u16(end += int(c.size()));
    g.u16(0);  // no instructions
    for (auto& c : contours)
        for (auto& p : c) g.u8(p.on ? 1 : 0);
    int prev = 0;
    for (auto& c : contours)
        for (auto& p : c) g.i16(p.x - prev), prev = p.x;
    prev = 0;
    for (auto& c : contours)
        for (auto& p : c) g.i16(p.y - prev), prev = p.y;
    return g.b;
}

inline std::vector<uint8_t> make_ttf() {
    std::vector<std::vector<uint8_t>> glyphs(10);
    const std::vector<P> cw = {{0, 0}, {0, 700}, {500, 700}, {500, 0}};
    const std::vector<P> ccw = {{0, 0}, {500, 0}, {500, 700}, {0, 700}};
    glyphs[1] = simple_glyph({cw});
    glyphs[2] = simple_glyph({ccw});
    glyphs[3] = simple_glyph({cw, {{100, 100}, {400, 100}, {400, 600}, {100, 600}}});
    glyphs[4] = simple_glyph({{{0, 0}, {250, 700}, {500, 0}}});
    {
        Buf c;
        c.i16(-1), c.i16(0), c.i16(0), c.i16(600), c.i16(750);
        c.u16(0x0001 | 0x0002), c.u16(1), c.i16(100), c.i16(50);  // ARG_1_AND_2_ARE_WORDS | ARGS_ARE_XY_VALUES
        glyphs[5] = c.b;
    }
    glyphs[6] = simple_glyph({{{0, 0}, {250, 700, false}, {500, 0}}});
    auto fan = [](int component) {
        Buf c;
        c.i16(-1), c.i16(0), c.i16(0), c.i16(500), c.i16(700);
        for (int i = 0; i < 8; i++) c.u16(0x0001 | 0x0002 | (i < 7 ? 0x0020 : 0)), c.u16(component), c.i16(0), c.i16(0);
        return c.b;
    };
    glyphs[8] = fan(9);
    glyphs[9] = fan(1);
    Buf glyf, loca;
    for (auto& g : glyphs) {
        loca.u32(uint32_t(glyf.b.size()));
        glyf.bytes(g);
        glyf.pad4();
    }
    loca.u32(uint32_t(glyf.b.size()));
    return sfnt(0x00010000,
                {{"cmap", common_cmap({{' ', 7}, {'A', 1}, {'B', 2}, {'C', 3}, {'D', 4}, {'E', 5}, {'F', 6}, {'G', 8}})},
                 {"glyf", glyf.b},
                 {"head", common_head(true)},
                 {"hhea", common_hhea(10)},
                 {"hmtx", common_hmtx(10, 7)},
                 {"kern", common_kern()},
                 {"loca", loca.b},
                 {"maxp", common_maxp(10, false)}});
}

// --- CFF -------------------------------------------------------------------------------------------------------------

inline void cff_num(Buf& b, int v) { b.u8(28), b.i16(v); }  // a charstring or dict operand, 3 bytes
inline void dict_int(Buf& b, int v) { b.u8(29), b.u32(uint32_t(v)); }  // a 5-byte dict operand

inline std::vector<uint8_t> cff_index(const std::vector<std::vector<uint8_t>>& items) {
    Buf b;
    b.u16(int(items.size()));
    if (items.empty()) return b.b;
    b.u8(4);
    uint32_t off = 1;
    b.u32(off);
    for (auto& it : items) b.u32(off += uint32_t(it.size()));
    for (auto& it : items) b.bytes(it);
    return b.b;
}

inline std::vector<uint8_t> make_cff_table() {
    // Charstrings: .notdef, A (via a subroutine), B, C, space.
    auto square = [](bool clockwise_y_up, bool use_subr) {
        Buf c;
        cff_num(c, 0), cff_num(c, 0), c.u8(21);  // rmoveto
        if (clockwise_y_up) {
            cff_num(c, 0), cff_num(c, 700), c.u8(5);
            cff_num(c, 500), cff_num(c, 0), c.u8(5);
            cff_num(c, 0), cff_num(c, -700), c.u8(5);
        } else if (use_subr) {
            cff_num(c, -107), c.u8(10);  // callsubr 0: 500 0 rlineto 0 700 rlineto
            cff_num(c, -500), cff_num(c, 0), c.u8(5);
        } else {
            cff_num(c, 500), cff_num(c, 0), c.u8(5);
            cff_num(c, 0), cff_num(c, 700), c.u8(5);
            cff_num(c, -500), cff_num(c, 0), c.u8(5);
        }
        c.u8(14);
        return c.b;
    };
    Buf notdef, space, curve;
    notdef.u8(14);
    space.u8(14);
    // C: (0,0) -> cubic to (500,0) through (0,700) (500,700), back down the chord.
    cff_num(curve, 0), cff_num(curve, 0), curve.u8(21);
    cff_num(curve, 0), cff_num(curve, 700), cff_num(curve, 500), cff_num(curve, 0), cff_num(curve, 0),
        cff_num(curve, -700), curve.u8(8);
    curve.u8(14);
    Buf overflow;  // 30000 30000 mul 30000 mul 0 rmoveto endchar
    cff_num(overflow, 30000), cff_num(overflow, 30000), overflow.u8(12), overflow.u8(24);
    cff_num(overflow, 30000), overflow.u8(12), overflow.u8(24);
    cff_num(overflow, 0), overflow.u8(21), overflow.u8(14);
    const std::vector<std::vector<uint8_t>> charstrings = {notdef.b, square(false, true), square(true, false), curve.b,
                                                           overflow.b, std::vector<uint8_t>(),
                                                           std::vector<uint8_t>(), space.b};
    std::vector<std::vector<uint8_t>> cs = charstrings;
    for (auto& c : cs)
        if (c.empty()) c = notdef.b;
    Buf subr;
    cff_num(subr, 500), cff_num(subr, 0), subr.u8(5);
    cff_num(subr, 0), cff_num(subr, 700), subr.u8(5);
    subr.u8(11);
    const std::vector<uint8_t> subrs = cff_index({subr.b});

    // Layout: header(4) | name INDEX | top DICT INDEX | string INDEX | gsubr INDEX | charstrings | private | subrs
    const std::vector<uint8_t> names = cff_index({{'T'}});
    const std::vector<uint8_t> strings = cff_index({});
    const std::vector<uint8_t> gsubrs = cff_index({});
    const std::vector<uint8_t> charstrings_index = cff_index(cs);
    Buf priv;
    dict_int(priv, 0), priv.u8(21);  // nominalWidthX 0
    dict_int(priv, 0), priv.u8(19);  // Subrs, offset filled below
    const size_t priv_size = priv.b.size();
    Buf top_probe;
    dict_int(top_probe, 0), top_probe.u8(17);
    dict_int(top_probe, 0), dict_int(top_probe, 0), top_probe.u8(18);
    const size_t top_index_size = cff_index({top_probe.b}).size();
    const size_t cs_off = 4 + names.size() + top_index_size + strings.size() + gsubrs.size();
    const size_t priv_off = cs_off + charstrings_index.size();
    Buf top;
    dict_int(top, int(cs_off)), top.u8(17);
    dict_int(top, int(priv_size)), dict_int(top, int(priv_off)), top.u8(18);
    Buf p2;
    dict_int(p2, 0), p2.u8(21);
    dict_int(p2, int(priv_size)), p2.u8(19);  // subrs right after the private dict
    Buf out;
    out.u8(1), out.u8(0), out.u8(4), out.u8(4);
    out.bytes(names);
    out.bytes(cff_index({top.b}));
    out.bytes(strings);
    out.bytes(gsubrs);
    out.bytes(charstrings_index);
    out.bytes(p2.b);
    out.bytes(subrs);
    return out.b;
}

inline std::vector<uint8_t> make_otf_from_cff(std::vector<uint8_t> cff_table) {
    return sfnt(0x4F54544F,  // 'OTTO'
                {{"CFF ", std::move(cff_table)},
                 {"cmap", common_cmap({{' ', 7}, {'A', 1}, {'B', 2}, {'C', 3}, {'D', 4}})},
                 {"head", common_head(false)},
                 {"hhea", common_hhea(8)},
                 {"hmtx", common_hmtx(8, 7)},
                 {"maxp", common_maxp(8, true)}});
}

inline std::vector<uint8_t> make_otf() { return make_otf_from_cff(make_cff_table()); }

// A CID-keyed OpenType CFF font whose FDArray and FD Private DICT live at odd offsets past 16 MiB (2^24), where
// 32-bit float loses the low bit. FD 0 has a Private DICT with a local subroutine used by 'A'; FD 1 omits Private
// (ps == 0) and draws 'B' directly.
inline std::vector<uint8_t> make_large_cid_otf(uint32_t fdarray_target_off = 0x01447d83u) {
    auto square = [](bool clockwise_y_up, bool use_subr) {
        Buf c;
        cff_num(c, 0), cff_num(c, 0), c.u8(21);  // rmoveto
        if (clockwise_y_up) {
            cff_num(c, 0), cff_num(c, 700), c.u8(5);
            cff_num(c, 500), cff_num(c, 0), c.u8(5);
            cff_num(c, 0), cff_num(c, -700), c.u8(5);
        } else if (use_subr) {
            cff_num(c, -107), c.u8(10);  // callsubr 0
            cff_num(c, -500), cff_num(c, 0), c.u8(5);
        }
        c.u8(14);
        return c.b;
    };
    Buf notdef;
    notdef.u8(14);
    const std::vector<std::vector<uint8_t>> cs = {notdef.b, square(false, true), square(true, false),
                                                  notdef.b, notdef.b,            notdef.b,
                                                  notdef.b, notdef.b};
    Buf subr;
    cff_num(subr, 500), cff_num(subr, 0), subr.u8(5);
    cff_num(subr, 0), cff_num(subr, 700), subr.u8(5);
    subr.u8(11);
    const std::vector<uint8_t> subrs = cff_index({subr.b});

    const std::vector<uint8_t> names = cff_index({{'C'}});
    const std::vector<uint8_t> strings = cff_index({});
    const std::vector<uint8_t> gsubrs = cff_index({});
    const std::vector<uint8_t> charstrings_index = cff_index(cs);

    // FDSelect format 3: glyphs [0, 2) -> FD 0, glyphs [2, 8) -> FD 1.
    Buf fdselect;
    fdselect.u8(3);
    fdselect.u16(2);
    fdselect.u16(0), fdselect.u8(0);
    fdselect.u16(2), fdselect.u8(1);
    fdselect.u16(8);

    Buf priv_probe;
    dict_int(priv_probe, 0), priv_probe.u8(21);
    dict_int(priv_probe, 0), priv_probe.u8(19);
    const uint32_t priv_size = uint32_t(priv_probe.b.size());

    Buf fd0_probe;
    dict_int(fd0_probe, 0), dict_int(fd0_probe, 0), fd0_probe.u8(18);
    const uint32_t fdarray_size = uint32_t(cff_index({fd0_probe.b, {}}).size());

    Buf top_probe;
    dict_int(top_probe, 0), top_probe.u8(17);
    dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(36);
    dict_int(top_probe, 0), top_probe.u8(12), top_probe.u8(37);
    const uint32_t top_index_size = uint32_t(cff_index({top_probe.b}).size());

    const uint32_t cs_off = 4u + uint32_t(names.size()) + top_index_size + uint32_t(strings.size()) +
                            uint32_t(gsubrs.size());
    const uint32_t fdselect_off = cs_off + uint32_t(charstrings_index.size());
    const uint32_t fdarray_off =
        fdarray_target_off > fdselect_off + fdselect.b.size() ? fdarray_target_off : uint32_t(fdselect_off + fdselect.b.size()) | 1u;
    // Place FD 0's Private DICT at an odd offset after FDArray (also > 16 MiB).
    uint32_t priv_off = fdarray_off + fdarray_size;
    if ((priv_off & 1u) == 0) priv_off++;

    Buf top;
    dict_int(top, int(cs_off)), top.u8(17);
    dict_int(top, int(fdarray_off)), top.u8(12), top.u8(36);
    dict_int(top, int(fdselect_off)), top.u8(12), top.u8(37);

    Buf fd0;
    dict_int(fd0, int(priv_size)), dict_int(fd0, int(priv_off)), fd0.u8(18);
    const std::vector<uint8_t> fdarray = cff_index({fd0.b, {}});

    Buf priv;
    dict_int(priv, 0), priv.u8(21);
    dict_int(priv, int(priv_size)), priv.u8(19);

    Buf out;
    out.b.reserve(priv_off + priv_size + subrs.size());
    out.u8(1), out.u8(0), out.u8(4), out.u8(4);
    out.bytes(names);
    out.bytes(cff_index({top.b}));
    out.bytes(strings);
    out.bytes(gsubrs);
    out.bytes(charstrings_index);
    out.bytes(fdselect.b);
    out.b.resize(fdarray_off, 0);
    out.bytes(fdarray);
    out.b.resize(priv_off, 0);
    out.bytes(priv.b);
    out.bytes(subrs);
    return make_otf_from_cff(std::move(out.b));
}

}  // namespace radical::test_fonts
