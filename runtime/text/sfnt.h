// The font files of legacy Font assets (TrueType and OpenType), read for their outlines and metrics: Unity's
// dynamic fonts keep the whole file in the asset (m_FontData) and render glyphs from it at run time.
//
// FontFace reads what drawing text needs and nothing else: the tables' directory (a collection's first font), cmap
// (formats 0, 4, 6, 12, Unicode first), head, hhea, hmtx, maxp, 'kern' format 0 (the pairs FreeType's FT_Get_Kerning
// reads; GPOS isn't read), and outlines from glyf (simple and composite glyphs) or CFF (Type 2 charstrings, CID-keyed
// fonts included). No hinting: Unity's default rendering mode (Smooth) renders unhinted outlines. Every read is
// bounds-checked: the data is the game's, not ours to trust.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "core/heap_bytes.h"

namespace radical::text {

// One outline command in font units, y up. A path is a list of contours, each starting with Move; Close ends one.
struct PathCmd {
    enum Kind : uint8_t { Move, Line, Quad, Cubic, Close };
    Kind kind = Move;
    // Move/Line: the point in [0]. Quad: control [0], end [1]. Cubic: controls [0] and [1], end [2].
    float x[3] = {0, 0, 0};
    float y[3] = {0, 0, 0};
};
using Path = std::vector<PathCmd>;

// Limits on what one glyph may cost to read (corrupt data): the glyphs a composite may visit, and its commands.
constexpr int kMaxGlyphParts = 64;
constexpr size_t kMaxOutlineCommands = 1 << 16;

struct FaceMetrics {
    int units_per_em = 1000;
    int ascender = 0;   // hhea
    int descender = 0;  // hhea, negative below the baseline
    int line_gap = 0;   // hhea
};

class FontFace {
public:
    // Reads a TrueType or OpenType (CFF) font, or the first font of a collection. Null if the data isn't one.
    static std::unique_ptr<FontFace> parse(std::vector<uint8_t> data);

    const FaceMetrics& metrics() const { return metrics_; }
    uint32_t glyph_count() const { return num_glyphs_; }
    bool is_cff() const { return cff_ != 0; }
    bool has_kerning() const { return kern_count_ > 0; }
    size_t raw_bytes() const { return data_.size(); }
    HeapBytes memory_bytes() const;
    // The glyph for a Unicode code point, or 0 (.notdef) when the font has none.
    uint32_t glyph_index(uint32_t codepoint) const;
    // Advance width in font units.
    int advance(uint32_t glyph) const;
    // 'kern' format 0 adjustment between two glyphs in font units, or 0.
    int kerning(uint32_t left, uint32_t right) const;
    // The glyph's outline. False if its data is malformed; true with an empty path for a glyph with no outline
    // (a space).
    bool outline(uint32_t glyph, Path& out) const;

private:
    FontFace() = default;
    bool init();
    bool glyf_outline(uint32_t glyph, Path& out, int depth, int& budget) const;
    bool cff_outline(uint32_t glyph, Path& out) const;
    bool init_cff();

    std::vector<uint8_t> data_;
    FaceMetrics metrics_;
    uint32_t num_glyphs_ = 0;
    uint32_t num_hmetrics_ = 0;
    uint32_t hmtx_ = 0, hmtx_len_ = 0;
    uint32_t loca_ = 0, loca_len_ = 0, glyf_ = 0, glyf_len_ = 0;
    bool loca_long_ = false;
    uint32_t cmap_sub_ = 0;  // offset of the chosen cmap subtable, 0 if none
    uint32_t cmap_sub_len_ = 0;
    uint16_t cmap_format_ = 0;
    uint32_t kern_pairs_ = 0, kern_count_ = 0;  // format 0 pairs (6 bytes each)
    // CFF
    uint32_t cff_ = 0, cff_len_ = 0;
    struct Index {
        uint32_t count = 0, off_size = 0, offsets = 0, data = 0;  // absolute offsets into data_
    };
    struct PrivateDict {
        Index subrs;
    };
    Index cff_charstrings_, cff_gsubrs_;
    std::vector<PrivateDict> cff_privates_;  // one, or one per FD of a CID-keyed font
    uint32_t cff_fdselect_ = 0;              // 0: not CID-keyed
    bool cff_index_entry(const Index& idx, uint32_t i, uint32_t& start, uint32_t& end) const;
    bool cff_read_index(uint32_t at, Index& out, uint32_t& next) const;
    bool cff_read_private(uint32_t dict_start, uint32_t dict_end, PrivateDict& out) const;
    uint32_t cff_fd_of(uint32_t glyph) const;
};

namespace detail {

// A CFF DICT's operands and operators, in order (exposed for unit tests).
struct CffDictEntry {
    int op = 0;  // 0-21, or 1200 + n for escape 12 n
    double args[4] = {0, 0, 0, 0};
    int nargs = 0;
};

bool parse_cff_dict(const uint8_t* p, uint32_t n, std::vector<CffDictEntry>& out);
bool cff_dict_u32_in_range(double v, uint32_t max_val, uint32_t& out);

}  // namespace detail

}  // namespace radical::text
