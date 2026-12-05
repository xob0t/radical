// Crunch v2 decoder against untrusted input. CMake builds runtime/render/crunch.cpp into this test with
// -fsanitize=undefined -fsanitize-trap=undefined (MinGW ships no libasan/libubsan, so UB traps instead of
// reporting) and _GLIBCXX_ASSERTIONS (bounds-checked std::vector/std::array), so an out-of-range access or
// bad shift aborts the test.
//
// The repo holds no game data, so the test carries a small Crunch encoder: flat Huffman models (every symbol the
// same length), byte-aligned segments, the layout crunch.cpp reads. It checks those blobs decode exactly, then
// feeds the decoder truncations, over-subscribed Huffman tables, huge or inconsistent headers and random
// mutations, and requires that it never crashes and never returns more than its ceiling.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "render/crunch.h"

namespace crunch = radical::render::crunch;
using radical::gfx::Format;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return uint32_t(s >> 11);
    }
    uint32_t below(uint32_t n) { return n ? next() % n : 0; }
};

struct BitWriter {
    std::vector<uint8_t> bytes;
    uint32_t acc = 0;
    int n = 0;
    void put(uint32_t v, int bits) {  // MSB first, as BitReader reads
        for (int i = bits - 1; i >= 0; i--) {
            acc = (acc << 1) | ((v >> i) & 1u);
            if (++n == 8) {
                bytes.push_back(uint8_t(acc));
                acc = 0;
                n = 0;
            }
        }
    }
    std::vector<uint8_t> finish() {
        if (n) put(0, 8 - n);
        return bytes;
    }
};

constexpr uint8_t kOrder[21] = {17, 18, 19, 20, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15, 16};

int flat_len(uint32_t total) {
    int l = 1;
    while ((1u << l) < total) l++;
    return l;
}

enum class BadModel { None, OversubscribedCodeLengths, OversubscribedSymbols };

// A model whose `total` symbols all have the same length L: the code-length table has one symbol (L) with a
// 1-bit code, so each symbol length is a single 0 bit, and symbol s is then coded as s in L bits.
void put_model(BitWriter& w, uint32_t total, BadModel bad = BadModel::None) {
    int l = bad == BadModel::OversubscribedSymbols ? 1 : flat_len(total);
    w.put(total, 14);
    w.put(21, 5);
    for (int i = 0; i < 21; i++) {
        uint32_t len = kOrder[i] == l ? 1 : 0;
        // Three code-length symbols of length 1: Kraft's sum is 3/2.
        if (bad == BadModel::OversubscribedCodeLengths && (kOrder[i] == 0 || kOrder[i] == 8 || kOrder[i] == 7))
            len = 1;
        w.put(len, 3);
    }
    for (uint32_t i = 0; i < total; i++) w.put(0, 1);
}

void put_sym(BitWriter& w, uint32_t total, uint32_t s) { w.put(s, flat_len(total)); }

struct Texture {
    int width = 0, height = 0, levels = 1;
    uint8_t format = 0;  // 0 DXT1, 2 DXT5, 9 DXT5A
    std::vector<uint32_t> color_ep;                // c0 | c1 << 16 (RGB565)
    std::vector<std::array<uint8_t, 16>> color_sel;  // linear selectors 0..3
    std::vector<uint16_t> alpha_ep;                // a0 | a1 << 8
    std::vector<std::array<uint8_t, 16>> alpha_sel;  // linear selectors 0..7
    // Per level, per block: palette indices.
    struct Block {
        uint32_t ce = 0, cs = 0, ae = 0, as = 0;
    };
    std::vector<std::vector<Block>> blocks;
    bool has_color() const { return format != 9; }
    bool has_alpha() const { return format != 0; }
};

int mip_blocks(int dim, int m) {
    int d = dim >> m;
    if (d < 1) d = 1;
    return (d + 3) / 4;
}

Texture make_texture(Rng& rng, int width, int height, int levels, uint8_t format) {
    Texture t;
    t.width = width;
    t.height = height;
    t.levels = levels;
    t.format = format;
    if (t.has_color()) {
        t.color_ep.resize(1 + rng.below(6));
        for (auto& e : t.color_ep) e = rng.next();
        t.color_sel.resize(1 + rng.below(8));
        for (auto& s : t.color_sel)
            for (auto& v : s) v = uint8_t(rng.below(4));
    }
    if (t.has_alpha()) {
        t.alpha_ep.resize(1 + rng.below(6));
        for (auto& e : t.alpha_ep) e = uint16_t(rng.next());
        t.alpha_sel.resize(1 + rng.below(8));
        for (auto& s : t.alpha_sel)
            for (auto& v : s) v = uint8_t(rng.below(8));
    }
    for (int m = 0; m < levels; m++) {
        const int bw = mip_blocks(width, m), bh = mip_blocks(height, m);
        std::vector<Texture::Block> lv(size_t(bw * bh));
        for (int i = 0; i < bw * bh; i++) {
            Texture::Block& b = lv[size_t(i)];
            const int y = i / bw;
            // Repeat neighbours often so the "same as the previous block / above" reference codes get used; the
            // previous block in scan order is the last of the row above in column 0.
            const uint32_t pick = rng.below(4);
            if (pick == 0 && i > 0) {
                b = lv[size_t(i - 1)];
            } else if (pick == 1 && y > 0) {
                b = lv[size_t(i - bw)];
            } else {
                if (t.has_color()) {
                    b.ce = rng.below(uint32_t(t.color_ep.size()));
                    b.cs = rng.below(uint32_t(t.color_sel.size()));
                }
                if (t.has_alpha()) {
                    b.ae = rng.below(uint32_t(t.alpha_ep.size()));
                    b.as = rng.below(uint32_t(t.alpha_sel.size()));
                }
            }
        }
        t.blocks.push_back(std::move(lv));
    }
    return t;
}

void put_be(std::vector<uint8_t>& v, size_t at, uint32_t x, int bytes) {
    for (int i = 0; i < bytes; i++) v[at + size_t(i)] = uint8_t(x >> (8 * (bytes - 1 - i)));
}

struct EncodeOptions {
    BadModel ref_model = BadModel::None;
};

std::vector<uint8_t> encode(const Texture& t, EncodeOptions opt = {}) {
    std::vector<std::vector<uint8_t>> seg(4);  // ce, cs, ae, as palettes
    if (t.has_color()) {
        BitWriter w;
        put_model(w, 32);
        put_model(w, 64);
        uint32_t prev[6] = {};
        for (uint32_t e : t.color_ep) {
            const uint32_t c0 = e & 0xFFFF, c1 = e >> 16;
            const uint32_t cur[6] = {c0 >> 11, (c0 >> 5) & 63, c0 & 31, c1 >> 11, (c1 >> 5) & 63, c1 & 31};
            for (int k = 0; k < 6; k++) {
                const bool green = k == 1 || k == 4;
                const uint32_t mask = green ? 63 : 31;
                put_sym(w, green ? 64 : 32, (cur[k] - prev[k]) & mask);
                prev[k] = cur[k];
            }
        }
        seg[0] = w.finish();
        BitWriter s;
        put_model(s, 16);
        uint8_t cur[16] = {};
        for (const auto& sel : t.color_sel) {
            for (int j = 0; j < 16; j += 2) {
                const uint32_t d0 = cur[j] ^ sel[size_t(j)], d1 = cur[j + 1] ^ sel[size_t(j + 1)];
                put_sym(s, 16, d0 | (d1 << 2));
                cur[j] = sel[size_t(j)];
                cur[j + 1] = sel[size_t(j + 1)];
            }
        }
        seg[1] = s.finish();
    }
    if (t.has_alpha()) {
        BitWriter w;
        put_model(w, 256);
        uint32_t pa = 0, pb = 0;
        for (uint16_t e : t.alpha_ep) {
            const uint32_t a = e & 0xFF, b = e >> 8;
            put_sym(w, 256, (a - pa) & 255);
            put_sym(w, 256, (b - pb) & 255);
            pa = a;
            pb = b;
        }
        seg[2] = w.finish();
        BitWriter s;
        put_model(s, 64);
        uint8_t cur[16] = {};
        for (const auto& sel : t.alpha_sel) {
            for (int j = 0; j < 16; j += 2) {
                const uint32_t d0 = cur[j] ^ sel[size_t(j)], d1 = cur[j + 1] ^ sel[size_t(j + 1)];
                put_sym(s, 64, d0 | (d1 << 3));
                cur[j] = sel[size_t(j)];
                cur[j + 1] = sel[size_t(j + 1)];
            }
        }
        seg[3] = s.finish();
    }
    const uint32_t ce_n = uint32_t(t.color_ep.size()), cs_n = uint32_t(t.color_sel.size());
    const uint32_t ae_n = uint32_t(t.alpha_ep.size()), as_n = uint32_t(t.alpha_sel.size());
    BitWriter tw;
    put_model(tw, 256, opt.ref_model);
    if (t.has_color()) {
        put_model(tw, ce_n);
        put_model(tw, cs_n);
    }
    if (t.has_alpha()) {
        put_model(tw, ae_n);
        put_model(tw, as_n);
    }
    std::vector<uint8_t> tables = tw.finish();

    std::vector<std::vector<uint8_t>> levels;
    for (int m = 0; m < t.levels; m++) {
        const int bw = mip_blocks(t.width, m), bh = mip_blocks(t.height, m);
        const auto& lv = t.blocks[size_t(m)];
        auto at = [&](int x, int y) -> const Texture::Block& { return lv[size_t(y * bw + x)]; };
        auto same = [&](const Texture::Block& a, const Texture::Block& b) { return a.ce == b.ce && a.ae == b.ae; };
        // Reference code per block, as Unity's unpacker reads them: 1 = same endpoints as the previous block in scan
        // order (in column 0, the last block of the row above), 2 = the block above, 0 = coded delta. The decoder's
        // running index is then always the block's own index.
        auto ref = [&](int x, int y) -> uint32_t {
            if (x >= bw || y >= bh) return 0;
            if (x > 0 && same(at(x, y), at(x - 1, y))) return 1;
            if (x == 0 && y > 0 && same(at(x, y), at(bw - 1, y - 1))) return 1;
            if (y > 0 && same(at(x, y), at(x, y - 1))) return 2;
            return 0;
        };
        BitWriter w;
        uint32_t ce_cur = 0, ae_cur = 0;
        for (int y = 0; y < bh; y++) {
            for (int x = 0; x < bw; x++) {
                if ((x & 1) == 0 && (y & 1) == 0) {
                    const uint32_t g = ref(x, y) | (ref(x, y + 1) << 2) | (ref(x + 1, y) << 4) | (ref(x + 1, y + 1) << 6);
                    put_sym(w, 256, g);
                }
                const Texture::Block& b = at(x, y);
                if (ref(x, y) == 0) {
                    if (t.has_color()) put_sym(w, ce_n, (b.ce + ce_n - ce_cur) % ce_n);
                    if (t.has_alpha()) put_sym(w, ae_n, (b.ae + ae_n - ae_cur) % ae_n);
                }
                ce_cur = b.ce;
                ae_cur = b.ae;
                if (t.has_color()) put_sym(w, cs_n, b.cs);
                if (t.has_alpha()) put_sym(w, as_n, b.as);
            }
        }
        levels.push_back(w.finish());
    }

    const size_t header_size = 70 + 4 * size_t(t.levels);
    std::vector<uint8_t> blob(header_size, 0);
    put_be(blob, 0, 0x4878, 2);
    put_be(blob, 2, uint32_t(header_size), 2);
    put_be(blob, 12, uint32_t(t.width), 2);
    put_be(blob, 14, uint32_t(t.height), 2);
    blob[16] = uint8_t(t.levels);
    blob[17] = 1;
    blob[18] = t.format;
    const uint32_t nums[4] = {ce_n, cs_n, ae_n, as_n};
    for (int i = 0; i < 4; i++) {
        if (seg[size_t(i)].empty()) continue;
        put_be(blob, 33 + size_t(i) * 8, uint32_t(blob.size()), 3);
        put_be(blob, 36 + size_t(i) * 8, uint32_t(seg[size_t(i)].size()), 3);
        put_be(blob, 39 + size_t(i) * 8, nums[i], 2);
        blob.insert(blob.end(), seg[size_t(i)].begin(), seg[size_t(i)].end());
    }
    put_be(blob, 65, uint32_t(tables.size()), 2);
    put_be(blob, 67, uint32_t(blob.size()), 3);
    blob.insert(blob.end(), tables.begin(), tables.end());
    for (int m = 0; m < t.levels; m++) {
        put_be(blob, 70 + size_t(m) * 4, uint32_t(blob.size()), 4);
        blob.insert(blob.end(), levels[size_t(m)].begin(), levels[size_t(m)].end());
    }
    put_be(blob, 6, uint32_t(blob.size()), 4);
    return blob;
}

std::vector<uint8_t> expected_blocks(const Texture& t, int mips) {
    static constexpr uint32_t kDxt1FromLin[4] = {0, 2, 3, 1};
    static constexpr uint64_t kDxt5FromLin[8] = {0, 2, 3, 4, 5, 6, 7, 1};
    std::vector<uint8_t> out;
    for (int m = 0; m < mips; m++) {
        for (const Texture::Block& b : t.blocks[size_t(m)]) {
            if (t.has_alpha()) {
                const uint16_t ep = t.alpha_ep[b.ae];
                uint64_t sel = 0;
                for (int j = 0; j < 16; j++) sel |= kDxt5FromLin[t.alpha_sel[b.as][size_t(j)]] << (j * 3);
                out.push_back(uint8_t(ep));
                out.push_back(uint8_t(ep >> 8));
                for (int k = 0; k < 6; k++) out.push_back(uint8_t(sel >> (k * 8)));
            }
            if (t.has_color()) {
                const uint32_t ep = t.color_ep[b.ce];
                uint32_t sel = 0;
                for (int j = 0; j < 16; j++) sel |= kDxt1FromLin[t.color_sel[b.cs][size_t(j)]] << (j * 2);
                for (int k = 0; k < 4; k++) out.push_back(uint8_t(ep >> (k * 8)));
                for (int k = 0; k < 4; k++) out.push_back(uint8_t(sel >> (k * 8)));
            }
        }
    }
    return out;
}

constexpr size_t kCeiling = 384u << 20;

// Decodes and checks the invariants that hold for any input: no crash (the sanitizers trap), output within the
// ceiling, and on failure no output.
bool decode_any(const std::vector<uint8_t>& blob, size_t size, int w, int h, int mips, std::vector<uint8_t>& out) {
    Format fmt = Format::RGBA8;
    const bool ok = crunch::decode(blob.empty() ? nullptr : blob.data(), size, w, h, mips, fmt, out);
    if (out.size() > kCeiling) {
        std::fprintf(stderr, "FAIL: decoded %zu bytes (over the ceiling)\n", out.size());
        g_failures++;
    }
    return ok;
}

void check_valid(const char* name, const Texture& t, Format want_fmt) {
    const std::vector<uint8_t> blob = encode(t);
    std::vector<uint8_t> out;
    Format fmt = Format::RGBA8;
    char what[160];
    std::snprintf(what, sizeof(what), "%s decodes", name);
    expect(crunch::decode(blob.data(), blob.size(), t.width, t.height, t.levels, fmt, out), what);
    std::snprintf(what, sizeof(what), "%s format", name);
    expect(fmt == want_fmt, what);
    std::snprintf(what, sizeof(what), "%s matches the encoded blocks", name);
    expect(out == expected_blocks(t, t.levels), what);
    if (t.levels > 1) {
        std::snprintf(what, sizeof(what), "%s first mip only", name);
        expect(crunch::decode(blob.data(), blob.size(), 0, 0, 1, fmt, out) && out == expected_blocks(t, 1), what);
    }
    std::snprintf(what, sizeof(what), "%s rejects a texture of another size", name);
    expect(!crunch::decode(blob.data(), blob.size(), t.width + 1, t.height, t.levels, fmt, out) && out.empty(),
           what);
}

void fuzz(const char* name, const std::vector<uint8_t>& blob, int w, int h, int mips, Rng& rng, int rounds) {
    std::vector<uint8_t> out;
    char what[160];
    // Every truncation: the header's data size no longer fits.
    for (size_t n = 0; n < blob.size(); n++) {
        std::snprintf(what, sizeof(what), "%s truncated to %zu bytes is rejected", name, n);
        expect(!decode_any(blob, n, w, h, mips, out), what);
    }
    // Every truncation with the header's data size patched to agree, so the decoder reaches the cut stream.
    for (size_t n = 74; n < blob.size(); n++) {
        std::vector<uint8_t> cut(blob.begin(), blob.begin() + long(n));
        put_be(cut, 6, uint32_t(n), 4);
        decode_any(cut, cut.size(), w, h, mips, out);
    }
    // Random mutations: byte overwrites and bit flips, anywhere or in the header.
    for (int r = 0; r < rounds; r++) {
        std::vector<uint8_t> m = blob;
        const uint32_t edits = 1 + rng.below(8);
        for (uint32_t e = 0; e < edits; e++) {
            const size_t at = rng.below(4) == 0 ? rng.below(uint32_t(std::min<size_t>(m.size(), 90)))
                                                : rng.below(uint32_t(m.size()));
            if (rng.below(2)) m[at] = uint8_t(rng.next());
            else m[at] ^= uint8_t(1u << rng.below(8));
        }
        if (rng.below(8) == 0) m.resize(rng.below(uint32_t(m.size())) + 1);
        decode_any(m, m.size(), rng.below(2) ? w : 0, rng.below(2) ? h : 0, 1 + int(rng.below(16)), out);
    }
}

std::vector<uint8_t> header_only(uint16_t w, uint16_t h, uint8_t levels, uint8_t faces, uint8_t format,
                                 size_t body) {
    const size_t header_size = 70 + 4 * size_t(levels ? levels : 1);
    std::vector<uint8_t> blob(header_size + body, 0x5A);
    std::memset(blob.data(), 0, header_size);
    put_be(blob, 0, 0x4878, 2);
    put_be(blob, 2, uint32_t(header_size), 2);
    put_be(blob, 6, uint32_t(blob.size()), 4);
    put_be(blob, 12, w, 2);
    put_be(blob, 14, h, 2);
    blob[16] = levels;
    blob[17] = faces;
    blob[18] = format;
    for (int i = 0; i < 4; i++) {  // every palette covers the body
        put_be(blob, 33 + size_t(i) * 8, uint32_t(header_size), 3);
        put_be(blob, 36 + size_t(i) * 8, uint32_t(body), 3);
        put_be(blob, 39 + size_t(i) * 8, 1, 2);
    }
    put_be(blob, 65, uint32_t(body), 2);
    put_be(blob, 67, uint32_t(header_size), 3);
    for (int m = 0; m < levels; m++) put_be(blob, 70 + size_t(m) * 4, uint32_t(header_size), 4);
    return blob;
}

}  // namespace

int main() {
    Rng rng(0xC0FFEE1234ull);

    const Texture dxt1 = make_texture(rng, 13, 9, 4, 0);  // 13x9 -> 6x4 -> 3x2 -> 1x1
    const Texture dxt5 = make_texture(rng, 16, 8, 2, 2);
    const Texture bc4 = make_texture(rng, 20, 4, 1, 9);
    const Texture tiny = make_texture(rng, 1, 1, 1, 0);
    check_valid("DXT1 13x9 4 mips", dxt1, Format::BC1);
    check_valid("DXT5 16x8 2 mips", dxt5, Format::BC3);
    check_valid("DXT5A 20x4", bc4, Format::BC4);
    check_valid("DXT1 1x1", tiny, Format::BC1);

    // Column 0 references the previous block in scan order (the row above's last), not the block above it: 3x2
    // blocks A B C / C A D. Block (0,1) is C, the same as (2,0) and unlike A above it; a decoder that takes the
    // block above for "same as previous" there gets A's endpoints, and every delta after it drifts.
    {
        Texture t;
        t.width = 12;
        t.height = 8;
        t.format = 2;
        t.color_ep = {0x11112222u, 0x33334444u, 0x55556666u, 0x77778888u};
        t.color_sel = {{}};
        t.alpha_ep = {0x0000u, 0xff20u, 0x8040u, 0x10f0u};
        t.alpha_sel = {{}};
        const uint32_t ids[6] = {0, 1, 2, 2, 0, 3};
        std::vector<Texture::Block> lv;
        for (uint32_t id : ids) lv.push_back({id, 0, id, 0});
        t.blocks.push_back(lv);
        check_valid("DXT5 12x8 column 0 refers to the previous row's last block", t, Format::BC3);
    }

    std::vector<uint8_t> out;
    Format fmt = Format::RGBA8;

    // Over-subscribed Huffman tables (Kraft's sum > 1) are rejected, not written past the fast table.
    {
        EncodeOptions o;
        o.ref_model = BadModel::OversubscribedCodeLengths;
        const std::vector<uint8_t> b = encode(dxt1, o);
        expect(!crunch::decode(b.data(), b.size(), 0, 0, 4, fmt, out), "over-subscribed code-length table rejected");
        o.ref_model = BadModel::OversubscribedSymbols;
        const std::vector<uint8_t> c = encode(dxt1, o);
        expect(!crunch::decode(c.data(), c.size(), 0, 0, 4, fmt, out), "over-subscribed symbol table rejected");
    }

    // Headers that ask for too much from too little.
    {
        auto rejected = [&](const std::vector<uint8_t>& b, const char* what) {
            expect(!decode_any(b, b.size(), 0, 0, 16, out) && out.empty(), what);
        };
        rejected(header_only(65535, 65535, 16, 1, 2, 64), "65535x65535 DXT5, 16 mips, 64-byte body");
        rejected(header_only(65535, 65535, 1, 1, 0, 4096), "65535x65535 DXT1 from a 4 KiB level");
        rejected(header_only(65535, 65535, 17, 1, 2, 64), "17 mips for 65535 (the chain has 16)");
        rejected(header_only(16, 16, 6, 1, 0, 64), "6 mips for 16x16 (the chain has 5)");
        rejected(header_only(64, 64, 255, 1, 0, 64), "255 mips");
        rejected(header_only(64, 64, 1, 6, 0, 64), "cube map (6 faces)");
        rejected(header_only(64, 64, 1, 0, 0, 64), "zero faces");
        rejected(header_only(0, 64, 1, 1, 0, 64), "zero width");
        rejected(header_only(64, 64, 1, 1, 7, 64), "unsupported format");
        // Level offsets outside the blob, inside the header, or out of order.
        std::vector<uint8_t> b = encode(dxt1);
        std::vector<uint8_t> bad = b;
        put_be(bad, 70, 0xFFFFFFF0u, 4);
        rejected(bad, "level offset past the end");
        bad = b;
        put_be(bad, 70, 4, 4);
        rejected(bad, "level offset inside the header");
        bad = b;
        put_be(bad, 74, 80, 4);
        rejected(bad, "level offsets out of order");
        bad = b;
        put_be(bad, 33, 0xFFFFFF, 3);
        rejected(bad, "colour endpoint palette past the end");
        bad = b;
        put_be(bad, 67, 0xFFFFFF, 3);
        rejected(bad, "tables past the end");
        bad = b;
        put_be(bad, 39, 0, 2);
        rejected(bad, "empty colour endpoint palette");
        bad = b;
        put_be(bad, 6, 0xFFFFFFFFu, 4);
        rejected(bad, "data size past the end");
    }

    fuzz("DXT1", encode(dxt1), dxt1.width, dxt1.height, dxt1.levels, rng, 20000);
    fuzz("DXT5", encode(dxt5), dxt5.width, dxt5.height, dxt5.levels, rng, 20000);
    fuzz("DXT5A", encode(bc4), bc4.width, bc4.height, bc4.levels, rng, 10000);

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("crunch fuzz: OK\n");
    return 0;
}
