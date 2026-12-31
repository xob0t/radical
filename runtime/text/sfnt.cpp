#include "text/sfnt.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace radical::text {

namespace {

constexpr uint32_t tag(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) << 24 | uint32_t(uint8_t(b)) << 16 | uint32_t(uint8_t(c)) << 8 | uint32_t(uint8_t(d));
}

// Big-endian reads that answer 0 past the end; callers check ranges where a wrong 0 would matter.
struct Reader {
    const uint8_t* p;
    uint32_t n;
    bool has(uint32_t off, uint32_t len) const { return off <= n && len <= n - off; }
    uint8_t u8(uint32_t o) const { return o < n ? p[o] : 0; }
    uint16_t u16(uint32_t o) const { return has(o, 2) ? uint16_t(p[o] << 8 | p[o + 1]) : 0; }
    int16_t i16(uint32_t o) const { return int16_t(u16(o)); }
    uint32_t u32(uint32_t o) const {
        return has(o, 4) ? uint32_t(p[o]) << 24 | uint32_t(p[o + 1]) << 16 | uint32_t(p[o + 2]) << 8 | p[o + 3] : 0;
    }
};

// Builds a path from absolute points, joining contours as the rasterizer expects.
struct PathBuilder {
    Path& out;
    bool open = false;
    float sx = 0, sy = 0;
    void move(float x, float y) {
        close();
        PathCmd c;
        c.kind = PathCmd::Move;
        c.x[0] = x;
        c.y[0] = y;
        out.push_back(c);
        open = true;
        sx = x;
        sy = y;
    }
    void line(float x, float y) {
        PathCmd c;
        c.kind = PathCmd::Line;
        c.x[0] = x;
        c.y[0] = y;
        out.push_back(c);
    }
    void quad(float cx, float cy, float x, float y) {
        PathCmd c;
        c.kind = PathCmd::Quad;
        c.x[0] = cx;
        c.y[0] = cy;
        c.x[1] = x;
        c.y[1] = y;
        out.push_back(c);
    }
    void cubic(float c1x, float c1y, float c2x, float c2y, float x, float y) {
        PathCmd c;
        c.kind = PathCmd::Cubic;
        c.x[0] = c1x;
        c.y[0] = c1y;
        c.x[1] = c2x;
        c.y[1] = c2y;
        c.x[2] = x;
        c.y[2] = y;
        out.push_back(c);
    }
    void close() {
        if (!open) return;
        PathCmd c;
        c.kind = PathCmd::Close;
        out.push_back(c);
        open = false;
    }
};

}  // namespace

std::unique_ptr<FontFace> FontFace::parse(std::vector<uint8_t> data) {
    std::unique_ptr<FontFace> f(new FontFace());
    f->data_ = std::move(data);
    if (!f->init()) return nullptr;
    return f;
}

HeapBytes FontFace::memory_bytes() const {
    HeapBytes h;
    h.add(sizeof(FontFace));
    h.add(data_.capacity());
    h.add(cff_privates_.capacity() * sizeof(PrivateDict));
    return h;
}

bool FontFace::init() {
    if (data_.size() > 0x7fffffffu) return false;
    const Reader r{data_.data(), uint32_t(data_.size())};
    uint32_t base = 0;
    if (r.u32(0) == tag('t', 't', 'c', 'f')) base = r.u32(12);  // a collection: its first font
    const uint32_t version = r.u32(base);
    if (version != 0x00010000u && version != tag('t', 'r', 'u', 'e') && version != tag('O', 'T', 'T', 'O')) return false;
    const uint32_t num_tables = r.u16(base + 4);
    if (!r.has(base + 12, num_tables * 16)) return false;
    uint32_t head = 0, hhea = 0, maxp = 0, cmap = 0, kern = 0, cmap_len = 0, kern_len = 0;
    uint32_t head_len = 0, hhea_len = 0, maxp_len = 0;
    for (uint32_t i = 0; i < num_tables; i++) {
        const uint32_t rec = base + 12 + i * 16;
        const uint32_t t = r.u32(rec), off = r.u32(rec + 8), len = r.u32(rec + 12);
        if (!r.has(off, len)) continue;
        if (t == tag('h', 'e', 'a', 'd')) head = off, head_len = len;
        else if (t == tag('h', 'h', 'e', 'a')) hhea = off, hhea_len = len;
        else if (t == tag('m', 'a', 'x', 'p')) maxp = off, maxp_len = len;
        else if (t == tag('c', 'm', 'a', 'p')) cmap = off, cmap_len = len;
        else if (t == tag('h', 'm', 't', 'x')) hmtx_ = off, hmtx_len_ = len;
        else if (t == tag('l', 'o', 'c', 'a')) loca_ = off, loca_len_ = len;
        else if (t == tag('g', 'l', 'y', 'f')) glyf_ = off, glyf_len_ = len;
        else if (t == tag('C', 'F', 'F', ' ')) cff_ = off, cff_len_ = len;
        else if (t == tag('k', 'e', 'r', 'n')) kern = off, kern_len = len;
    }
    if (!head || head_len < 54 || !hhea || hhea_len < 36 || !maxp || maxp_len < 6 || !cmap) return false;
    metrics_.units_per_em = r.u16(head + 18);
    if (metrics_.units_per_em < 16 || metrics_.units_per_em > 16384) return false;
    loca_long_ = r.i16(head + 50) != 0;
    metrics_.ascender = r.i16(hhea + 4);
    metrics_.descender = r.i16(hhea + 6);
    metrics_.line_gap = r.i16(hhea + 8);
    num_hmetrics_ = r.u16(hhea + 34);
    num_glyphs_ = r.u16(maxp + 4);
    if (num_hmetrics_ == 0 || uint64_t(num_hmetrics_) * 4 > hmtx_len_) num_hmetrics_ = hmtx_len_ / 4;

    // cmap: a Unicode subtable, full-range first (FreeType's choice), in a format this reads.
    int best = 0;
    const uint32_t nsub = r.u16(cmap + 2);
    for (uint32_t i = 0; i < nsub && r.has(cmap + 4 + i * 8, 8); i++) {
        const uint16_t platform = r.u16(cmap + 4 + i * 8), encoding = r.u16(cmap + 6 + i * 8);
        const uint32_t off = cmap + r.u32(cmap + 8 + i * 8);
        if (off >= cmap + cmap_len || !r.has(off, 6)) continue;
        const uint16_t format = r.u16(off);
        if (format != 0 && format != 4 && format != 6 && format != 12) continue;
        int score = 0;
        const bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
        if (unicode) score = format == 12 ? 4 : 3;
        else if (platform == 3 && encoding == 0) score = 2;  // symbol: codes at U+F0xx
        else if (platform == 1 && encoding == 0) score = 1;  // Mac Roman: the ASCII half is the same
        if (score > best) {
            // The subtable's own declared length, within the cmap table: lookups read nothing past it.
            const uint32_t declared = format == 12 ? r.u32(off + 4) : r.u16(off + 2);
            best = score, cmap_sub_ = off, cmap_format_ = format;
            cmap_sub_len_ = std::min(declared, cmap + cmap_len - off);
        }
    }
    if (!cmap_sub_) return false;

    // 'kern' (Microsoft version 0): horizontal format 0 subtables, summed as FreeType does.
    if (kern && kern_len >= 4 && r.u16(kern) == 0) {
        const uint32_t ntab = r.u16(kern + 2);
        uint32_t at = kern + 4;
        for (uint32_t i = 0; i < ntab && r.has(at, 6); i++) {
            const uint32_t len = r.u16(at + 2);
            const uint16_t coverage = r.u16(at + 4);
            if ((coverage >> 8) == 0 && (coverage & 0x1) && !(coverage & 0x4) && r.has(at + 6, 8)) {
                const uint32_t n = r.u16(at + 6);
                if (r.has(at + 14, n * 6) && at + 14 + n * 6 <= kern + kern_len && kern_count_ == 0) {
                    kern_pairs_ = at + 14;
                    kern_count_ = n;
                }
            }
            if (len < 6) break;
            at += len;
        }
    }
    if (cff_) return init_cff();
    return glyf_ && loca_;
}

uint32_t FontFace::glyph_index(uint32_t cp) const {
    const Reader r{data_.data() + cmap_sub_, cmap_sub_len_};
    auto look = [&](uint32_t c) -> uint32_t {
        const uint32_t s = 0;
        switch (cmap_format_) {
            case 0:
                return c < 256 ? r.u8(s + 6 + c) : 0;
            case 6: {
                const uint32_t first = r.u16(s + 6), count = r.u16(s + 8);
                return c >= first && c - first < count ? r.u16(s + 10 + (c - first) * 2) : 0;
            }
            case 4: {
                if (c > 0xffff) return 0;
                const uint32_t segs = r.u16(s + 6) / 2;
                const uint32_t ends = s + 14, starts = ends + segs * 2 + 2, deltas = starts + segs * 2,
                               ranges = deltas + segs * 2;
                if (!r.has(ends, segs * 8 + 2)) return 0;
                uint32_t lo = 0, hi = segs;  // the first segment whose end >= c
                while (lo < hi) {
                    const uint32_t mid = (lo + hi) / 2;
                    if (r.u16(ends + mid * 2) < c) lo = mid + 1;
                    else hi = mid;
                }
                if (lo >= segs) return 0;
                const uint32_t start = r.u16(starts + lo * 2);
                if (c < start) return 0;
                const uint16_t delta = r.u16(deltas + lo * 2);
                const uint32_t ro = r.u16(ranges + lo * 2);
                if (ro == 0) return (c + delta) & 0xffff;
                const uint16_t g = r.u16(ranges + lo * 2 + ro + (c - start) * 2);
                return g ? (g + delta) & 0xffff : 0;
            }
            case 12: {
                const uint32_t groups = r.u32(s + 12);
                if (!r.has(s + 16, uint32_t(std::min<uint64_t>(uint64_t(groups) * 12, 0xffffffffu)))) return 0;
                uint32_t lo = 0, hi = groups;
                while (lo < hi) {
                    const uint32_t mid = (lo + hi) / 2;
                    const uint32_t g = s + 16 + mid * 12;
                    if (c < r.u32(g)) hi = mid;
                    else if (c > r.u32(g + 4)) lo = mid + 1;
                    else return r.u32(g + 8) + (c - r.u32(g));
                }
                return 0;
            }
        }
        return 0;
    };
    uint32_t g = look(cp);
    if (!g && cp < 0x100) g = look(0xf000 | cp);  // a symbol font's codes
    return g < num_glyphs_ ? g : 0;
}

int FontFace::advance(uint32_t glyph) const {
    if (num_hmetrics_ == 0) return 0;
    const Reader r{data_.data(), uint32_t(data_.size())};
    const uint32_t i = std::min(glyph, num_hmetrics_ - 1);
    return r.u16(hmtx_ + i * 4);
}

int FontFace::kerning(uint32_t left, uint32_t right) const {
    if (!kern_count_) return 0;
    const Reader r{data_.data(), uint32_t(data_.size())};
    const uint32_t key = left << 16 | right;
    uint32_t lo = 0, hi = kern_count_;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        const uint32_t k = r.u32(kern_pairs_ + mid * 6);
        if (k < key) lo = mid + 1;
        else if (k > key) hi = mid;
        else return r.i16(kern_pairs_ + mid * 6 + 4);
    }
    return 0;
}

bool FontFace::outline(uint32_t glyph, Path& out) const {
    out.clear();
    if (glyph >= num_glyphs_) return false;
    int budget = kMaxGlyphParts;
    return cff_ ? cff_outline(glyph, out) : glyf_outline(glyph, out, 0, budget);
}

// --- glyf ----------------------------------------------------------------------------------------------------------

// `budget`: the glyphs this outline may still read, shared by all its components (a corrupt font's composites can
// fan out exponentially within the depth limit).
bool FontFace::glyf_outline(uint32_t glyph, Path& out, int depth, int& budget) const {
    if (depth > 8 || --budget < 0) return false;
    const Reader r{data_.data(), uint32_t(data_.size())};
    uint32_t start, end;
    if (loca_long_) {
        if (uint64_t(glyph + 1) * 4 + 4 > loca_len_) return false;
        start = r.u32(loca_ + glyph * 4);
        end = r.u32(loca_ + glyph * 4 + 4);
    } else {
        if (uint64_t(glyph + 1) * 2 + 2 > loca_len_) return false;
        start = uint32_t(r.u16(loca_ + glyph * 2)) * 2;
        end = uint32_t(r.u16(loca_ + glyph * 2 + 2)) * 2;
    }
    if (end <= start) return true;  // no outline
    if (end > glyf_len_ || end - start < 10) return false;
    const uint32_t g = glyf_ + start, glen = end - start;
    const Reader gr{data_.data() + g, glen};
    const int16_t contours = gr.i16(0);

    if (contours >= 0) {
        const uint32_t nc = uint32_t(contours);
        if (!gr.has(10, nc * 2 + 2)) return false;
        std::vector<uint16_t> ends(nc);
        uint32_t npts = 0;
        for (uint32_t i = 0; i < nc; i++) {
            ends[i] = gr.u16(10 + i * 2);
            if (i && ends[i] < ends[i - 1]) return false;
            npts = uint32_t(ends[i]) + 1;
        }
        uint32_t at = 10 + nc * 2;
        at += 2 + gr.u16(at);  // instructions
        std::vector<uint8_t> flags(npts);
        for (uint32_t i = 0; i < npts;) {
            if (!gr.has(at, 1)) return false;
            const uint8_t f = gr.u8(at++);
            flags[i++] = f;
            if (f & 8) {
                if (!gr.has(at, 1)) return false;
                for (uint32_t k = gr.u8(at++); k > 0 && i < npts; k--) flags[i++] = f;
            }
        }
        std::vector<int32_t> xs(npts), ys(npts);
        int32_t v = 0;
        for (uint32_t i = 0; i < npts; i++) {
            const uint8_t f = flags[i];
            if (f & 2) {
                if (!gr.has(at, 1)) return false;
                const int32_t d = gr.u8(at++);
                v += (f & 16) ? d : -d;
            } else if (!(f & 16)) {
                if (!gr.has(at, 2)) return false;
                v += gr.i16(at);
                at += 2;
            }
            xs[i] = v;
        }
        v = 0;
        for (uint32_t i = 0; i < npts; i++) {
            const uint8_t f = flags[i];
            if (f & 4) {
                if (!gr.has(at, 1)) return false;
                const int32_t d = gr.u8(at++);
                v += (f & 32) ? d : -d;
            } else if (!(f & 32)) {
                if (!gr.has(at, 2)) return false;
                v += gr.i16(at);
                at += 2;
            }
            ys[i] = v;
        }
        PathBuilder b{out};
        uint32_t s = 0;
        for (uint32_t c = 0; c < nc; c++) {
            const uint32_t e = ends[c];
            if (e < s) continue;
            const uint32_t n = e - s + 1;
            auto px = [&](uint32_t k) { return float(xs[s + k % n]); };
            auto py = [&](uint32_t k) { return float(ys[s + k % n]); };
            auto on = [&](uint32_t k) { return (flags[s + k % n] & 1) != 0; };
            // Start at the first on-curve point, or, when there is none, between the last point and the first.
            uint32_t first = 0;
            while (first < n && !on(first)) first++;
            float sx, sy;
            uint32_t begin, count;  // the points after the start, in order
            if (first < n) {
                sx = px(first), sy = py(first);
                begin = first + 1;
                count = n - 1;
            } else {
                sx = (px(n - 1) + px(0)) * 0.5f, sy = (py(n - 1) + py(0)) * 0.5f;
                begin = 0;
                count = n;
            }
            b.move(sx, sy);
            bool pending = false;
            float cx = 0, cy = 0;
            for (uint32_t i = 0; i < count; i++) {
                const uint32_t k = begin + i;
                const float x = px(k), y = py(k);
                if (on(k)) {
                    if (pending) b.quad(cx, cy, x, y);
                    else b.line(x, y);
                    pending = false;
                } else {
                    if (pending) b.quad(cx, cy, (cx + x) * 0.5f, (cy + y) * 0.5f);
                    cx = x, cy = y;
                    pending = true;
                }
            }
            if (pending) b.quad(cx, cy, sx, sy);
            else b.line(sx, sy);
            b.close();
            s = e + 1;
        }
        return true;
    }

    // Composite: components placed by offset and 2x2 matrix.
    uint32_t at = 10;
    for (;;) {
        if (!gr.has(at, 4)) return false;
        const uint16_t f = gr.u16(at), comp = gr.u16(at + 2);
        at += 4;
        float dx = 0, dy = 0;
        if (f & 1) {
            if (!gr.has(at, 4)) return false;
            dx = gr.i16(at), dy = gr.i16(at + 2);
            at += 4;
        } else {
            if (!gr.has(at, 2)) return false;
            dx = int8_t(gr.u8(at)), dy = int8_t(gr.u8(at + 1));
            at += 2;
        }
        if (!(f & 2)) dx = dy = 0;  // point matching: not read
        float a = 1, bb = 0, c = 0, d = 1;
        auto f2d14 = [&](uint32_t o) { return float(gr.i16(o)) / 16384.0f; };
        if (f & 8) {
            if (!gr.has(at, 2)) return false;
            a = d = f2d14(at);
            at += 2;
        } else if (f & 0x40) {
            if (!gr.has(at, 4)) return false;
            a = f2d14(at), d = f2d14(at + 2);
            at += 4;
        } else if (f & 0x80) {
            if (!gr.has(at, 8)) return false;
            a = f2d14(at), bb = f2d14(at + 2), c = f2d14(at + 4), d = f2d14(at + 6);
            at += 8;
        }
        if (f & 0x800) {  // SCALED_COMPONENT_OFFSET: the offset goes through the matrix too
            const float tx = a * dx + c * dy, ty = bb * dx + d * dy;
            dx = tx, dy = ty;
        }
        Path sub;
        if (!glyf_outline(comp, sub, depth + 1, budget) || out.size() + sub.size() > kMaxOutlineCommands) return false;
        for (PathCmd& cmd : sub) {
            for (int i = 0; i < 3; i++) {
                const float x = cmd.x[i], y = cmd.y[i];
                cmd.x[i] = a * x + c * y + dx;
                cmd.y[i] = bb * x + d * y + dy;
            }
            out.push_back(cmd);
        }
        if (!(f & 0x20)) break;
    }
    return true;
}

// --- CFF -----------------------------------------------------------------------------------------------------------

bool FontFace::cff_read_index(uint32_t at, Index& out, uint32_t& next) const {
    out = Index{};
    const Reader r{data_.data(), uint32_t(data_.size())};
    const uint32_t end = cff_ + cff_len_;
    if (at < cff_ || at > end || end - at < 2) return false;
    Index idx{};
    idx.count = r.u16(at);
    if (idx.count == 0) {
        next = at + 2;
        return true;
    }
    if (end - at < 3) return false;
    idx.off_size = r.u8(at + 2);
    if (idx.off_size < 1 || idx.off_size > 4) return false;
    idx.offsets = at + 3;
    const uint64_t offsets_end = uint64_t(idx.offsets) + uint64_t(idx.count + 1) * idx.off_size;
    if (offsets_end > end) return false;
    idx.data = uint32_t(offsets_end) - 1;  // offsets count from 1
    auto read_off = [&](uint32_t k) -> uint32_t {
        uint32_t v = 0;
        const uint32_t p = idx.offsets + k * idx.off_size;
        for (uint32_t b = 0; b < idx.off_size; b++) v = (v << 8) | r.u8(p + b);
        return v;
    };
    uint32_t prev = read_off(0);
    if (prev != 1) return false;  // CFF spec: the first offset in a non-empty INDEX is always 1
    const uint64_t max_off = uint64_t(end) - idx.data;
    if (uint64_t(prev) > max_off) return false;
    for (uint32_t i = 1; i <= idx.count; i++) {
        const uint32_t cur = read_off(i);
        if (cur < prev || uint64_t(cur) > max_off) return false;
        prev = cur;
    }
    out = idx;
    next = uint32_t(uint64_t(idx.data) + prev);
    return true;
}

bool FontFace::cff_index_entry(const Index& idx, uint32_t i, uint32_t& start, uint32_t& end) const {
    if (i >= idx.count || idx.off_size < 1 || idx.off_size > 4) return false;
    const Reader r{data_.data(), uint32_t(data_.size())};
    auto off = [&](uint32_t k) {
        uint32_t v = 0;
        const uint32_t p = idx.offsets + k * idx.off_size;
        for (uint32_t b = 0; b < idx.off_size; b++) v = (v << 8) | r.u8(p + b);
        return v;
    };
    const uint32_t o0 = off(i), o1 = off(i + 1);
    if (o0 < 1 || o0 > o1) return false;
    const uint64_t s = uint64_t(idx.data) + o0, e = uint64_t(idx.data) + o1;
    if (e > cff_ + cff_len_) return false;
    start = uint32_t(s);
    end = uint32_t(e);
    return true;
}

namespace detail {

bool cff_dict_u32_in_range(double v, uint32_t max_val, uint32_t& out) {
    if (!std::isfinite(v) || v < 0.0 || v > double(max_val) || std::floor(v) != v) return false;
    out = uint32_t(v);
    return true;
}

bool parse_cff_dict(const uint8_t* p, uint32_t n, std::vector<CffDictEntry>& out) {
    if (n > 0 && !p) return false;
    double stack[48];
    int sp = 0;
    for (uint32_t i = 0; i < n;) {
        const uint8_t b = p[i];
        if (b <= 21) {
            int op = b;
            i++;
            if (b == 12) {
                if (i >= n) return false;
                op = 1200 + p[i++];
            }
            CffDictEntry e{op, {0, 0, 0, 0}, std::min(sp, 4)};
            for (int k = 0; k < e.nargs; k++) e.args[k] = stack[k];
            out.push_back(e);
            sp = 0;
            continue;
        }
        double v;
        if (b == 28) {
            if (n - i < 3) return false;
            v = double(int16_t(uint16_t(p[i + 1]) << 8 | p[i + 2]));
            i += 3;
        } else if (b == 29) {
            if (n - i < 5) return false;
            v = double(int32_t(uint32_t(p[i + 1]) << 24 | uint32_t(p[i + 2]) << 16 | uint32_t(p[i + 3]) << 8 | p[i + 4]));
            i += 5;
        } else if (b == 30) {  // real: BCD nibbles terminated by 0xf (locale-independent)
            i++;
            bool done = false;
            bool neg = false;
            bool seen_any = false;
            bool seen_dot = false;
            bool has_mant_digit = false;
            bool in_exp = false;
            bool exp_neg = false;
            bool has_exp_digit = false;
            uint64_t mant = 0;
            int sig_digits = 0;
            int scale_exp = 0;
            int exp_val = 0;
            constexpr int kExpClamp = 10000;
            while (i < n && !done) {
                const uint8_t byte = p[i++];
                for (int half = 0; half < 2 && !done; half++) {
                    const int nib = half ? (byte & 0xf) : (byte >> 4);
                    if (nib == 0xf) {
                        done = true;
                    } else if (nib <= 9) {
                        seen_any = true;
                        if (in_exp) {
                            has_exp_digit = true;
                            if (exp_val < kExpClamp) exp_val = std::min(kExpClamp, exp_val * 10 + nib);
                        } else {
                            has_mant_digit = true;
                            if (mant == 0 && nib == 0) {
                                if (seen_dot && scale_exp > -kExpClamp) scale_exp--;
                            } else if (sig_digits < 18) {
                                mant = mant * 10 + uint64_t(nib);
                                sig_digits++;
                                if (seen_dot && scale_exp > -kExpClamp) scale_exp--;
                            } else if (!seen_dot && scale_exp < kExpClamp) {
                                scale_exp++;
                            }
                        }
                    } else if (nib == 0xa) {
                        if (in_exp || seen_dot) return false;
                        seen_dot = true;
                        seen_any = true;
                    } else if (nib == 0xb || nib == 0xc) {
                        if (in_exp || !has_mant_digit) return false;
                        in_exp = true;
                        exp_neg = (nib == 0xc);
                        seen_any = true;
                    } else if (nib == 0xe) {
                        if (seen_any) return false;
                        neg = true;
                        seen_any = true;
                    } else {  // 0xd: reserved nibble
                        return false;
                    }
                }
            }
            if (!done || !has_mant_digit || (in_exp && !has_exp_digit)) return false;
            static constexpr double kPow10[] = {
                1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
            };
            const int total_exp = scale_exp + (exp_neg ? -exp_val : exp_val);
            if (mant == 0) {
                v = 0.0;
            } else if (total_exp == 0) {
                v = double(mant);
            } else if (total_exp > 0 && total_exp <= 22) {
                v = double(mant) * kPow10[total_exp];
            } else if (total_exp < 0 && total_exp >= -22) {
                v = double(mant) / kPow10[-total_exp];
            } else if (total_exp > 308) {
                return false;
            } else if (total_exp < -350) {
                v = 0.0;
            } else if (total_exp < -300) {
                v = (double(mant) * std::pow(10.0, double(total_exp + 300))) / 1e300;
            } else {
                v = double(mant) * std::pow(10.0, double(total_exp));
            }
            if (neg) v = -v;
        } else if (b >= 32 && b <= 246) {
            v = double(int(b) - 139);
            i++;
        } else if (b >= 247 && b <= 250) {
            if (n - i < 2) return false;
            v = double((int(b) - 247) * 256 + int(p[i + 1]) + 108);
            i += 2;
        } else if (b >= 251 && b <= 254) {
            if (n - i < 2) return false;
            v = double(-(int(b) - 251) * 256 - int(p[i + 1]) - 108);
            i += 2;
        } else {
            return false;
        }
        if (!std::isfinite(v)) return false;
        if (sp < 48) stack[sp++] = v;
    }
    return true;
}

}  // namespace detail

bool FontFace::cff_read_private(uint32_t dict_start, uint32_t dict_end, PrivateDict& out) const {
    const uint32_t cff_end = cff_ + cff_len_;
    if (dict_start < cff_ || dict_end < dict_start || dict_end > cff_end) return false;
    std::vector<detail::CffDictEntry> d;
    if (!detail::parse_cff_dict(data_.data() + dict_start, dict_end - dict_start, d)) return false;
    for (const detail::CffDictEntry& e : d) {
        if (e.op == 21 && e.nargs >= 1) {
            if (!std::isfinite(e.args[0]) || std::fabs(e.args[0]) > 1e7) return false;
        } else if (e.op == 19) {
            const uint32_t max_rel = cff_end - dict_start;
            uint32_t subr_off = 0;
            if (e.nargs < 1 || !detail::cff_dict_u32_in_range(e.args[0], max_rel, subr_off) || subr_off == 0)
                return false;
            uint32_t next = 0;
            if (!cff_read_index(dict_start + subr_off, out.subrs, next)) return false;
        }
    }
    return true;
}

bool FontFace::init_cff() {
    const Reader r{data_.data(), uint32_t(data_.size())};
    if (cff_len_ < 4 || r.u8(cff_) != 1) return false;  // CFF2 isn't read
    const uint8_t hdr_size = r.u8(cff_ + 2);
    if (hdr_size < 4 || hdr_size > cff_len_) return false;
    uint32_t at = cff_ + hdr_size;
    Index names, top, strings;
    if (!cff_read_index(at, names, at) || !cff_read_index(at, top, at) || !cff_read_index(at, strings, at) ||
        !cff_read_index(at, cff_gsubrs_, at))
        return false;
    uint32_t ts, te;
    if (!cff_index_entry(top, 0, ts, te)) return false;
    std::vector<detail::CffDictEntry> d;
    if (!detail::parse_cff_dict(data_.data() + ts, te - ts, d)) return false;
    uint32_t charstrings = 0, fdarray = 0, fdselect = 0, priv_size = 0, priv_off = 0;
    bool has_fdarray = false, has_fdselect = false;
    for (const detail::CffDictEntry& e : d) {
        if (e.op == 17) {
            if (e.nargs < 1 || !detail::cff_dict_u32_in_range(e.args[0], cff_len_, charstrings)) return false;
        } else if (e.op == 18) {
            if (e.nargs < 2 || !detail::cff_dict_u32_in_range(e.args[0], cff_len_, priv_size) ||
                !detail::cff_dict_u32_in_range(e.args[1], cff_len_, priv_off))
                return false;
        } else if (e.op == 1236) {
            if (e.nargs < 1 || !detail::cff_dict_u32_in_range(e.args[0], cff_len_, fdarray)) return false;
            has_fdarray = true;
        } else if (e.op == 1237) {
            if (e.nargs < 1 || !detail::cff_dict_u32_in_range(e.args[0], cff_len_, fdselect)) return false;
            has_fdselect = true;
        }
    }
    if (!charstrings || !cff_read_index(cff_ + charstrings, cff_charstrings_, at)) return false;
    if (cff_charstrings_.count < num_glyphs_) num_glyphs_ = cff_charstrings_.count;
    auto add_private = [&](uint32_t size, uint32_t off) -> bool {
        PrivateDict p;
        if (size > 0) {
            if (off == 0 || uint64_t(off) + size > cff_len_) return false;
            const uint32_t s = cff_ + off;
            if (!cff_read_private(s, s + size, p)) return false;
        }
        cff_privates_.push_back(p);
        return true;
    };
    if (has_fdarray != has_fdselect) return false;
    if (has_fdarray) {  // CID-keyed: a Private DICT per font DICT
        if (!fdarray || !fdselect || fdselect >= cff_len_) return false;
        Index fds;
        if (!cff_read_index(cff_ + fdarray, fds, at)) return false;
        for (uint32_t i = 0; i < fds.count; i++) {
            uint32_t s, e;
            if (!cff_index_entry(fds, i, s, e)) return false;
            std::vector<detail::CffDictEntry> fd;
            if (!detail::parse_cff_dict(data_.data() + s, e - s, fd)) return false;
            uint32_t ps = 0, po = 0;
            for (const detail::CffDictEntry& x : fd) {
                if (x.op == 18) {
                    if (x.nargs < 2 || !detail::cff_dict_u32_in_range(x.args[0], cff_len_, ps) ||
                        !detail::cff_dict_u32_in_range(x.args[1], cff_len_, po))
                        return false;
                }
            }
            if (!add_private(ps, po)) return false;
        }
        const uint32_t fds_off = cff_ + fdselect;
        const uint32_t fds_avail = cff_len_ - fdselect;
        const uint8_t fds_fmt = r.u8(fds_off);
        if (fds_fmt == 0) {
            if (uint64_t(fds_avail) < 1 + uint64_t(num_glyphs_)) return false;
        } else if (fds_fmt == 3) {
            if (fds_avail < 5) return false;
            const uint32_t n_ranges = r.u16(fds_off + 1);
            if (num_glyphs_ > 0 && n_ranges == 0) return false;
            if (uint64_t(fds_avail) < 5 + uint64_t(n_ranges) * 3) return false;
            if (n_ranges > 0) {
                uint32_t prev = r.u16(fds_off + 3);
                if (prev != 0) return false;
                for (uint32_t i = 1; i < n_ranges; i++) {
                    const uint32_t cur = r.u16(fds_off + 3 + i * 3);
                    if (cur <= prev) return false;
                    prev = cur;
                }
                const uint32_t sentinel = r.u16(fds_off + 3 + n_ranges * 3);
                if (sentinel <= prev) return false;
            }
        } else {
            return false;
        }
        cff_fdselect_ = fds_off;
    } else {
        if (!add_private(priv_size, priv_off)) return false;
    }
    return !cff_privates_.empty();
}

uint32_t FontFace::cff_fd_of(uint32_t glyph) const {
    if (!cff_fdselect_) return 0;
    const Reader r{data_.data(), cff_ + cff_len_};
    const uint8_t format = r.u8(cff_fdselect_);
    uint32_t fd = 0;
    if (format == 0) {
        fd = r.u8(cff_fdselect_ + 1 + glyph);
    } else if (format == 3) {
        const uint32_t n = r.u16(cff_fdselect_ + 1);
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t rec = cff_fdselect_ + 3 + i * 3;
            if (glyph >= r.u16(rec) && glyph < r.u16(rec + 3)) {
                fd = r.u8(rec + 2);
                break;
            }
        }
    }
    return fd < cff_privates_.size() ? fd : 0;
}

namespace {
uint32_t subr_bias(uint32_t count) { return count < 1240 ? 107 : count < 33900 ? 1131 : 32768; }
}  // namespace

bool FontFace::cff_outline(uint32_t glyph, Path& out) const {
    uint32_t cs, ce;
    if (!cff_index_entry(cff_charstrings_, glyph, cs, ce)) return false;
    const PrivateDict& priv = cff_privates_[cff_fd_of(glyph)];
    PathBuilder b{out};
    float stack[48];
    int sp = 0;
    int nstems = 0;
    bool have_width = false;
    float x = 0, y = 0;
    struct Frame {
        uint32_t pos, end;
    };
    Frame calls[11];
    int depth = 0;
    calls[0] = {cs, ce};
    const uint8_t* p = data_.data();

    auto width_check = [&](bool odd_extra) {  // the first stack-clearing operator may carry the advance width
        if (!have_width && odd_extra && sp > 0) {
            for (int i = 1; i < sp; i++) stack[i - 1] = stack[i];
            sp--;
        }
        have_width = true;
    };
    auto rline = [&](float dx, float dy) {
        x += dx, y += dy;
        b.line(x, y);
    };
    auto rcurve = [&](float dx1, float dy1, float dx2, float dy2, float dx3, float dy3) {
        const float x1 = x + dx1, y1 = y + dy1, x2 = x1 + dx2, y2 = y1 + dy2;
        x = x2 + dx3, y = y2 + dy3;
        b.cubic(x1, y1, x2, y2, x, y);
    };
    auto stems = [&]() {
        width_check(sp % 2 == 1);
        nstems += sp / 2;
        sp = 0;
    };

    for (int guard = 0; guard < 1000000; guard++) {
        Frame& f = calls[depth];
        if (f.pos >= f.end) {
            if (depth == 0) break;  // ran off the end without endchar
            depth--;
            continue;
        }
        const uint8_t v = p[f.pos];
        if (v >= 32 || v == 28) {  // an operand
            float num;
            if (v == 28) {
                if (f.pos + 3 > f.end) return false;
                num = float(int16_t(p[f.pos + 1] << 8 | p[f.pos + 2]));
                f.pos += 3;
            } else if (v <= 246) {
                num = float(int(v) - 139);
                f.pos += 1;
            } else if (v <= 250) {
                if (f.pos + 2 > f.end) return false;
                num = float((int(v) - 247) * 256 + p[f.pos + 1] + 108);
                f.pos += 2;
            } else if (v <= 254) {
                if (f.pos + 2 > f.end) return false;
                num = float(-(int(v) - 251) * 256 - p[f.pos + 1] - 108);
                f.pos += 2;
            } else {
                if (f.pos + 5 > f.end) return false;
                const int32_t fixed = int32_t(uint32_t(p[f.pos + 1]) << 24 | uint32_t(p[f.pos + 2]) << 16 |
                                              uint32_t(p[f.pos + 3]) << 8 | p[f.pos + 4]);
                num = float(fixed / 65536.0);
                f.pos += 5;
            }
            if (sp >= 48) return false;
            stack[sp++] = num;
            continue;
        }
        f.pos++;
        for (int i = 0; i < sp; i++)  // arithmetic can make inf/NaN or huge values: never let them reach a cast
            if (!std::isfinite(stack[i]) || std::fabs(stack[i]) > 1e7f) return false;
        if (out.size() > kMaxOutlineCommands) return false;
        switch (v) {
            case 1:   // hstem
            case 3:   // vstem
            case 18:  // hstemhm
            case 23:  // vstemhm
                stems();
                break;
            case 19:  // hintmask
            case 20:  // cntrmask
                if (sp > 0) stems();
                width_check(false);
                f.pos += uint32_t(nstems + 7) / 8;
                break;
            case 21:  // rmoveto
                width_check(sp > 2);
                if (sp < 2) return false;
                x += stack[0], y += stack[1];
                b.move(x, y);
                sp = 0;
                break;
            case 22:  // hmoveto
                width_check(sp > 1);
                if (sp < 1) return false;
                x += stack[0];
                b.move(x, y);
                sp = 0;
                break;
            case 4:  // vmoveto
                width_check(sp > 1);
                if (sp < 1) return false;
                y += stack[0];
                b.move(x, y);
                sp = 0;
                break;
            case 5:  // rlineto
                for (int i = 0; i + 1 < sp; i += 2) rline(stack[i], stack[i + 1]);
                sp = 0;
                break;
            case 6:  // hlineto
            case 7:  // vlineto
                for (int i = 0; i < sp; i++) {
                    const bool horizontal = ((i & 1) == 0) == (v == 6);
                    if (horizontal) rline(stack[i], 0);
                    else rline(0, stack[i]);
                }
                sp = 0;
                break;
            case 8:  // rrcurveto
                for (int i = 0; i + 5 < sp; i += 6)
                    rcurve(stack[i], stack[i + 1], stack[i + 2], stack[i + 3], stack[i + 4], stack[i + 5]);
                sp = 0;
                break;
            case 24: {  // rcurveline
                int i = 0;
                for (; i + 5 < sp - 2; i += 6)
                    rcurve(stack[i], stack[i + 1], stack[i + 2], stack[i + 3], stack[i + 4], stack[i + 5]);
                if (i + 1 < sp) rline(stack[i], stack[i + 1]);
                sp = 0;
                break;
            }
            case 25: {  // rlinecurve
                int i = 0;
                for (; i + 1 < sp - 6; i += 2) rline(stack[i], stack[i + 1]);
                if (i + 5 < sp) rcurve(stack[i], stack[i + 1], stack[i + 2], stack[i + 3], stack[i + 4], stack[i + 5]);
                sp = 0;
                break;
            }
            case 26: {  // vvcurveto
                int i = 0;
                float dx1 = 0;
                if (sp % 2) dx1 = stack[i++];
                for (; i + 3 < sp; i += 4) {
                    rcurve(dx1, stack[i], stack[i + 1], stack[i + 2], 0, stack[i + 3]);
                    dx1 = 0;
                }
                sp = 0;
                break;
            }
            case 27: {  // hhcurveto
                int i = 0;
                float dy1 = 0;
                if (sp % 2) dy1 = stack[i++];
                for (; i + 3 < sp; i += 4) {
                    rcurve(stack[i], dy1, stack[i + 1], stack[i + 2], stack[i + 3], 0);
                    dy1 = 0;
                }
                sp = 0;
                break;
            }
            case 30:  // vhcurveto
            case 31: {  // hvcurveto
                bool horizontal = v == 31;
                for (int i = 0; i + 3 < sp; i += 4) {
                    const float last = (sp - i == 5) ? stack[i + 4] : 0;
                    if (horizontal) rcurve(stack[i], 0, stack[i + 1], stack[i + 2], last, stack[i + 3]);
                    else rcurve(0, stack[i], stack[i + 1], stack[i + 2], stack[i + 3], last);
                    horizontal = !horizontal;
                }
                sp = 0;
                break;
            }
            case 10:    // callsubr
            case 29: {  // callgsubr
                if (sp < 1 || depth >= 10) return false;
                const Index& idx = v == 10 ? priv.subrs : cff_gsubrs_;
                const int64_t n = int64_t(stack[--sp]) + subr_bias(idx.count);
                uint32_t s, e;
                if (n < 0 || !cff_index_entry(idx, uint32_t(n), s, e)) return false;
                calls[++depth] = {s, e};
                break;
            }
            case 11:  // return
                if (depth == 0) return false;
                depth--;
                break;
            case 14:  // endchar (an accented "seac" form isn't drawn)
                width_check(sp == 1 || sp == 5);
                b.close();
                return true;
            case 12: {
                if (f.pos >= f.end) return false;
                const uint8_t e = p[f.pos++];
                float* s = stack;
                switch (e) {
                    case 35:  // flex
                        if (sp < 12) return false;
                        rcurve(s[0], s[1], s[2], s[3], s[4], s[5]);
                        rcurve(s[6], s[7], s[8], s[9], s[10], s[11]);
                        break;
                    case 34: {  // hflex
                        if (sp < 7) return false;
                        const float y0 = y;
                        rcurve(s[0], 0, s[1], s[2], s[3], 0);
                        rcurve(s[4], 0, s[5], y0 - y, s[6], 0);
                        break;
                    }
                    case 36: {  // hflex1
                        if (sp < 9) return false;
                        const float y0 = y;
                        rcurve(s[0], s[1], s[2], s[3], s[4], 0);
                        rcurve(s[5], 0, s[6], s[7], s[8], y0 - (y + s[7]));  // ends at the starting height
                        break;
                    }
                    case 37: {  // flex1
                        if (sp < 11) return false;
                        float dx = 0, dy = 0;
                        for (int i = 0; i < 10; i += 2) dx += s[i], dy += s[i + 1];
                        rcurve(s[0], s[1], s[2], s[3], s[4], s[5]);
                        if (std::fabs(dx) > std::fabs(dy)) rcurve(s[6], s[7], s[8], s[9], s[10], -dy);
                        else rcurve(s[6], s[7], s[8], s[9], -dx, s[10]);
                        break;
                    }
                    case 9:  // abs
                        if (sp >= 1) s[sp - 1] = std::fabs(s[sp - 1]);
                        continue;
                    case 10:  // add
                        if (sp >= 2) s[sp - 2] += s[sp - 1], sp--;
                        continue;
                    case 11:  // sub
                        if (sp >= 2) s[sp - 2] -= s[sp - 1], sp--;
                        continue;
                    case 12:  // div
                        if (sp >= 2) s[sp - 2] = s[sp - 1] != 0 ? s[sp - 2] / s[sp - 1] : 0, sp--;
                        continue;
                    case 14:  // neg
                        if (sp >= 1) s[sp - 1] = -s[sp - 1];
                        continue;
                    case 18:  // drop
                        if (sp >= 1) sp--;
                        continue;
                    case 24:  // mul
                        if (sp >= 2) s[sp - 2] *= s[sp - 1], sp--;
                        continue;
                    case 26:  // sqrt
                        if (sp >= 1) s[sp - 1] = std::sqrt(std::fabs(s[sp - 1]));
                        continue;
                    case 27:  // dup
                        if (sp >= 1 && sp < 48) s[sp] = s[sp - 1], sp++;
                        continue;
                    case 28:  // exch
                        if (sp >= 2) std::swap(s[sp - 1], s[sp - 2]);
                        continue;
                    default:
                        return false;  // the rest of Type 2's arithmetic: not seen in fonts we've met
                }
                sp = 0;
                break;
            }
            default:
                return false;
        }
    }
    b.close();
    return true;
}

}  // namespace radical::text
