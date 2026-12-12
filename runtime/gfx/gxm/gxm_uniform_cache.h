// Portable helper structures for PS Vita sceGxm uniform buffer packing and per-scene
// bound default uniform buffer tracking.
// Kept free of Vita SDK headers so host unit tests can verify F32/F16 layout probing,
// coalescing, zero-gap computation, and bound-UB skip invalidation directly.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace radical::gfx::gxm {

// A contiguous F32 uniform copy verified to be bit-identical to sceGxmSetUniformDataF.
struct DirectUniform {
    uint16_t dst_off = 0;
    uint16_t src_off = 0;
    uint16_t bytes = 0;
    uint8_t slot = 0;
    uint8_t pad = 0;
};

// A contiguous F16 uniform conversion (src F32 -> dst F16) verified to be bit-identical
// to sceGxmSetUniformDataF.
struct DirectF16Uniform {
    uint16_t dst_off = 0;
    uint16_t src_off = 0;
    uint16_t floats = 0;
    uint8_t slot = 0;
    uint8_t pad = 0;
};

// An uncovered byte range inside a default uniform buffer that must be zeroed when packing.
struct ZeroGap {
    uint16_t off = 0;
    uint16_t bytes = 0;
};

// Exact IEEE-754 binary32 -> binary16 conversion (round-to-nearest-even).
// Uses ARMv7 VFPv3-FP16 hardware vcvtb.f16.f32 on Vita when available.
inline uint16_t f32_to_f16(float f) {
#if defined(__vita__) && defined(__ARM_FP16_FORMAT_IEEE)
    __fp16 h = static_cast<__fp16>(f);
    uint16_t bits;
    std::memcpy(&bits, &h, 2);
    return bits;
#else
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const uint32_t exp = (x >> 23) & 0xFFu;
    const uint32_t mant = x & 0x007FFFFFu;
    if (exp == 0xFFu) {
        if (mant != 0) return uint16_t(sign | 0x7E00u | (mant >> 13));  // NaN
        return uint16_t(sign | 0x7C00u);                                // Inf
    }
    const int32_t unbiased = int32_t(exp) - 127;
    if (unbiased > 15) return uint16_t(sign | 0x7C00u);  // Overflow -> Inf
    // 2^-25 is half the smallest subnormal: values above it round up to 0x0001.
    if (unbiased < -25) return uint16_t(sign);           // Underflow -> +/-0
    if (unbiased < -14) {
        // Subnormal half-float
        const uint32_t m = mant | 0x00800000u;
        const uint32_t shift = uint32_t(-14 - unbiased) + 13u;
        const uint32_t half_lsb = uint32_t(1) << (shift - 1u);
        const uint32_t rounded = m + half_lsb - 1u + ((m >> shift) & 1u);
        return uint16_t(sign | (rounded >> shift));
    }
    const uint32_t h_exp = uint32_t(unbiased + 15) << 10;
    const uint32_t rounded = mant + 0x00000FFFu + ((mant >> 13) & 1u);
    if (rounded & 0x00800000u) {
        const uint32_t next_exp = h_exp + 0x0400u;
        if (next_exp >= 0x7C00u) return uint16_t(sign | 0x7C00u);
        return uint16_t(sign | next_exp);
    }
    return uint16_t(sign | h_exp | (rounded >> 13));
#endif
}

// Probes a single F32 uniform writer (wrapping sceGxmSetUniformDataF) against two distinct
// byte-collision-free finite float patterns over 0x00 and 0xFF backgrounds.
// Returns the exact byte offset in [0, ub_bytes) if and only if both calls write verbatim
// contiguous bytes at [off, off + floats * 4) and leave every other byte untouched; else -1.
template <typename WriteFn>
int probe_direct_f32_uniform(size_t ub_bytes, unsigned floats, WriteFn&& write_fn) {
    if (ub_bytes == 0 || floats == 0 || floats > 64) return -1;
    const size_t nbytes = size_t(floats) * 4;
    if (nbytes > ub_bytes) return -1;

    std::vector<uint8_t> buf_a(ub_bytes, 0x00);
    std::vector<uint8_t> buf_b(ub_bytes, 0xFF);
    float pat_a[64];
    float pat_b[64];
    for (unsigned k = 0; k < floats; ++k) {
        // Every byte in both patterns is guaranteed != 0x00 and != 0xFF, and both are finite normal floats.
        const uint32_t ba = 0x3F810101u + (k & 0x3Fu) * 0x00010102u;
        const uint32_t bb = 0x40410203u + (k & 0x3Fu) * 0x00010203u;
        std::memcpy(&pat_a[k], &ba, 4);
        std::memcpy(&pat_b[k], &bb, 4);
    }

    if (!write_fn(buf_a.data(), floats, pat_a)) return -1;
    if (!write_fn(buf_b.data(), floats, pat_b)) return -1;

    size_t first = ub_bytes;
    size_t last = 0;
    for (size_t i = 0; i < ub_bytes; ++i) {
        if (buf_a[i] != 0x00 || buf_b[i] != 0xFF) {
            if (first == ub_bytes) first = i;
            last = i + 1;
        }
    }
    if (first >= ub_bytes || last - first != nbytes) return -1;
    if (std::memcmp(buf_a.data() + first, pat_a, nbytes) != 0) return -1;
    if (std::memcmp(buf_b.data() + first, pat_b, nbytes) != 0) return -1;
    return int(first);
}

// Probes a single F16 uniform writer (wrapping sceGxmSetUniformDataF) against two distinct
// byte-collision-free finite float patterns over 0x00 and 0xFF backgrounds.
// Returns the exact byte offset in [0, ub_bytes) if and only if both calls write bit-identical
// f32_to_f16() bytes at [off, off + floats * 2) and leave every other byte untouched; else -1.
template <typename WriteFn>
int probe_direct_f16_uniform(size_t ub_bytes, unsigned floats, WriteFn&& write_fn) {
    if (ub_bytes == 0 || floats == 0 || floats > 64) return -1;
    const size_t nbytes = size_t(floats) * 2;
    if (nbytes > ub_bytes) return -1;

    std::vector<uint8_t> buf_a(ub_bytes, 0x00);
    std::vector<uint8_t> buf_b(ub_bytes, 0xFF);
    float pat_a[64];
    float pat_b[64];
    uint16_t exp_a[64];
    uint16_t exp_b[64];
    for (unsigned k = 0; k < floats; ++k) {
        pat_a[k] = 1.125f + float(k) * 0.0625f;
        pat_b[k] = -2.375f - float(k) * 0.125f;
        exp_a[k] = f32_to_f16(pat_a[k]);
        exp_b[k] = f32_to_f16(pat_b[k]);
        if ((exp_a[k] & 0xFFu) == 0x00u || (exp_a[k] >> 8) == 0x00u ||
            (exp_b[k] & 0xFFu) == 0xFFu || (exp_b[k] >> 8) == 0xFFu) {
            pat_a[k] += 0.015625f;
            pat_b[k] -= 0.015625f;
            exp_a[k] = f32_to_f16(pat_a[k]);
            exp_b[k] = f32_to_f16(pat_b[k]);
        }
    }

    if (!write_fn(buf_a.data(), floats, pat_a)) return -1;
    if (!write_fn(buf_b.data(), floats, pat_b)) return -1;

    size_t first = ub_bytes;
    size_t last = 0;
    for (size_t i = 0; i < ub_bytes; ++i) {
        if (buf_a[i] != 0x00 || buf_b[i] != 0xFF) {
            if (first == ub_bytes) first = i;
            last = i + 1;
        }
    }
    if (first >= ub_bytes || last - first != nbytes) return -1;
    if (std::memcmp(buf_a.data() + first, exp_a, nbytes) != 0) return -1;
    if (std::memcmp(buf_b.data() + first, exp_b, nbytes) != 0) return -1;
    return int(first);
}

// Sorts verified direct F32 uniform copies by (slot, src_off, dst_off) and merges contiguous
// same-slot runs so adjacent F32 constants copy in a single memcpy.
inline void coalesce_direct_uniforms(std::vector<DirectUniform>& list) {
    if (list.size() < 2) return;
    std::sort(list.begin(), list.end(), [](const DirectUniform& a, const DirectUniform& b) {
        if (a.slot != b.slot) return a.slot < b.slot;
        if (a.src_off != b.src_off) return a.src_off < b.src_off;
        return a.dst_off < b.dst_off;
    });
    size_t out = 0;
    for (size_t i = 1; i < list.size(); ++i) {
        DirectUniform& prev = list[out];
        const DirectUniform& cur = list[i];
        const uint32_t prev_src_end = uint32_t(prev.src_off) + prev.bytes;
        const uint32_t prev_dst_end = uint32_t(prev.dst_off) + prev.bytes;
        const uint32_t merged_bytes = uint32_t(prev.bytes) + cur.bytes;
        if (prev.slot == cur.slot && prev_src_end == cur.src_off && prev_dst_end == cur.dst_off &&
            merged_bytes <= 65535u) {
            prev.bytes = uint16_t(merged_bytes);
        } else {
            list[++out] = cur;
        }
    }
    list.resize(out + 1);
}

// Sorts verified direct F16 uniform conversions by (slot, src_off, dst_off) and merges
// contiguous same-slot runs.
inline void coalesce_direct_f16_uniforms(std::vector<DirectF16Uniform>& list) {
    if (list.size() < 2) return;
    std::sort(list.begin(), list.end(), [](const DirectF16Uniform& a, const DirectF16Uniform& b) {
        if (a.slot != b.slot) return a.slot < b.slot;
        if (a.src_off != b.src_off) return a.src_off < b.src_off;
        return a.dst_off < b.dst_off;
    });
    size_t out = 0;
    for (size_t i = 1; i < list.size(); ++i) {
        DirectF16Uniform& prev = list[out];
        const DirectF16Uniform& cur = list[i];
        const uint32_t prev_src_end = uint32_t(prev.src_off) + uint32_t(prev.floats) * 4u;
        const uint32_t prev_dst_end = uint32_t(prev.dst_off) + uint32_t(prev.floats) * 2u;
        const uint32_t merged_floats = uint32_t(prev.floats) + cur.floats;
        if (prev.slot == cur.slot && prev_src_end == cur.src_off && prev_dst_end == cur.dst_off &&
            merged_floats <= 65535u) {
            prev.floats = uint16_t(merged_floats);
        } else {
            list[++out] = cur;
        }
    }
    list.resize(out + 1);
}

// Computes the minimal sorted list of uncovered byte gaps in [0, ub_bytes) not written by
// direct F32 + F16 uniforms. Empty result means direct writes cover the entire buffer.
inline std::vector<ZeroGap> compute_ub_zero_gaps(size_t ub_bytes, const std::vector<DirectUniform>& f32,
                                                 const std::vector<DirectF16Uniform>& f16) {
    std::vector<ZeroGap> gaps;
    if (ub_bytes == 0 || ub_bytes > 65535u) return gaps;
    std::vector<uint8_t> cov(ub_bytes, 0);
    for (const DirectUniform& du : f32) {
        const size_t end = std::min<size_t>(ub_bytes, size_t(du.dst_off) + du.bytes);
        if (du.dst_off < end) std::memset(cov.data() + du.dst_off, 1, end - du.dst_off);
    }
    for (const DirectF16Uniform& hu : f16) {
        const size_t end = std::min<size_t>(ub_bytes, size_t(hu.dst_off) + size_t(hu.floats) * 2u);
        if (hu.dst_off < end) std::memset(cov.data() + hu.dst_off, 1, end - hu.dst_off);
    }
    size_t i = 0;
    while (i < ub_bytes) {
        if (cov[i]) {
            ++i;
            continue;
        }
        size_t j = i + 1;
        while (j < ub_bytes && !cov[j]) ++j;
        gaps.push_back({uint16_t(i), uint16_t(j - i)});
        i = j;
    }
    return gaps;
}

// One step of a program's uniform pack recipe: the default uniform buffer written in one pass, front to back.
struct PackOp {
    enum Kind : uint8_t { Zero, F32, F16 };
    uint16_t dst_off = 0;
    uint16_t src_off = 0;  // F32 and F16: in the constant slot
    uint16_t count = 0;    // Zero and F32: bytes; F16: floats
    uint8_t slot = 0;      // F32 and F16
    uint8_t kind = Zero;
};

// The recipe for a buffer of ub_bytes written by the direct F32 and F16 uniforms and zeroed in the gaps between
// them: their steps sorted by where they write. Empty when they overlap or don't tile [0, ub_bytes) exactly, as
// the general pack then handles it. need[slot] gets the bytes the recipe reads from each slot (its F32 and F16
// sources' ends), so a pack whose slots hold at least that much needs no per-step bounds checks.
inline std::vector<PackOp> build_pack_recipe(size_t ub_bytes, const std::vector<DirectUniform>& f32,
                                             const std::vector<DirectF16Uniform>& f16,
                                             const std::vector<ZeroGap>& gaps, uint32_t* need, size_t need_slots) {
    std::vector<PackOp> ops;
    for (size_t i = 0; i < need_slots; ++i) need[i] = 0;
    if (ub_bytes == 0 || ub_bytes > 65535u) return ops;
    for (const ZeroGap& g : gaps) ops.push_back({g.off, 0, g.bytes, 0, PackOp::Zero});
    for (const DirectUniform& d : f32) {
        if (d.slot >= need_slots) return {};
        ops.push_back({d.dst_off, d.src_off, d.bytes, d.slot, PackOp::F32});
        need[d.slot] = std::max<uint32_t>(need[d.slot], uint32_t(d.src_off) + d.bytes);
    }
    for (const DirectF16Uniform& h : f16) {
        if (h.slot >= need_slots) return {};
        ops.push_back({h.dst_off, h.src_off, h.floats, h.slot, PackOp::F16});
        need[h.slot] = std::max<uint32_t>(need[h.slot], uint32_t(h.src_off) + uint32_t(h.floats) * 4u);
    }
    std::sort(ops.begin(), ops.end(), [](const PackOp& a, const PackOp& b) { return a.dst_off < b.dst_off; });
    size_t at = 0;
    for (const PackOp& o : ops) {
        const size_t bytes = o.kind == PackOp::F16 ? size_t(o.count) * 2u : size_t(o.count);
        if (o.dst_off != at || bytes == 0) {
            for (size_t i = 0; i < need_slots; ++i) need[i] = 0;
            return {};
        }
        at += bytes;
    }
    if (at != ub_bytes) {
        for (size_t i = 0; i < need_slots; ++i) need[i] = 0;
        return {};
    }
    return ops;
}

// Writes a buffer by its recipe. src[slot] is the slot's bytes; the caller has checked each holds need[slot].
// The bytes are the general pack's: zeros in the gaps, F32 copied, F16 converted by f32_to_f16. `uncached`: dst is
// the GPU's uncached memory, where one memcpy per step (its burst stores) beats 16-byte pieces; into cached memory
// the pieces save a call per step.
inline void pack_by_recipe(uint8_t* dst, const PackOp* ops, size_t n, const uint8_t* const* src, bool uncached = false) {
    for (size_t i = 0; i < n; ++i) {
        const PackOp& o = ops[i];
        uint8_t* d = dst + o.dst_off;
        if (o.kind == PackOp::F32) {
            const uint8_t* s = src[o.slot] + o.src_off;
            if (uncached) {
                std::memcpy(d, s, o.count);
                continue;
            }
            size_t k = 0;
            for (; k + 16 <= o.count; k += 16) std::memcpy(d + k, s + k, 16);
            for (; k < o.count; k += 4) std::memcpy(d + k, s + k, 4);
        } else if (o.kind == PackOp::F16) {
            const uint8_t* s = src[o.slot] + o.src_off;
            for (unsigned k = 0; k < o.count; ++k) {
                float f;
                std::memcpy(&f, s + size_t(k) * 4, 4);
                const uint16_t h = f32_to_f16(f);
                std::memcpy(d + size_t(k) * 2, &h, 2);
            }
        } else {
            std::memset(d, 0, o.count);
        }
    }
}

// Per-stage bound default uniform buffer identity within an active GXM scene.
// Cleared on begin_scene(), clear(), and whenever sceGxmSet*Program changes the bound program.
// When matches() returns true, the previously reserved default uniform buffer for the bound
// program is already live in GXM's scene ring with identical contents, so reservation and copy
// can be skipped completely.
struct BoundUbState {
    static constexpr uint8_t kMaxTrackedSlots = 4;
    uint64_t prog_serial = 0;
    uint8_t slot_count = 0;
    uint64_t keys[kMaxTrackedSlots]{};

    void clear() {
        prog_serial = 0;
        slot_count = 0;
    }

    bool matches1(uint64_t serial, uint64_t key0) const {
        return prog_serial == serial && slot_count == 1 && keys[0] == key0;
    }

    void set1(uint64_t serial, uint64_t key0) {
        prog_serial = serial;
        slot_count = 1;
        keys[0] = key0;
    }

    bool matches(uint64_t serial, const uint64_t* cur_keys, uint8_t n) const {
        if (prog_serial != serial || slot_count != n) return false;
        for (uint8_t i = 0; i < n; ++i) {
            if (keys[i] != cur_keys[i]) return false;
        }
        return true;
    }

    void set(uint64_t serial, const uint64_t* cur_keys, uint8_t n) {
        if (n > kMaxTrackedSlots) {
            clear();
            return;
        }
        prog_serial = serial;
        slot_count = n;
        for (uint8_t i = 0; i < n; ++i) keys[i] = cur_keys[i];
    }
};

}  // namespace radical::gfx::gxm
