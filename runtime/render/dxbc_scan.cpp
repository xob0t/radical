#include "render/dxbc_scan.h"

#include <algorithm>
#include <cstring>
#include <strings.h>
#include <vector>

namespace radical::render {

namespace {

// Shader model 4 token formats (d3d10tokenizedprogramformat.hpp).
enum Opcode : uint32_t {
    kAdd = 0,
    kAnd = 1,
    kBreak = 2,
    kBreakC = 3,
    kCall = 4,
    kCallC = 5,
    kCase = 6,
    kContinue = 7,
    kContinueC = 8,
    kDefault = 10,
    kDiv = 14,
    kDp2 = 15,
    kDp3 = 16,
    kDp4 = 17,
    kElse = 18,
    kEndIf = 21,
    kEndLoop = 22,
    kEndSwitch = 23,
    kEq = 24,
    kExp = 25,
    kFrc = 28,
    kGe = 29,
    kIf = 31,
    kLog = 47,
    kLoop = 48,
    kLt = 49,
    kMad = 50,
    kMax = 51,
    kMin = 52,
    kCustomData = 53,
    kMov = 54,
    kMovc = 55,
    kMul = 56,
    kNe = 57,
    kOr = 60,
    kRet = 62,
    kRetC = 63,
    kRoundNe = 64,
    kRoundNi = 65,
    kRoundPi = 66,
    kRoundZ = 67,
    kRsq = 68,
    kRcp = 70,
    kSqrt = 76,
    kSwitch = 83,
    kXor = 85,
    kFirstDcl = 88,
    kLastDcl = 106,
};

bool is_componentwise_opcode(uint32_t op) {
    switch (op) {
        case kAdd:
        case kAnd:
        case kDiv:
        case kEq:
        case kExp:
        case kFrc:
        case kGe:
        case kLog:
        case kLt:
        case kMad:
        case kMax:
        case kMin:
        case kMov:
        case kMovc:
        case kMul:
        case kNe:
        case kOr:
        case kRoundNe:
        case kRoundNi:
        case kRoundPi:
        case kRoundZ:
        case kRsq:
        case kRcp:
        case kSqrt:
        case kXor:
            return true;
        default:
            return false;
    }
}
enum OperandType : uint32_t { kTemp = 0, kInput = 1, kOutput = 2, kImm32 = 4, kImm64 = 5, kConstantBuffer = 8 };

bool is_control_flow_opcode(uint32_t op) {
    switch (op) {
        case kBreak:
        case kBreakC:
        case kCall:
        case kCallC:
        case kCase:
        case kContinue:
        case kContinueC:
        case kDefault:
        case kElse:
        case kEndIf:
        case kEndLoop:
        case kEndSwitch:
        case kIf:
        case kLoop:
        case kRetC:
        case kSwitch:
            return true;
        default:
            return false;
    }
}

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

namespace {

bool decode_sm4_vs_instructions(const uint8_t* dxbc, size_t size, std::vector<Instr>& out) {
    uint32_t n = 0;
    const uint8_t* code = find_chunk(dxbc, size, "SHDR", n);
    if (!code) code = find_chunk(dxbc, size, "SHEX", n);
    if (!code || n < 8 || n % 4) return false;
    std::vector<uint32_t> words(n / 4);
    std::memcpy(words.data(), code, n);
    uint32_t version = words[0];
    if (((version >> 16) & 0xffff) != 1 || ((version >> 4) & 0xf) != 4) return false;  // vs_4_x only
    uint32_t len = std::min<uint32_t>(words[1], uint32_t(words.size()));
    size_t at = 2;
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
            out.push_back(std::move(ins));
        }
        at += ilen;
    }
    return true;
}

uint32_t temp_read_mask(const Instr& ins, uint32_t reg) {
    uint32_t m = 0;
    for (size_t i = 1; i < ins.ops.size(); ++i) {
        const Operand& o = ins.ops[i];
        if (o.type != kTemp || o.dims < 1 || o.index[0] != reg) continue;
        if (o.comps == 1) {
            m |= 1u;
        } else if (o.comps == 4) {
            // Only narrow by the destination write mask for strictly component-wise opcodes.
            // Cross-lane instructions (dot products, texture samples such as sample_l, loads, etc.)
            // may consume lanes outside the destination write mask, so treat all 4 swizzled lanes as read.
            const uint32_t dmask =
                (is_componentwise_opcode(ins.opcode) && !ins.ops.empty() && ins.ops[0].comps == 4) ? ins.ops[0].mask
                                                                                                   : 0xfu;
            for (int k = 0; k < 4; ++k) {
                if (dmask & (1u << k)) m |= (1u << o.swz[k]);
            }
        } else {
            m |= 0xfu;
        }
    }
    return m;
}

uint32_t temp_write_mask(const Instr& ins, uint32_t reg) {
    if (ins.ops.empty()) return 0;
    const Operand& d = ins.ops[0];
    if (d.type != kTemp || d.dims < 1 || d.index[0] != reg) return 0;
    return d.comps == 4 ? d.mask : 1u;
}

struct DeadTempSet {
    static constexpr int kCapacity = 8;
    uint32_t reg[kCapacity] = {};
    uint32_t mask[kCapacity] = {};
    int count = 0;
    bool overflow = false;

    void add(uint32_t r, uint32_t m) {
        if (!m) return;
        for (int i = 0; i < count; ++i) {
            if (reg[i] == r) {
                mask[i] |= m;
                return;
            }
        }
        if (count < kCapacity) {
            reg[count] = r;
            mask[count] = m;
            ++count;
        } else {
            overflow = true;
        }
    }
    void clear_written(uint32_t r, uint32_t write_mask) {
        for (int i = 0; i < count; ++i) {
            if (reg[i] == r) mask[i] &= ~write_mask;
        }
    }
    bool any_live() const {
        for (int i = 0; i < count; ++i)
            if (mask[i] != 0) return true;
        return false;
    }
    bool verify_dead_after(const std::vector<Instr>& all, size_t start_idx) {
        if (overflow) return false;
        for (size_t idx = start_idx; idx < all.size() && any_live(); ++idx) {
            const Instr& ins = all[idx];
            for (int i = 0; i < count; ++i) {
                if (!mask[i]) continue;
                if (temp_read_mask(ins, reg[i]) & mask[i]) return false;
                mask[i] &= ~temp_write_mask(ins, reg[i]);
            }
        }
        return true;
    }
};

}  // namespace

bool canonical_object_transform(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg,
                                uint8_t out_order[3]) {
    std::vector<Instr> all;
    if (!decode_sm4_vs_instructions(dxbc, size, all)) return false;

    auto is_pos = [&](const Operand& o) { return o.type == kInput && o.dims >= 1 && int(o.index[0]) == pos_reg; };
    auto is_cb = [&](const Operand& o) { return o.type == kConstantBuffer && o.dims == 2 && int(o.index[0]) == cb_slot; };
    auto in_matrix = [&](const Operand& o) {
        return is_cb(o) && (o.relative || (int(o.index[1]) >= cb_reg && int(o.index[1]) < cb_reg + 4));
    };

    // The instructions that read the position or the matrix.
    bool has_control_flow = false;
    std::vector<size_t> use_at;
    for (size_t number = 0; number < all.size(); ++number) {
        const Instr& ins = all[number];
        if (is_control_flow_opcode(ins.opcode)) has_control_flow = true;
        bool touches = false;
        for (size_t i = 0; i < ins.ops.size(); i++) {
            const Operand& o = ins.ops[i];
            if (is_cb(o) && o.relative) return false;  // could reach the matrix
            if (i > 0 && (is_pos(o) || in_matrix(o))) touches = true;
            if (i == 0 && (is_pos(o) || is_cb(o))) return false;  // written? not in a vertex program
        }
        if (touches) use_at.push_back(number);
    }
    if (use_at.size() != 4) return false;

    // Straight line: the four instructions are consecutive (nothing can read or write the
    // partial sum between them).
    for (int i = 1; i < 4; i++)
        if (use_at[size_t(i)] != use_at[size_t(i) - 1] + 1) return false;

    // The four instructions, in order.
    const uint32_t mask = all[use_at[0]].ops.empty() ? 0 : all[use_at[0]].ops[0].mask;
    uint32_t acc_reg = 0;
    DeadTempSet dead_acc;
    bool seen[4] = {false, false, false, false};  // components of the position used, x y z w
    uint8_t order[3] = {1, 0, 2};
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
        const Instr& ins = all[use_at[size_t(i)]];
        if (ins.saturate || ins.ops.empty() || ins.ops[0].dims < 1 || ins.ops[0].relative || ins.ops[0].comps != 4 ||
            ins.ops[0].mask != mask || ins.ops[0].modified || !mask)
            return false;
        const Operand& d = ins.ops[0];
        if (i < 3) {
            if (d.type != kTemp) return false;
        } else {
            if (d.type != kTemp && d.type != kOutput) return false;
        }
        if (i == 0) {
            if (ins.opcode != kMul || ins.ops.size() != 3) return false;
            const Operand* v = is_pos(ins.ops[1]) ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = v == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            int c;
            if (!is_pos(*v) || !comp_of(*v, c) || c > 2 || !matrix_column(*m, c)) return false;
            seen[c] = true;
            order[0] = uint8_t(c);
            acc_reg = d.index[0];
        } else if (i < 3 || ins.opcode == kMad) {
            if (ins.opcode != kMad || ins.ops.size() != 4) return false;
            const Operand* v = is_pos(ins.ops[1]) ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = v == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            const Operand& acc = ins.ops[3];
            int c;
            if (!is_pos(*v) || !comp_of(*v, c) || !matrix_column(*m, c) || seen[c]) return false;
            if (i < 3 && c > 2) return false;
            if (i == 3 && c != 3) return false;
            if (acc.type != kTemp || acc.index[0] != acc_reg || !identity_lanes(acc)) return false;
            seen[c] = true;
            if (i < 3) order[i] = uint8_t(c);
            if (d.type == kTemp) {
                dead_acc.clear_written(d.index[0], d.mask);
                if (d.index[0] != acc_reg) {
                    dead_acc.add(acc_reg, mask);
                    acc_reg = d.index[0];
                }
            } else {
                dead_acc.add(acc_reg, mask);
            }
        } else {
            if (ins.opcode != kAdd || ins.ops.size() != 3) return false;
            const Operand* t = (ins.ops[1].type == kTemp && ins.ops[1].index[0] == acc_reg) ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = t == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            if (t->type != kTemp || t->index[0] != acc_reg || !identity_lanes(*t) || !matrix_column(*m, 3)) return false;
            if (d.type == kTemp) {
                dead_acc.clear_written(d.index[0], d.mask);
                if (d.index[0] != acc_reg) {
                    dead_acc.add(acc_reg, mask);
                    acc_reg = d.index[0];
                }
            } else {
                dead_acc.add(acc_reg, mask);
            }
        }
    }
    if (!seen[0] || !seen[1] || !seen[2]) return false;
    if (dead_acc.any_live()) {
        if (has_control_flow) return false;
        if (!dead_acc.verify_dead_after(all, use_at[3] + 1)) return false;
    }
    if (out_order) std::memcpy(out_order, order, 3);
    return true;
}

bool canonical_object_transform_with_flip(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg,
                                          int flip_cb_slot, int flip_cb_reg, int flip_comp, uint8_t out_order[3]) {
    if (flip_cb_slot < 0 || flip_cb_reg < 0 || flip_comp < 0 || flip_comp > 2) return false;
    std::vector<Instr> all;
    if (!decode_sm4_vs_instructions(dxbc, size, all)) return false;

    // Straight-line vertex program only (conservative: reject branches/loops/calls so forward liveness is exact).
    for (const Instr& ins : all) {
        if (is_control_flow_opcode(ins.opcode)) return false;
    }

    auto is_pos = [&](const Operand& o) { return o.type == kInput && o.dims >= 1 && int(o.index[0]) == pos_reg; };
    auto is_mat_cb = [&](const Operand& o) {
        return o.type == kConstantBuffer && o.dims == 2 && int(o.index[0]) == cb_slot;
    };
    auto is_flip_cb = [&](const Operand& o) {
        return o.type == kConstantBuffer && o.dims == 2 && int(o.index[0]) == flip_cb_slot;
    };
    auto in_matrix = [&](const Operand& o) {
        return is_mat_cb(o) && (o.relative || (int(o.index[1]) >= cb_reg && int(o.index[1]) < cb_reg + 4));
    };

    // Collect instructions touching unity_ObjectToWorld and instructions reading POSITION.
    std::vector<size_t> mat_at;
    std::vector<size_t> pos_at;
    for (size_t idx = 0; idx < all.size(); ++idx) {
        const Instr& ins = all[idx];
        bool touches_mat = false;
        bool touches_pos = false;
        for (size_t i = 0; i < ins.ops.size(); ++i) {
            const Operand& o = ins.ops[i];
            if ((is_mat_cb(o) || is_flip_cb(o)) && o.relative) return false;
            if (i == 0 && (is_pos(o) || is_mat_cb(o) || is_flip_cb(o))) return false;
            if (i > 0 && in_matrix(o)) touches_mat = true;
            if (i > 0 && is_pos(o)) touches_pos = true;
        }
        if (touches_mat) mat_at.push_back(idx);
        if (touches_pos) pos_at.push_back(idx);
    }
    if (mat_at.size() != 4) return false;
    for (int i = 1; i < 4; ++i) {
        if (mat_at[size_t(i)] != mat_at[size_t(i) - 1] + 1) return false;
    }

    // Every POSITION read outside mat_at[0..3] must be a pre-matrix `_Flip` multiply producing
    // flipped x and/or y lanes in temporary register(s).
    bool have_flip[2] = {false, false};
    uint32_t flip_dst_reg[2] = {0, 0};
    uint8_t flip_dst_lane[2] = {0, 1};
    size_t flip_instr_idx[2] = {0, 0};
    for (size_t idx : pos_at) {
        if (idx >= mat_at[0] && idx <= mat_at[3]) continue;
        if (idx >= mat_at[0]) return false;  // POSITION read after the matrix transform
        const Instr& ins = all[idx];
        if (ins.opcode != kMul || ins.saturate || ins.ops.size() != 3) return false;
        const Operand& d = ins.ops[0];
        if (d.type != kTemp || d.dims < 1 || d.modified || d.comps != 4 || d.mask == 0)
            return false;
        const Operand* vp = is_pos(ins.ops[1]) ? &ins.ops[1] : (is_pos(ins.ops[2]) ? &ins.ops[2] : nullptr);
        const Operand* fp = vp == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
        if (!vp || vp->modified || fp->modified) return false;
        if (!is_flip_cb(*fp) || fp->relative || int(fp->index[1]) != flip_cb_reg) return false;
        for (int lane = 0; lane < 4; ++lane) {
            if (!(d.mask & (1u << lane))) continue;
            const int pc = vp->swz[lane];
            const int fc = fp->swz[lane];
            if (pc != 0 && pc != 1) return false;
            if (fc != flip_comp + pc) return false;
            if (have_flip[pc]) return false;
            have_flip[pc] = true;
            flip_dst_reg[pc] = d.index[0];
            flip_dst_lane[pc] = uint8_t(lane);
            flip_instr_idx[pc] = idx;
        }
    }
    if (!have_flip[0] || !have_flip[1]) return false;

    // Verify neither flipped lane is read or clobbered between its flip `mul` and `mat_at[0]`.
    for (int pc = 0; pc < 2; ++pc) {
        const uint32_t lane_bit = 1u << flip_dst_lane[pc];
        for (size_t idx = flip_instr_idx[pc] + 1; idx < mat_at[0]; ++idx) {
            if (temp_read_mask(all[idx], flip_dst_reg[pc]) & lane_bit) return false;
            if (temp_write_mask(all[idx], flip_dst_reg[pc]) & lane_bit) return false;
        }
    }

    // Verify the 4 consecutive matrix instructions consume (flip_x, flip_y, v.z [, v.w]).
    const uint32_t mask = all[mat_at[0]].ops.empty() ? 0 : all[mat_at[0]].ops[0].mask;
    if (!mask) return false;
    auto identity_lanes = [&](const Operand& o) {
        if (o.modified) return false;
        for (int k = 0; k < 4; k++)
            if ((mask & (1u << k)) && o.swz[k] != k) return false;
        return true;
    };
    auto matrix_column = [&](const Operand& o, int column) {
        return is_mat_cb(o) && !o.relative && int(o.index[1]) == cb_reg + column && identity_lanes(o);
    };
    auto replicated_lane = [&](const Operand& o, int& out_lane) -> bool {
        if (o.modified) return false;
        out_lane = -1;
        for (int k = 0; k < 4; k++) {
            if (mask & (1u << k)) {
                if (out_lane < 0) out_lane = o.swz[k];
                else if (o.swz[k] != out_lane) return false;
            }
        }
        return out_lane >= 0;
    };
    auto pos_comp_of = [&](const Operand& o, int& out_c) -> bool {
        int lane = -1;
        if (!replicated_lane(o, lane)) return false;
        if (is_pos(o)) {
            if (lane != 2 && lane != 3) return false;  // x,y must come from flipped temp
            out_c = lane;
            return true;
        }
        if (o.type == kTemp && o.dims >= 1) {
            for (int pc = 0; pc < 2; ++pc) {
                if (o.index[0] == flip_dst_reg[pc] && lane == int(flip_dst_lane[pc])) {
                    out_c = pc;
                    return true;
                }
            }
        }
        return false;
    };

    bool seen[4] = {false, false, false, false};
    uint8_t order[3] = {1, 0, 2};
    uint32_t acc_reg = 0;
    // Track flipped lanes that have not yet been overwritten, plus any renamed intermediate accumulator temps.
    bool flip_live[2] = {true, true};
    DeadTempSet dead_acc;

    for (int i = 0; i < 4; ++i) {
        const Instr& ins = all[mat_at[size_t(i)]];
        if (ins.saturate || ins.ops.empty() || ins.ops[0].dims < 1 || ins.ops[0].relative || ins.ops[0].comps != 4 ||
            ins.ops[0].mask != mask || ins.ops[0].modified)
            return false;
        const Operand& d = ins.ops[0];
        if (i < 3) {
            if (d.type != kTemp) return false;
        } else {
            if (d.type != kTemp && d.type != kOutput) return false;
        }
        if (i == 0) {
            if (ins.opcode != kMul || ins.ops.size() != 3) return false;
            int c = -1;
            const Operand* m = nullptr;
            if (pos_comp_of(ins.ops[1], c)) m = &ins.ops[2];
            else if (pos_comp_of(ins.ops[2], c)) m = &ins.ops[1];
            else return false;
            if (c > 2 || !matrix_column(*m, c)) return false;
            if (c < 2 && !flip_live[c]) return false;
            seen[c] = true;
            order[0] = uint8_t(c);
            acc_reg = d.index[0];
        } else if (i < 3 || ins.opcode == kMad) {
            if (ins.opcode != kMad || ins.ops.size() != 4) return false;
            const Operand& acc = ins.ops[3];
            if (acc.type != kTemp || acc.index[0] != acc_reg || !identity_lanes(acc)) return false;
            int c = -1;
            const Operand* m = nullptr;
            if (pos_comp_of(ins.ops[1], c)) m = &ins.ops[2];
            else if (pos_comp_of(ins.ops[2], c)) m = &ins.ops[1];
            else return false;
            if (seen[c] || !matrix_column(*m, c)) return false;
            if (i < 3 && c > 2) return false;
            if (i == 3 && c != 3) return false;
            if (c < 2 && !flip_live[c]) return false;
            seen[c] = true;
            if (i < 3) order[i] = uint8_t(c);
            if (d.type == kTemp) {
                dead_acc.clear_written(d.index[0], d.mask);
                if (d.index[0] != acc_reg) {
                    dead_acc.add(acc_reg, mask);
                    acc_reg = d.index[0];
                }
            } else {
                dead_acc.add(acc_reg, mask);
            }
        } else {
            if (ins.opcode != kAdd || ins.ops.size() != 3) return false;
            const Operand* t = (ins.ops[1].type == kTemp && ins.ops[1].index[0] == acc_reg) ? &ins.ops[1] : &ins.ops[2];
            const Operand* m = t == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
            if (t->type != kTemp || t->index[0] != acc_reg || !identity_lanes(*t) || !matrix_column(*m, 3))
                return false;
            if (d.type == kTemp) {
                dead_acc.clear_written(d.index[0], d.mask);
                if (d.index[0] != acc_reg) {
                    dead_acc.add(acc_reg, mask);
                    acc_reg = d.index[0];
                }
            } else {
                dead_acc.add(acc_reg, mask);
            }
        }
        // Update liveness for writes performed by this matrix instruction.
        if (d.type == kTemp) {
            for (int pc = 0; pc < 2; ++pc) {
                if (d.index[0] == flip_dst_reg[pc] && (d.mask & (1u << flip_dst_lane[pc]))) {
                    flip_live[pc] = false;
                }
            }
        }
    }
    if (!seen[0] || !seen[1] || !seen[2]) return false;

    // Verify no subsequent instruction reads any surviving flipped lane or partial accumulator sum.
    for (int pc = 0; pc < 2; ++pc) {
        if (flip_live[pc]) dead_acc.add(flip_dst_reg[pc], 1u << flip_dst_lane[pc]);
    }
    if (!dead_acc.verify_dead_after(all, mat_at[3] + 1)) return false;

    if (out_order) std::memcpy(out_order, order, 3);
    return true;
}

bool canonical_object_transform_row_major(const uint8_t* dxbc, size_t size, int pos_reg, int cb_slot, int cb_reg) {
    std::vector<Instr> all;
    if (!decode_sm4_vs_instructions(dxbc, size, all)) return false;

    auto is_pos = [&](const Operand& o) { return o.type == kInput && o.dims >= 1 && int(o.index[0]) == pos_reg; };
    auto is_cb = [&](const Operand& o) { return o.type == kConstantBuffer && o.dims == 2 && int(o.index[0]) == cb_slot; };
    auto in_matrix = [&](const Operand& o) {
        return is_cb(o) && (o.relative || (int(o.index[1]) >= cb_reg && int(o.index[1]) < cb_reg + 4));
    };

    std::vector<size_t> use_at;
    for (size_t number = 0; number < all.size(); ++number) {
        const Instr& ins = all[number];
        bool touches = false;
        for (size_t i = 0; i < ins.ops.size(); ++i) {
            const Operand& o = ins.ops[i];
            if (is_cb(o) && o.relative) return false;
            if (i > 0 && (is_pos(o) || in_matrix(o))) touches = true;
            if (i == 0 && (is_pos(o) || is_cb(o))) return false;
        }
        if (touches) use_at.push_back(number);
    }
    if (use_at.size() != 4) return false;
    for (int i = 1; i < 4; ++i)
        if (use_at[size_t(i)] != use_at[size_t(i) - 1] + 1) return false;

    auto identity_xyzw = [](const Operand& o) {
        return !o.modified && o.comps == 4 && o.swz[0] == 0 && o.swz[1] == 1 && o.swz[2] == 2 && o.swz[3] == 3;
    };

    uint32_t dst_type = 0, dst_reg = 0;
    bool seen[4] = {false, false, false, false};
    for (int i = 0; i < 4; ++i) {
        const Instr& ins = all[use_at[size_t(i)]];
        if (ins.opcode != kDp4 || ins.saturate || ins.ops.size() != 3) return false;
        const Operand& d = ins.ops[0];
        if ((d.type != kTemp && d.type != kOutput) || d.dims < 1 || d.relative || d.modified || d.comps != 4)
            return false;
        int row = -1;
        for (int r = 0; r < 4; ++r)
            if (d.mask == (1u << r)) row = r;
        if (row < 0 || seen[row]) return false;
        if (i == 0) {
            dst_type = d.type;
            dst_reg = d.index[0];
        } else if (d.type != dst_type || d.index[0] != dst_reg) {
            return false;
        }
        const Operand* v = is_pos(ins.ops[1]) ? &ins.ops[1] : (is_pos(ins.ops[2]) ? &ins.ops[2] : nullptr);
        const Operand* m = v == &ins.ops[1] ? &ins.ops[2] : &ins.ops[1];
        if (!v || !identity_xyzw(*v)) return false;
        if (!is_cb(*m) || m->relative || int(m->index[1]) != cb_reg + row || !identity_xyzw(*m)) return false;
        seen[row] = true;
    }
    return seen[0] && seen[1] && seen[2] && seen[3];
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
