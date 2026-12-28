// Portable helper structures for PS Vita sceGxm uniform buffer packing and per-scene
// bound default uniform buffer tracking.
// Kept free of Vita SDK headers so host unit tests can verify F32/F16 layout probing,
// coalescing, zero-gap computation, and bound-UB skip invalidation directly.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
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

// At draw-plan construction, intersect Unity's writes with the source ranges
// consumed by the compiled pair. Offsets here are in the original F32 buffers,
// even for half-precision destinations. Keep aliases and partial overlaps.
template <class Program>
bool reads_constant_range(const Program& p, int slot, uint32_t offset, uint32_t bytes, const Program* paired_vs) {
    const auto overlaps = [&](uint32_t start, uint64_t size) {
        return start < uint64_t(offset) + bytes && offset < start + size;
    };
    for (const auto& u : p.direct_uniforms)
        if (u.slot == slot && overlaps(u.src_off, u.bytes)) return true;
    for (const auto& u : p.direct_f16_uniforms)
        if (u.slot == slot && overlaps(u.src_off, 4u * u.floats)) return true;
    for (const auto& u : p.fallback_uniforms) {
        if (u.slot != slot) continue;
        // Narrow arrays start each element on a new 16-byte register.
        if (u.offset < 0 || !u.elements || overlaps(u.offset, 16ull * (u.elements - 1) + 4ull * u.floats))
            return true;
    }
    for (const auto& c : p.camera_copies)
        if (c.slot == uint32_t(slot) && overlaps(c.src, c.bytes)) return true;
    // Vertex uniforms missing from the VS layout can read this fragment
    // slot. Keep the entire slot until draw() resolves their packing.
    if (paired_vs && !paired_vs->cross_uniforms.empty()) {
        for (const auto& c : p.constants) {
            if (c.slot != slot) continue;
            for (const auto& u : paired_vs->cross_uniforms)
                if (u.name == c.name) return true;
        }
    }
    return false;
}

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
// direct F32 + F16 uniforms across one or two stages (e.g. vertex own + cross-stage uniforms).
// Empty result means direct writes cover the entire buffer.
inline std::vector<ZeroGap> compute_ub_zero_gaps(size_t ub_bytes,
                                                 const std::vector<DirectUniform>& f32_a,
                                                 const std::vector<DirectF16Uniform>& f16_a,
                                                 const std::vector<DirectUniform>& f32_b,
                                                 const std::vector<DirectF16Uniform>& f16_b) {
    std::vector<ZeroGap> gaps;
    if (ub_bytes == 0 || ub_bytes > 65535u) return gaps;
    std::vector<uint8_t> cov(ub_bytes, 0);
    auto mark = [&](const std::vector<DirectUniform>& f32, const std::vector<DirectF16Uniform>& f16) {
        for (const DirectUniform& du : f32) {
            const size_t end = std::min<size_t>(ub_bytes, size_t(du.dst_off) + du.bytes);
            if (du.dst_off < end) std::memset(cov.data() + du.dst_off, 1, end - du.dst_off);
        }
        for (const DirectF16Uniform& hu : f16) {
            const size_t end = std::min<size_t>(ub_bytes, size_t(hu.dst_off) + size_t(hu.floats) * 2u);
            if (hu.dst_off < end) std::memset(cov.data() + hu.dst_off, 1, end - hu.dst_off);
        }
    };
    mark(f32_a, f16_a);
    mark(f32_b, f16_b);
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

inline std::vector<ZeroGap> compute_ub_zero_gaps(size_t ub_bytes, const std::vector<DirectUniform>& f32,
                                                 const std::vector<DirectF16Uniform>& f16) {
    static const std::vector<DirectUniform> kNoF32;
    static const std::vector<DirectF16Uniform> kNoF16;
    return compute_ub_zero_gaps(ub_bytes, f32, f16, kNoF32, kNoF16);
}

// True when direct F32 uniform copies are coarse enough (>= 16 B, 4-byte aligned dst_off, <= 8 pieces)
// to stream directly into uncached GPU uniform memory without staging through an L1 stack buffer.
inline bool direct_uniforms_uncached_ok(const std::vector<DirectUniform>& f32_a,
                                        const std::vector<DirectUniform>& f32_b = {}) {
    if (f32_a.size() + f32_b.size() > 8) return false;
    for (const DirectUniform& du : f32_a) {
        if (du.bytes < 16 || (du.dst_off & 3) != 0) return false;
    }
    for (const DirectUniform& du : f32_b) {
        if (du.bytes < 16 || (du.dst_off & 3) != 0) return false;
    }
    return true;
}

template <typename SlotT>
inline bool direct_uniforms_all_fit(const std::vector<DirectUniform>& f32,
                                    const std::vector<DirectF16Uniform>& f16, const SlotT* slots) {
    for (const DirectUniform& du : f32) {
        if (slots[du.slot].size() < size_t(du.src_off) + du.bytes) return false;
    }
    for (const DirectF16Uniform& hu : f16) {
        if (slots[hu.slot].size() < size_t(hu.src_off) + size_t(hu.floats) * 4u) return false;
    }
    return true;
}

// The common uncached layout contains only complete, contiguous F32 writes.
// If any source is short the caller must repack the entire destination with
// zero fill and clipped copies, including any prefix already written.
template <typename SlotT>
inline bool stream_direct_f32(uint8_t* dst, const std::vector<DirectUniform>& list, const SlotT* slots) {
    for (const DirectUniform& du : list) {
        const SlotT& slot = slots[du.slot];
        if (slot.size() < size_t(du.src_off) + du.bytes) return false;
        // Keep the common vector and matrix copies visible to the compiler as fixed sizes.
        const uint8_t* src = slot.data() + du.src_off;
        uint8_t* out = dst + du.dst_off;
        if (du.bytes == 16) std::memcpy(out, src, 16);
        else if (du.bytes == 64) std::memcpy(out, src, 64);
        else if (du.bytes == 32) std::memcpy(out, src, 32);
        else if (du.bytes == 48) std::memcpy(out, src, 48);
        else std::memcpy(out, src, du.bytes);
    }
    return true;
}

template <typename SlotT>
inline void copy_direct_f32_uniforms(uint8_t* dst, const std::vector<DirectUniform>& list, const SlotT* slots) {
    for (const DirectUniform& du : list) {
        const SlotT& slot = slots[du.slot];
        const size_t bsz = slot.size();
        if (du.src_off < bsz) {
            const size_t avail = (bsz - du.src_off) & ~size_t(3);
            const size_t n = avail < du.bytes ? avail : du.bytes;
            if (n) std::memcpy(dst + du.dst_off, slot.data() + du.src_off, n);
        }
    }
}

template <typename SlotT>
inline void copy_direct_f16_uniforms(uint8_t* dst, const std::vector<DirectF16Uniform>& list, const SlotT* slots) {
    for (const DirectF16Uniform& hu : list) {
        const SlotT& slot = slots[hu.slot];
        const size_t bsz = slot.size();
        if (hu.src_off < bsz) {
            const unsigned avail_f = unsigned((bsz - hu.src_off) / 4);
            const unsigned n = avail_f < hu.floats ? avail_f : hu.floats;
            const uint8_t* src_b = slot.data() + hu.src_off;
            uint8_t* dst_b = dst + hu.dst_off;
            for (unsigned k = 0; k < n; ++k) {
                float fv;
                std::memcpy(&fv, src_b + size_t(k) * 4, 4);
                const uint16_t hv = f32_to_f16(fv);
                std::memcpy(dst_b + size_t(k) * 2, &hv, 2);
            }
        }
    }
}

// Coalesced direct-copy layout for a vertex program's cross-stage uniforms resolved against one
// paired fragment program (`ps_serial`). Reads fragment-stage constant slots (`constants_[1]`)
// directly inside `fill_buf` (or straight to uncached GPU UB when `ub_direct_uncached_ok`).
struct CrossUniformLayout {
    static constexpr uint8_t kMaxSlots = 16;
    uint64_t ps_serial = 0;
    std::vector<DirectUniform> direct_uniforms;
    std::vector<DirectF16Uniform> direct_f16_uniforms;
    std::vector<ZeroGap> zero_gaps;
    uint32_t frag_slot_mask = 0;
    uint8_t frag_used_slots[kMaxSlots]{};
    uint8_t frag_used_slot_count = 0;
    bool ub_use_zero_gaps = false;
    bool ub_direct_uncached_ok = false;

    void finalize(size_t ub_bytes, const std::vector<DirectUniform>& vs_f32,
                  const std::vector<DirectF16Uniform>& vs_f16, bool any_fallback) {
        coalesce_direct_uniforms(direct_uniforms);
        coalesce_direct_f16_uniforms(direct_f16_uniforms);
        frag_used_slot_count = 0;
        for (uint32_t m = frag_slot_mask; m != 0; m &= (m - 1u)) {
            const uint8_t s = uint8_t(__builtin_ctz(m));
            if (s < kMaxSlots) frag_used_slots[frag_used_slot_count++] = s;
        }
        ub_use_zero_gaps = !any_fallback && ub_bytes > 0 && ub_bytes <= 65535u;
        zero_gaps.clear();
        if (ub_use_zero_gaps) {
            zero_gaps = compute_ub_zero_gaps(ub_bytes, vs_f32, vs_f16, direct_uniforms, direct_f16_uniforms);
        }
        ub_direct_uncached_ok = ub_use_zero_gaps && zero_gaps.empty() && vs_f16.empty() &&
                                direct_f16_uniforms.empty() && direct_uniforms_uncached_ok(vs_f32, direct_uniforms);
    }
};

// Per-stage bound default uniform buffer identity within an active GXM scene.
// Cleared on begin_scene(), clear(), and whenever sceGxmSet*Program changes the bound program.
// When matches() returns true, the previously reserved default uniform buffer for the bound
// program is already live in GXM's scene ring with identical contents, so reservation and copy
// can be skipped completely. Kept compact (<= 96 B) so state_cache_ stays hot in Cortex-A9 L1D.
struct BoundUbState {
    static constexpr uint8_t kMaxTrackedSlots = 8;
    uint64_t prog_serial = 0;
    uint64_t aux_serial = 0;
    uint8_t slot_count = 0;
    uint64_t keys[kMaxTrackedSlots]{};

    void clear() {
        prog_serial = 0;
        aux_serial = 0;
        slot_count = 0;
    }

    bool matches1(uint64_t serial, uint64_t key0) const {
        return prog_serial == serial && aux_serial == 0 && slot_count == 1 && keys[0] == key0;
    }

    void set1(uint64_t serial, uint64_t key0) {
        prog_serial = serial;
        aux_serial = 0;
        slot_count = 1;
        keys[0] = key0;
    }

    bool matches(uint64_t serial, const uint64_t* cur_keys, uint8_t n, uint64_t aux = 0) const {
        if (prog_serial != serial || aux_serial != aux || slot_count != n) return false;
        for (uint8_t i = 0; i < n; ++i) {
            if (keys[i] != cur_keys[i]) return false;
        }
        return true;
    }

    void set(uint64_t serial, const uint64_t* cur_keys, uint8_t n, uint64_t aux = 0) {
        if (n > kMaxTrackedSlots) {
            clear();
            return;
        }
        prog_serial = serial;
        aux_serial = aux;
        slot_count = n;
        for (uint8_t i = 0; i < n; ++i) keys[i] = cur_keys[i];
    }
};
static_assert(sizeof(BoundUbState) <= 96, "Keep BoundUbState compact for Cortex-A9 L1D");

// Cached packed default uniform buffers (32-entry ring) for programs whose layout needs
// zero-gap fills, F16 conversion, or multi-piece copies so alternating materials with
// unchanged constant slots copy into GPU uniform memory in a single memcpy.
// On a cache miss, `pack_into_slot()` packs directly into the cached slot buffer (`dst_cached`),
// avoiding an extra intermediate stack_buf staging copy before copying to uncached GPU memory.
struct UbPackCache {
    static constexpr uint8_t kCap = 32;
    static_assert((kCap & (kCap - 1u)) == 0, "UbPackCache::kCap must be a power of two");
    struct Entry {
        bool valid = false;
        uint8_t slot_count = 0;
        uint64_t keys[BoundUbState::kMaxTrackedSlots]{};
    };
    Entry entries[kCap]{};
    // One bit per ring slot. A collision only adds a full key comparison.
    static_assert(kCap == 32);
    uint32_t candidates[kCap]{};

    static uint8_t bucket(const uint64_t* keys, uint8_t n) {
        uint32_t h = n;
        for (uint8_t i = 0; i < n; ++i)
            h = h * 33u + uint32_t(keys[i]) + uint32_t(keys[i] >> 32);
        return uint8_t((h * 2654435761u) >> 27);
    }

    uint8_t last = 0;
    uint8_t next = 0;
    uint16_t stride = 0;
    std::vector<uint8_t> bytes;  // kCap * stride

    void init(size_t ub_bytes) {
        stride = uint16_t(ub_bytes);
        bytes.resize(size_t(kCap) * ub_bytes);
        clear();
    }

    void clear() {
        std::memset(candidates, 0, sizeof candidates);
        for (Entry& e : entries) {
            e.valid = false;
            e.slot_count = 0;
        }
        last = 0;
        next = 0;
    }

    const uint8_t* find(const uint64_t* cur_keys, uint8_t nslots) {
        if (nslots > BoundUbState::kMaxTrackedSlots || stride == 0) return nullptr;
        auto match_entry = [&](const Entry& e) -> bool {
            if (!e.valid || e.slot_count != nslots) return false;
            for (uint8_t i = 0; i < nslots; ++i) {
                if (e.keys[i] != cur_keys[i]) return false;
            }
            return true;
        };
        if (match_entry(entries[last])) {
            return bytes.data() + size_t(last) * stride;
        }
        uint32_t mask = candidates[bucket(cur_keys, nslots)] & ~(1u << last);
        while (mask) {
            const uint8_t idx = uint8_t(__builtin_ctz(mask));
            mask &= mask - 1u;
            if (match_entry(entries[idx])) {
                last = idx;
                return bytes.data() + size_t(idx) * stride;
            }
        }
        return nullptr;
    }

    template <typename FillFn>
    const uint8_t* pack_into_slot(const uint64_t* cur_keys, uint8_t nslots, FillFn&& fill_fn) {
        if (nslots > BoundUbState::kMaxTrackedSlots || stride == 0) return nullptr;
        uint8_t slot_idx = next;
        if (slot_idx == last && entries[slot_idx].valid) {
            slot_idx = uint8_t((slot_idx + 1u) & (kCap - 1u));
        }
        Entry& e = entries[slot_idx];
        const uint32_t bit = 1u << slot_idx;
        if (e.valid) {
            candidates[bucket(e.keys, e.slot_count)] &= ~bit;
            e.valid = false;
            e.slot_count = 0;
        }
        uint8_t* dst_cached = bytes.data() + size_t(slot_idx) * stride;
        if constexpr (std::is_same_v<decltype(fill_fn(dst_cached)), bool>) {
            if (!fill_fn(dst_cached)) return nullptr;
        } else {
            fill_fn(dst_cached);
        }
        next = uint8_t((slot_idx + 1u) & (kCap - 1u));
        last = slot_idx;
        candidates[bucket(cur_keys, nslots)] |= bit;
        e.slot_count = nslots;
        for (uint8_t i = 0; i < nslots; ++i) e.keys[i] = cur_keys[i];
        e.valid = true;
        return dst_cached;
    }
};

}  // namespace radical::gfx::gxm
