#include "render/crunch.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace radical::render::crunch {

namespace {

uint16_t read_be16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
uint32_t read_be24(const uint8_t* p) { return (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2]; }
uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

struct PaletteDesc {
    uint32_t ofs = 0;
    uint32_t size = 0;
    uint16_t num = 0;
};

struct Header {
    uint16_t header_size = 0;
    uint32_t data_size = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t levels = 0;
    uint8_t faces = 0;
    uint8_t format = 0;
    PaletteDesc ce, cs, ae, as;
    uint16_t tables_size = 0;
    uint32_t tables_ofs = 0;
    std::vector<uint32_t> level_ofs;
};

bool parse_header(const uint8_t* data, size_t size, Header& h) {
    if (!data || size < 74) return false;
    if (read_be16(data) != 0x4878u) return false;  // 'Hx'
    h.header_size = read_be16(data + 2);
    h.data_size = read_be32(data + 6);
    if (h.header_size < 74 || h.header_size > size || h.data_size > size) return false;
    h.width = read_be16(data + 12);
    h.height = read_be16(data + 14);
    h.levels = data[16];
    h.faces = data[17];
    h.format = data[18];
    if (h.width == 0 || h.height == 0 || h.levels == 0 || h.faces == 0) return false;
    if (size_t(70) + size_t(h.levels) * 4 > h.header_size) return false;

    auto read_pal = [&](size_t off) -> PaletteDesc {
        return {read_be24(data + off), read_be24(data + off + 3), read_be16(data + off + 6)};
    };
    h.ce = read_pal(33);
    h.cs = read_pal(41);
    h.ae = read_pal(49);
    h.as = read_pal(57);
    h.tables_size = read_be16(data + 65);
    h.tables_ofs = read_be24(data + 67);
    h.level_ofs.resize(h.levels);
    for (uint8_t i = 0; i < h.levels; i++) h.level_ofs[i] = read_be32(data + 70 + size_t(i) * 4);
    return true;
}

struct HuffmanTable {
    static constexpr int kFastBits = 10;
    static constexpr int kFastSize = 1 << kFastBits;
    static constexpr int kMaxBits = 16;

    int32_t fast[kFastSize];  // low 16 bits: symbol, high 16 bits: code length (0 = slow path)
    uint32_t max_code[kMaxBits + 2] = {};
    int32_t val_ptr[kMaxBits + 2] = {};
    std::vector<uint16_t> sorted_syms;
    bool valid = false;

    bool build(const std::vector<uint8_t>& lengths) {
        std::memset(fast, 0, sizeof(fast));
        std::memset(max_code, 0, sizeof(max_code));
        std::memset(val_ptr, 0, sizeof(val_ptr));
        sorted_syms.clear();
        valid = false;

        uint32_t count[kMaxBits + 1] = {};
        uint32_t total_syms = 0;
        for (uint8_t l : lengths) {
            if (l > kMaxBits) return false;
            if (l > 0) {
                count[l]++;
                total_syms++;
            }
        }
        if (total_syms == 0) return false;

        uint32_t next_code[kMaxBits + 2] = {};
        uint32_t offsets[kMaxBits + 2] = {};
        uint32_t code = 0;
        uint32_t idx = 0;
        for (int l = 1; l <= kMaxBits; l++) {
            next_code[l] = code;
            offsets[l] = idx;
            val_ptr[l] = int32_t(idx) - int32_t(code);
            if (count[l] > 0) {
                max_code[l] = code + count[l];  // exclusive upper bound
            } else {
                max_code[l] = 0;
            }
            code = (code + count[l]) << 1;
            idx += count[l];
        }

        sorted_syms.resize(total_syms);
        for (size_t s = 0; s < lengths.size(); s++) {
            uint8_t l = lengths[s];
            if (l == 0) continue;
            uint32_t c = next_code[l]++;
            sorted_syms[offsets[l]++] = uint16_t(s);
            if (l <= kFastBits) {
                int shift = kFastBits - l;
                uint32_t base = c << shift;
                uint32_t span = 1u << shift;
                int32_t entry = int32_t((uint32_t(l) << 16) | uint32_t(s));
                for (uint32_t k = 0; k < span; k++) fast[base + k] = entry;
            }
        }
        valid = true;
        return true;
    }
};

struct BitReader {
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    uint64_t buf = 0;
    int bits = 0;
    bool error = false;

    BitReader(const uint8_t* data, size_t size) : ptr(data), end(data + size) {}

    void refill() {
        while (bits <= 56 && ptr < end) {
            buf = (buf << 8) | uint64_t(*ptr++);
            bits += 8;
        }
    }

    uint32_t get_bits(int n) {
        if (n == 0) return 0;
        refill();
        if (bits < n) {
            // Pad trailing zeros at end of stream (canonical Huffman may over-peek).
            uint32_t v = bits > 0 ? uint32_t((buf & ((1ull << bits) - 1)) << (n - bits)) : 0u;
            bits = 0;
            return v;
        }
        bits -= n;
        return uint32_t((buf >> bits) & ((1ull << n) - 1));
    }

    uint32_t peek_bits(int n) {
        refill();
        if (bits >= n) return uint32_t((buf >> (bits - n)) & ((1ull << n) - 1));
        return bits > 0 ? uint32_t((buf & ((1ull << bits) - 1)) << (n - bits)) : 0u;
    }

    uint16_t decode(const HuffmanTable& t) {
        if (!t.valid) {
            error = true;
            return 0;
        }
        uint32_t p = peek_bits(HuffmanTable::kFastBits);
        int32_t e = t.fast[p];
        if (e != 0) {
            int len = int(uint32_t(e) >> 16);
            bits = std::max(0, bits - len);
            return uint16_t(e & 0xFFFF);
        }
        uint32_t code = peek_bits(HuffmanTable::kMaxBits);
        for (int l = HuffmanTable::kFastBits + 1; l <= HuffmanTable::kMaxBits; l++) {
            uint32_t c = code >> (HuffmanTable::kMaxBits - l);
            if (c < t.max_code[l]) {
                bits = std::max(0, bits - l);
                int32_t idx = t.val_ptr[l] + int32_t(c);
                if (idx >= 0 && size_t(idx) < t.sorted_syms.size()) return t.sorted_syms[size_t(idx)];
                break;
            }
        }
        error = true;
        return 0;
    }

    bool read_model(HuffmanTable& out) {
        uint32_t total = get_bits(14);
        if (total == 0 || total > 8192) return false;
        uint32_t num_cl = get_bits(5);
        if (num_cl == 0 || num_cl > 21) return false;
        static constexpr uint8_t kOrder[21] = {17, 18, 19, 20, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15, 16};
        std::vector<uint8_t> cl_lens(21, 0);
        for (uint32_t i = 0; i < num_cl; i++) cl_lens[kOrder[i]] = uint8_t(get_bits(3));
        HuffmanTable cl_tbl;
        if (!cl_tbl.build(cl_lens)) return false;

        std::vector<uint8_t> sym_lens(total, 0);
        uint32_t i = 0;
        uint8_t prev = 0;
        while (i < total && !error) {
            uint16_t s = decode(cl_tbl);
            if (s <= 16) {
                sym_lens[i++] = uint8_t(s);
                if (s != 0) prev = uint8_t(s);
            } else if (s == 17) {
                uint32_t run = 3 + get_bits(3);
                if (i + run > total) return false;
                i += run;
            } else if (s == 18) {
                uint32_t run = 11 + get_bits(7);
                if (i + run > total) return false;
                i += run;
            } else if (s == 19) {
                uint32_t run = 3 + get_bits(2);
                if (i + run > total) return false;
                for (uint32_t k = 0; k < run; k++) sym_lens[i++] = prev;
            } else if (s == 20) {
                uint32_t run = 7 + get_bits(6);
                if (i + run > total) return false;
                for (uint32_t k = 0; k < run; k++) sym_lens[i++] = prev;
            } else {
                return false;
            }
        }
        return !error && out.build(sym_lens);
    }
};

bool unpack_color_endpoints(const uint8_t* data, size_t size, const PaletteDesc& pd, std::vector<uint32_t>& out) {
    if (pd.num == 0) return true;
    if (pd.ofs + pd.size > size) return false;
    BitReader br(data + pd.ofs, pd.size);
    HuffmanTable dm0, dm1;
    if (!br.read_model(dm0) || !br.read_model(dm1)) return false;
    out.resize(pd.num);
    uint32_t ar = 0, ag = 0, ab = 0, br_ = 0, bg = 0, bb = 0;
    for (uint16_t i = 0; i < pd.num; i++) {
        ar = (ar + br.decode(dm0)) & 31u;
        ag = (ag + br.decode(dm1)) & 63u;
        ab = (ab + br.decode(dm0)) & 31u;
        br_ = (br_ + br.decode(dm0)) & 31u;
        bg = (bg + br.decode(dm1)) & 63u;
        bb = (bb + br.decode(dm0)) & 31u;
        uint16_t c0 = uint16_t((ar << 11) | (ag << 5) | ab);
        uint16_t c1 = uint16_t((br_ << 11) | (bg << 5) | bb);
        out[i] = uint32_t(c0) | (uint32_t(c1) << 16);
    }
    return !br.error;
}

bool unpack_color_selectors(const uint8_t* data, size_t size, const PaletteDesc& pd, std::vector<uint32_t>& out) {
    if (pd.num == 0) return true;
    if (pd.ofs + pd.size > size) return false;
    BitReader br(data + pd.ofs, pd.size);
    HuffmanTable dm;
    if (!br.read_model(dm)) return false;
    out.resize(pd.num);
    static constexpr uint32_t kDxt1FromLin[4] = {0, 2, 3, 1};
    uint8_t cur[16] = {};
    for (uint16_t i = 0; i < pd.num; i++) {
        for (int j = 0; j < 16; j += 2) {
            uint16_t s = br.decode(dm);
            cur[j] ^= uint8_t(s & 3u);
            cur[j + 1] ^= uint8_t((s >> 2) & 3u);
        }
        uint32_t v = 0;
        for (int j = 0; j < 16; j++) v |= kDxt1FromLin[cur[j] & 3u] << (j * 2);
        out[i] = v;
    }
    return !br.error;
}

bool unpack_alpha_endpoints(const uint8_t* data, size_t size, const PaletteDesc& pd, std::vector<uint16_t>& out) {
    if (pd.num == 0) return true;
    if (pd.ofs + pd.size > size) return false;
    BitReader br(data + pd.ofs, pd.size);
    HuffmanTable dm;
    if (!br.read_model(dm)) return false;
    out.resize(pd.num);
    uint32_t a = 0, b = 0;
    for (uint16_t i = 0; i < pd.num; i++) {
        a = (a + br.decode(dm)) & 255u;
        b = (b + br.decode(dm)) & 255u;
        out[i] = uint16_t(a | (b << 8));
    }
    return !br.error;
}

bool unpack_alpha_selectors(const uint8_t* data, size_t size, const PaletteDesc& pd, std::vector<uint64_t>& out) {
    if (pd.num == 0) return true;
    if (pd.ofs + pd.size > size) return false;
    BitReader br(data + pd.ofs, pd.size);
    HuffmanTable dm;
    if (!br.read_model(dm)) return false;
    out.resize(pd.num);
    static constexpr uint64_t kDxt5FromLin[8] = {0, 2, 3, 4, 5, 6, 7, 1};
    uint8_t cur[16] = {};
    for (uint16_t i = 0; i < pd.num; i++) {
        for (int j = 0; j < 16; j += 2) {
            uint16_t s = br.decode(dm);
            cur[j] ^= uint8_t(s & 7u);
            cur[j + 1] ^= uint8_t((s >> 3) & 7u);
        }
        uint64_t v = 0;
        for (int j = 0; j < 16; j++) v |= kDxt5FromLin[cur[j] & 7u] << (j * 3);
        out[i] = v;
    }
    return !br.error;
}

}  // namespace

bool decode(const uint8_t* data, size_t size, int max_mips, gfx::Format& out_format, std::vector<uint8_t>& out) {
    out.clear();
    Header h;
    if (!parse_header(data, size, h)) return false;

    bool has_color = false;
    bool has_alpha = false;
    switch (h.format) {
        case 0:  // cCRNFmtDXT1
            out_format = gfx::Format::BC1;
            has_color = true;
            break;
        case 2: case 3: case 4: case 5: case 6:  // cCRNFmtDXT5 and swizzled variants
            out_format = gfx::Format::BC3;
            has_color = true;
            has_alpha = true;
            break;
        case 9:  // cCRNFmtDXT5A (BC4)
            out_format = gfx::Format::BC4;
            has_alpha = true;
            break;
        default:
            return false;
    }

    std::vector<uint32_t> ce, cs;
    std::vector<uint16_t> ae;
    std::vector<uint64_t> as_;
    if (has_color) {
        if (h.ce.num == 0 || h.cs.num == 0) return false;
        if (!unpack_color_endpoints(data, size, h.ce, ce)) return false;
        if (!unpack_color_selectors(data, size, h.cs, cs)) return false;
    }
    if (has_alpha) {
        if (h.ae.num == 0 || h.as.num == 0) return false;
        if (!unpack_alpha_endpoints(data, size, h.ae, ae)) return false;
        if (!unpack_alpha_selectors(data, size, h.as, as_)) return false;
    }

    if (h.tables_ofs + h.tables_size > size) return false;
    BitReader tbr(data + h.tables_ofs, h.tables_size);
    HuffmanTable ref_dm, ce_dm, cs_dm, ae_dm, as_dm;
    if (!tbr.read_model(ref_dm)) return false;
    if (has_color) {
        if (!tbr.read_model(ce_dm) || !tbr.read_model(cs_dm)) return false;
    }
    if (has_alpha) {
        if (!tbr.read_model(ae_dm) || !tbr.read_model(as_dm)) return false;
    }

    const int num_mips = std::min(int(h.levels), std::max(1, max_mips));
    const size_t block_bytes = (has_color && has_alpha) ? 16 : 8;

    size_t total_out = 0;
    for (int m = 0; m < num_mips; m++) {
        int mw = std::max(1, int(h.width) >> m);
        int mh = std::max(1, int(h.height) >> m);
        total_out += size_t((mw + 3) / 4) * size_t((mh + 3) / 4) * block_bytes;
    }
    out.resize(total_out);

    size_t dst_off = 0;
    std::vector<uint16_t> prev_ce, cur_ce, prev_ae, cur_ae;
    std::vector<uint8_t> ref_buf;

    for (int m = 0; m < num_mips; m++) {
        uint32_t lofs = h.level_ofs[size_t(m)];
        uint32_t lend = (m + 1 < int(h.levels)) ? h.level_ofs[size_t(m + 1)] : h.data_size;
        if (lofs >= size || lend > size || lend < lofs) return false;

        int mw = std::max(1, int(h.width) >> m);
        int mh = std::max(1, int(h.height) >> m);
        int bw = (mw + 3) / 4;
        int bh = (mh + 3) / 4;

        BitReader br(data + lofs, lend - lofs);
        prev_ce.assign(size_t(bw), 0);
        cur_ce.assign(size_t(bw), 0);
        prev_ae.assign(size_t(bw), 0);
        cur_ae.assign(size_t(bw), 0);
        ref_buf.assign(size_t((bw + 1) / 2), 0);

        uint32_t ce_cur = 0, ae_cur = 0;
        const uint32_t ce_num = uint32_t(ce.size());
        const uint32_t ae_num = uint32_t(ae.size());

        for (int y = 0; y < bh; y++) {
            for (int x = 0; x < bw; x++) {
                if ((x & 1) == 0 && (y & 1) == 0) {
                    ref_buf[size_t(x >> 1)] = uint8_t(br.decode(ref_dm));
                }
                uint8_t g = ref_buf[size_t(x >> 1)];
                int k = (x & 1) * 2 + (y & 1);
                uint8_t r = uint8_t((g >> (k * 2)) & 3u);

                if (r == 0) {
                    if (has_color) ce_cur = (ce_cur + br.decode(ce_dm)) % ce_num;
                    if (has_alpha) ae_cur = (ae_cur + br.decode(ae_dm)) % ae_num;
                } else if (r == 1) {
                    if (x > 0) {
                        if (has_color) ce_cur = cur_ce[size_t(x - 1)];
                        if (has_alpha) ae_cur = cur_ae[size_t(x - 1)];
                    } else if (y > 0) {
                        if (has_color) ce_cur = prev_ce[size_t(x)];
                        if (has_alpha) ae_cur = prev_ae[size_t(x)];
                    }
                } else if (r == 2) {
                    if (y > 0) {
                        if (has_color) ce_cur = prev_ce[size_t(x)];
                        if (has_alpha) ae_cur = prev_ae[size_t(x)];
                    } else if (x > 0) {
                        if (has_color) ce_cur = cur_ce[size_t(x - 1)];
                        if (has_alpha) ae_cur = cur_ae[size_t(x - 1)];
                    }
                } else {
                    return false;
                }

                if (has_color) cur_ce[size_t(x)] = uint16_t(ce_cur);
                if (has_alpha) cur_ae[size_t(x)] = uint16_t(ae_cur);

                uint32_t cs_i = has_color ? br.decode(cs_dm) : 0;
                uint32_t as_i = has_alpha ? br.decode(as_dm) : 0;
                if (br.error) return false;
                if (has_color && cs_i >= cs.size()) return false;
                if (has_alpha && as_i >= as_.size()) return false;

                uint8_t* dst = out.data() + dst_off;
                if (has_alpha) {
                    uint16_t aep = ae[ae_cur];
                    uint64_t asel = as_[as_i];
                    dst[0] = uint8_t(aep & 0xFFu);
                    dst[1] = uint8_t((aep >> 8) & 0xFFu);
                    for (int b = 0; b < 6; b++) dst[2 + b] = uint8_t((asel >> (b * 8)) & 0xFFu);
                    dst += 8;
                }
                if (has_color) {
                    uint32_t cep = ce[ce_cur];
                    uint32_t csel = cs[cs_i];
                    std::memcpy(dst, &cep, 4);
                    std::memcpy(dst + 4, &csel, 4);
                }
                dst_off += block_bytes;
            }
            if (has_color) std::swap(prev_ce, cur_ce);
            if (has_alpha) std::swap(prev_ae, cur_ae);
        }
    }
    return true;
}

}  // namespace radical::render::crunch
