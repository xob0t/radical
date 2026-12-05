#include "render/dxbc_scan.h"

#include <algorithm>
#include <cstring>
#include <strings.h>
#include <vector>

namespace radical::render {

namespace {

// Shader model 4 token formats (d3d10tokenizedprogramformat.hpp).
enum Opcode : uint32_t { kAdd = 0, kMad = 50, kMul = 56, kCustomData = 53, kFirstDcl = 88, kLastDcl = 106 };
enum OperandType : uint32_t { kTemp = 0, kInput = 1, kImm32 = 4, kImm64 = 5, kConstantBuffer = 8 };

struct Operand {
    uint32_t type = 0;
    int comps = 0;          // 0, 1 or 4
    uint32_t mask = 0xf;    // destinations: write mask
    uint8_t swz[4] = {0, 1, 2, 3};
    uint32_t index[3] = {0, 0, 0};
    int dims = 0;
    bool relative = false;  // any index uses a register
    bool modified = false;  // neg / abs
};

struct Instr {
    uint32_t opcode = 0;
    bool saturate = false;
    std::vector<Operand> ops;
};

struct Reader {
    const uint32_t* p;
    const uint32_t* end;
    bool ok = true;
    uint32_t next() {
        if (p >= end) {
            ok = false;
            return 0;
        }
        return *p++;
    }
};

bool read_operand(Reader& r, Operand& o, int depth = 0) {
    uint32_t t = r.next();
    uint32_t nc = t & 3;
    o.comps = nc == 0 ? 0 : nc == 1 ? 1 : nc == 2 ? 4 : -1;
    if (o.comps < 0) return false;
    if (o.comps == 4) {
        uint32_t mode = (t >> 2) & 3;
        if (mode == 0) {
            o.mask = (t >> 4) & 0xf;
        } else if (mode == 1) {
            for (int i = 0; i < 4; i++) o.swz[i] = uint8_t((t >> (4 + 2 * i)) & 3);
        } else if (mode == 2) {
            uint8_t c = uint8_t((t >> 4) & 3);
            for (auto& s : o.swz) s = c;
        } else {
            return false;
        }
    }
    o.type = (t >> 12) & 0xff;
    o.dims = int((t >> 20) & 3);
    uint32_t rep[3] = {(t >> 22) & 7, (t >> 25) & 7, (t >> 28) & 7};
    if (t & 0x80000000u) {
        uint32_t ext = r.next();
        if ((ext & 0x3f) == 1 && ((ext >> 6) & 0xff) != 0) o.modified = true;
        if (ext & 0x80000000u) return false;  // more extensions: not expected in SM4
    }
    if (o.type == kImm32 || o.type == kImm64) {
        int words = (o.comps == 4 ? 4 : 1) * (o.type == kImm64 ? 2 : 1);
        for (int i = 0; i < words; i++) r.next();
        return r.ok;
    }
    for (int d = 0; d < o.dims; d++) {
        switch (rep[d]) {
            case 0: o.index[d] = r.next(); break;
            case 1: o.index[d] = r.next(); r.next(); break;
            case 2: {
                o.relative = true;
                Operand rel;
                if (depth > 2 || !read_operand(r, rel, depth + 1)) return false;
                break;
            }
            case 3: {
                o.index[d] = r.next();
                o.relative = true;
                Operand rel;
                if (depth > 2 || !read_operand(r, rel, depth + 1)) return false;
                break;
            }
            default: return false;
        }
    }
    return r.ok;
}

const uint8_t* find_chunk(const uint8_t* dxbc, size_t size, const char* fourcc, uint32_t& chunk_size) {
    if (size < 32 || std::memcmp(dxbc, "DXBC", 4) != 0) return nullptr;
    uint32_t count;
    std::memcpy(&count, dxbc + 28, 4);
    for (uint32_t i = 0; i < count && 32 + i * 4 + 4 <= size; i++) {
        uint32_t off;
        std::memcpy(&off, dxbc + 32 + i * 4, 4);
        if (off + 8 > size) continue;
        if (std::memcmp(dxbc + off, fourcc, 4) != 0) continue;
        std::memcpy(&chunk_size, dxbc + off + 4, 4);
        if (off + 8 + chunk_size > size) return nullptr;
        return dxbc + off + 8;
    }
    return nullptr;
}

}  // namespace

bool canonical_object_transform(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg) {
    uint32_t n = 0;
    const uint8_t* code = find_chunk(dxbc, size, "SHDR", n);
    if (!code) code = find_chunk(dxbc, size, "SHEX", n);
    if (!code || n < 8 || n % 4) return false;
    std::vector<uint32_t> words(n / 4);
    std::memcpy(words.data(), code, n);
    uint32_t version = words[0];
    if (((version >> 16) & 0xffff) != 1 || ((version >> 4) & 0xf) != 4) return false;  // vs_4_x only
    uint32_t len = std::min<uint32_t>(words[1], uint32_t(words.size()));

    auto is_pos = [&](const Operand& o) { return o.type == kInput && o.dims >= 1 && int(o.index[0]) == pos_reg; };
    auto is_cb = [&](const Operand& o) { return o.type == kConstantBuffer && o.dims == 2 && int(o.index[0]) == cb_slot; };
    auto in_matrix = [&](const Operand& o) {
        return is_cb(o) && (o.relative || (int(o.index[1]) >= cb_reg && int(o.index[1]) < cb_reg + 4));
    };

    // The instructions that read the position or the matrix, and the ones that write each temp.
    std::vector<Instr> uses;
    std::vector<size_t> use_at;
    size_t at = 2, number = 0;
    while (at < len) {
        uint32_t tok = words[at];
        uint32_t op = tok & 0x7ff;
        uint32_t ilen = op == kCustomData ? (at + 1 < len ? words[at + 1] : 0) : (tok >> 24) & 0x7f;
        if (ilen == 0 || at + ilen > len) return false;
        if (op != kCustomData && (op < kFirstDcl || op > kLastDcl)) {
            Reader r{words.data() + at + 1, words.data() + at + ilen};
            if (tok & 0x80000000u)  // extended opcode tokens
                while (r.ok && (r.next() & 0x80000000u)) {}
            Instr ins;
            ins.opcode = op;
            ins.saturate = (tok >> 13) & 1;
            while (r.ok && r.p < r.end) {
                Operand o;
                if (!read_operand(r, o)) return false;
                ins.ops.push_back(o);
            }
            if (!r.ok) return false;
            bool touches = false;
            for (size_t i = 0; i < ins.ops.size(); i++) {
                const Operand& o = ins.ops[i];
                if (is_cb(o) && o.relative) return false;  // could reach the matrix
                if (i > 0 && (is_pos(o) || in_matrix(o))) touches = true;
                if (i == 0 && (is_pos(o) || is_cb(o))) return false;  // written? not in a vertex program
            }
            if (touches) {
                uses.push_back(std::move(ins));
                use_at.push_back(number);
            }
        }
        at += ilen;
        number++;
    }
    if (uses.size() != 4) return false;

    // The four instructions, in order.
    const uint32_t mask = uses[0].ops.empty() ? 0 : uses[0].ops[0].mask;
    uint32_t temp = 0;
    bool seen[4] = {false, false, false, false};  // components of the position used, x y z w
    auto comp_of = [&](const Operand& v, int& c) {
        // A replicated component of the position, in every lane the write mask enables.
        c = -1;
        for (int k = 0; k < 4; k++)
            if (mask & (1u << k)) {
                if (c < 0) c = v.swz[k];
                else if (v.swz[k] != c) return false;
            }
        return c >= 0 && !v.modified;
    };
    auto identity_lanes = [&](const Operand& o) {
        if (o.modified) return false;
        for (int k = 0; k < 4; k++)
            if ((mask & (1u << k)) && o.swz[k] != k) return false;
        return true;
    };
    auto matrix_column = [&](const Operand& o, int column) {
        return is_cb(o) && !o.relative && int(o.index[1]) == cb_reg + column && identity_lanes(o);
    };
    for (int i = 0; i < 4; i++) {
        const Instr& ins = uses[size_t(i)];
        if (ins.saturate || ins.ops.empty() || ins.ops[0].type != kTemp || ins.ops[0].mask != mask || ins.ops[0].modified ||
            !mask)
            return false;
        const Operand& d = ins.ops[0];
        if (i == 0) temp = d.index[0];
        else if (i < 3 && d.index[0] != temp) return false;
        if (i == 0) {
            if (ins.opcode != kMul || ins.ops.size() != 3) return false;
            const Operand* v = is_pos(ins.ops[1]) ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = v == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            int c;
            if (!is_pos(*v) || !comp_of(*v, c) || c > 2 || !matrix_column(*m, c)) return false;
            seen[c] = true;
        } else if (i < 3 || ins.opcode == kMad) {
            if (ins.opcode != kMad || ins.ops.size() != 4) return false;
            const Operand* v = is_pos(ins.ops[1]) ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = v == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            const Operand& acc = ins.ops[3];
            int c;
            if (!is_pos(*v) || !comp_of(*v, c) || !matrix_column(*m, c) || seen[c]) return false;
            if (i < 3 && c > 2) return false;
            if (i == 3 && c != 3) return false;
            if (acc.type != kTemp || acc.index[0] != temp || !identity_lanes(acc)) return false;
            seen[c] = true;
        } else {
            if (ins.opcode != kAdd || ins.ops.size() != 3) return false;
            const Operand* t = ins.ops[1].type == kTemp ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = t == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            if (t->type != kTemp || t->index[0] != temp || !identity_lanes(*t) || !matrix_column(*m, 3)) return false;
        }
    }
    if (!seen[0] || !seen[1] || !seen[2]) return false;
    // Straight line: the four instructions are consecutive (nothing can read or write the
    // partial sum between them), and the last overwrites the accumulator itself, so no partial
    // sum survives them.
    for (int i = 1; i < 4; i++)
        if (use_at[size_t(i)] != use_at[size_t(i) - 1] + 1) return false;
    if (uses[3].ops[0].index[0] != temp) return false;
    return true;
}

}  // namespace radical::render

namespace radical::render {

int dxbc_input_register(const uint8_t* blob, size_t size, const char* semantic, int index) {
    if (!blob || size < 32 || std::memcmp(blob, "DXBC", 4) != 0) return -1;
    uint32_t chunks = 0;
    std::memcpy(&chunks, blob + 28, 4);
    for (uint32_t c = 0; c < chunks && 32 + size_t(c) * 4 + 4 <= size; c++) {
        uint32_t off = 0;
        std::memcpy(&off, blob + 32 + c * 4, 4);
        if (size_t(off) + 12 > size || std::memcmp(blob + off, "ISGN", 4) != 0) continue;
        const uint8_t* data = blob + off + 8;
        uint32_t chunk_size = 0, count = 0;
        std::memcpy(&chunk_size, blob + off + 4, 4);
        if (size_t(off) + 8 + chunk_size > size) return -1;
        std::memcpy(&count, data, 4);
        for (uint32_t i = 0; i < count && 8 + size_t(i + 1) * 24 <= chunk_size; i++) {
            const uint8_t* e = data + 8 + i * 24;
            uint32_t name_off, sem_index, sysval, reg;
            std::memcpy(&name_off, e, 4);
            std::memcpy(&sem_index, e + 4, 4);
            std::memcpy(&sysval, e + 8, 4);
            std::memcpy(&reg, e + 16, 4);
            if (sysval != 0 || name_off >= chunk_size || int(sem_index) != index) continue;
            const char* name = reinterpret_cast<const char*>(data + name_off);
            size_t room = chunk_size - name_off, n = std::strlen(semantic);
            if (room <= n || strncasecmp(name, semantic, n) != 0 || name[n] != 0) continue;
            return int(reg);
        }
    }
    return -1;
}

bool dxbc_constants(const uint8_t* blob, size_t size, std::vector<DxbcConstant>& out) {
    out.clear();
    if (!blob || size < 32 || std::memcmp(blob, "DXBC", 4) != 0) return false;
    auto u32 = [](const uint8_t* q) {
        uint32_t v;
        std::memcpy(&v, q, 4);
        return v;
    };
    auto u16 = [](const uint8_t* q) {
        uint16_t v;
        std::memcpy(&v, q, 2);
        return v;
    };
    uint32_t chunks = u32(blob + 28);
    for (uint32_t c = 0; c < chunks && 32 + size_t(c) * 4 + 4 <= size; c++) {
        uint32_t off = u32(blob + 32 + size_t(c) * 4);
        if (size_t(off) + 8 > size || std::memcmp(blob + off, "RDEF", 4) != 0) continue;
        uint32_t n = u32(blob + off + 4);
        if (size_t(off) + 8 + n > size || n < 28) return false;
        const uint8_t* d = blob + off + 8;  // offsets in the chunk are from here
        auto str = [&](uint32_t at) {
            std::string r;
            for (uint32_t i = at; i < n && d[i]; i++) r += char(d[i]);
            return r;
        };
        const uint32_t cb_count = u32(d), cb_off = u32(d + 4);
        const uint8_t major = d[17];
        const size_t var_size = major >= 5 ? 40 : 24;  // shader model 5 adds texture and sampler ranges
        for (uint32_t b = 0; b < cb_count; b++) {
            const size_t cb = size_t(cb_off) + size_t(b) * 24;
            if (cb + 24 > n) return false;
            std::string buffer = str(u32(d + cb));
            const uint32_t vars = u32(d + cb + 4), var_off = u32(d + cb + 8);
            for (uint32_t v = 0; v < vars; v++) {
                const size_t vd = size_t(var_off) + size_t(v) * var_size;
                if (vd + 24 > n) return false;
                const uint32_t type_off = u32(d + vd + 16);
                if (size_t(type_off) + 12 > n) return false;
                DxbcConstant k;
                k.buffer = buffer;
                k.name = str(u32(d + vd));
                k.offset = u32(d + vd + 4);
                k.size = u32(d + vd + 8);
                k.cls = u16(d + type_off);
                k.rows = u16(d + type_off + 4);
                k.columns = u16(d + type_off + 6);
                k.elements = u16(d + type_off + 8);
                out.push_back(std::move(k));
            }
        }
        return true;
    }
    return false;
}

}  // namespace radical::render
