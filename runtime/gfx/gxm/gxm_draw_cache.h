// Portable per-scene draw-stage state cache for PS Vita sceGxm.
// Kept free of Vita SDK headers so host unit tests can verify fragment-program fast-path,
// texture/sampler dirty-mask fast-skip, stencil-aware raster fast-path, and every
// invalidation transition directly.
#pragma once

#include <cstdint>

#include "gfx/device.h"

namespace radical::gfx::gxm {

// Pack the 7-byte BlendState into a single 64-bit key (identical bit layout to fragment_program).
inline uint64_t pack_blend_key(const BlendState& b) {
    return uint64_t(b.src) | (uint64_t(b.dst) << 8) | (uint64_t(b.src_alpha) << 16) |
           (uint64_t(b.dst_alpha) << 24) | (uint64_t(b.op) << 32) | (uint64_t(b.op_alpha) << 40) |
           (uint64_t(b.write_mask) << 48);
}

// Packed 96-bit representation of StencilState (disabled states normalize to all zeros).
struct StencilKey {
    uint32_t hdr = 0;
    uint64_t faces = 0;

    bool operator==(const StencilKey& o) const { return hdr == o.hdr && faces == o.faces; }
    bool operator!=(const StencilKey& o) const { return !(*this == o); }
};

inline StencilKey pack_stencil_key(const StencilState& s) {
    if (!s.enabled) return {};
    StencilKey k;
    k.hdr = 1u | (uint32_t(s.ref) << 8) | (uint32_t(s.read_mask) << 16) | (uint32_t(s.write_mask) << 24);
    k.faces = uint64_t(s.front.comp) | (uint64_t(s.front.pass) << 8) | (uint64_t(s.front.fail) << 16) |
              (uint64_t(s.front.zfail) << 24) | (uint64_t(s.back.comp) << 32) | (uint64_t(s.back.pass) << 40) |
              (uint64_t(s.back.fail) << 48) | (uint64_t(s.back.zfail) << 56);
    return k;
}

// Collision-free 64-bit encoding of up to 4 sampler bindings (unit, slot, sampler_slot),
// sorted by hardware texture unit. Returns 0 when empty, >4 samplers, duplicate units, or
// any index >= 16, in which case callers fall back to exact program-pointer matching.
template <typename SamplerT>
inline uint64_t pack_tex_layout_sig(const SamplerT* samplers, size_t count) {
    if (count == 0 || count > 4) return 0;
    uint16_t items[4]{};
    uint32_t seen_units = 0;
    for (size_t i = 0; i < count; ++i) {
        const unsigned u = samplers[i].unit;
        const int sl = samplers[i].slot;
        const int ssl = samplers[i].sampler_slot;
        if (u >= 16u || sl < 0 || sl >= 16 || ssl < 0 || ssl >= 16) return 0;
        const uint32_t ubit = 1u << u;
        if (seen_units & ubit) return 0;
        seen_units |= ubit;
        items[i] = uint16_t(0x8000u | (u << 8) | (unsigned(sl) << 4) | unsigned(ssl));
    }
    // Insertion sort ascending by encoded value (ordered by unit in bits [11:8]).
    for (size_t i = 1; i < count; ++i) {
        const uint16_t v = items[i];
        size_t j = i;
        while (j > 0 && items[j - 1] > v) {
            items[j] = items[j - 1];
            --j;
        }
        items[j] = v;
    }
    uint64_t sig = 0;
    for (size_t i = 0; i < count; ++i) sig |= uint64_t(items[i]) << (i * 16u);
    return sig;
}

// Normalizes a packed sampler key (filter | (wrap_u << 8) | (wrap_v << 16)) to the effective
// GXM hardware sampler state for a texture, so hardware-equivalent sampler differences (e.g.
// Repeat vs Clamp on a linear-strided/NPOT/cube texture, Trilinear vs Bilinear on a 1-mip
// texture, or Linear vs Point on paletted/depth textures) avoid redundant descriptor writes
// and sceGxmSet*Texture calls.
inline uint32_t effective_gxm_sampler_key(uint32_t raw_key, bool force_point, bool allow_wrap, bool has_mips) {
    uint32_t filter = raw_key & 0xFFu;
    uint32_t wu = (raw_key >> 8) & 0xFFu;
    uint32_t wv = (raw_key >> 16) & 0xFFu;
    if (force_point) {
        filter = (has_mips && filter == uint32_t(Filter::Trilinear)) ? uint32_t(Filter::Trilinear)
                                                                     : uint32_t(Filter::Point);
    } else if (filter == uint32_t(Filter::Trilinear) && !has_mips) {
        filter = uint32_t(Filter::Bilinear);
    } else if (filter == uint32_t(Filter::CompareBilinear)) {
        filter = uint32_t(Filter::Bilinear);
    }
    if (!allow_wrap) {
        wu = uint32_t(Wrap::Clamp);
        wv = uint32_t(Wrap::Clamp);
    }
    return filter | (wu << 8) | (wv << 16);
}

// Per-scene fast-path cache for GxmDevice::draw() non-uniform stages:
//   1. Bound vertex-program fast-path cache: remembers the last bound (vs, VpCache::Entry*,
//      cache_version) so consecutive draws sharing a vertex layout skip vertex_program() and
//      state_cache_.vp comparison inline.
//   2. Fragment-program + draw_blend resolution cache: skips draw_blend(), fragment_program(),
//      and hardware FP rebind when (ps, vs, raw_blend_key, fp_epoch) match the last bound FP.
//   3. Texture/sampler stage dirty-mask fast-skip: skips the per-program sampler binding loop
//      when the same program (or another program with an identical collision-free sampler layout
//      signature) has no dirty texture or sampler slots since its last validated draw in this scene.
//   4. Stencil-aware raster state fast-path key: covers both non-stencil and stencil-enabled
//      draws (encoding stencil.enabled in raster_key bit 23 and matching StencilKey when set).
//
// Invalidation contract:
//   - reset_scene() must be called on init, begin_scene(), scene_quad(), clear(), and any
//     direct sceGxmSet* outside draw().
//   - on_texture_bound(stage, slot) must be called whenever textures_[stage][slot] changes.
//   - on_sampler_bound(stage, slot) must be called whenever sampler_keys_[stage][slot] changes.
//   - invalidate_textures_stage(stage) must be called whenever a bound texture's GXM descriptor
//     or memory is mutated/retired/forgotten (rename upload, mipmap count update, forget()).
//   - on_program_released(prog) must be called in release_program() before freeing `prog` so
//     cached program pointers cannot alias a newly allocated GxmProgram at the same address.
struct DrawStageCache {
    static constexpr uint32_t kAllSlotsMask = ~uint32_t(0);

    // 1. Bound vertex-program fast-path cache.
    const void* vp_vs = nullptr;
    const void* vp_entry = nullptr;
    uint32_t vp_cache_ver = 0;

    // 2. Bound fragment-program + effective draw_blend fast-path cache.
    const void* fp_ps = nullptr;
    const void* fp_vs = nullptr;
    uint64_t fp_raw_blend_key = 0;
    uint64_t fp_epoch = 0;
    BlendState fp_effective_blend{};

    // 3. Per-stage validated texture/sampler program, layout signature & dirty slot masks.
    const void* tex_prog[2] = {nullptr, nullptr};
    uint64_t tex_sig[2] = {0, 0};
    uint32_t tex_dirty[2] = {kAllSlotsMask, kAllSlotsMask};
    uint32_t smp_dirty[2] = {kAllSlotsMask, kAllSlotsMask};

    // 4. Stencil-aware raster fast-path key.
    bool raster_valid = false;
    uint32_t raster_key = 0;
    uint32_t bias_f_bits = 0;
    uint32_t bias_u_bits = 0;
    StencilKey stencil_key{};

    void reset_scene() {
        vp_vs = nullptr;
        vp_entry = nullptr;
        vp_cache_ver = 0;
        fp_ps = nullptr;
        fp_vs = nullptr;
        fp_raw_blend_key = 0;
        fp_epoch = 0;
        tex_prog[0] = tex_prog[1] = nullptr;
        tex_sig[0] = tex_sig[1] = 0;
        tex_dirty[0] = tex_dirty[1] = kAllSlotsMask;
        smp_dirty[0] = smp_dirty[1] = kAllSlotsMask;
        raster_valid = false;
        raster_key = 0;
        bias_f_bits = 0;
        bias_u_bits = 0;
        stencil_key = {};
    }

    // --- Vertex program fast-path ---
    const void* bound_vp_entry(const void* vs, uint32_t cache_ver) const {
        return (vp_vs == vs && vs != nullptr && vp_entry != nullptr && vp_cache_ver == cache_ver) ? vp_entry : nullptr;
    }

    void record_vp(const void* vs, const void* entry, uint32_t cache_ver) {
        vp_vs = vs;
        vp_entry = entry;
        vp_cache_ver = cache_ver;
    }

    void invalidate_vp() {
        vp_vs = nullptr;
        vp_entry = nullptr;
        vp_cache_ver = 0;
    }

    // --- Fragment program fast-path ---
    bool match_fp(const void* ps, const void* vs, uint64_t raw_blend_key, uint64_t epoch) const {
        return fp_ps != nullptr && fp_ps == ps && fp_vs == vs && fp_raw_blend_key == raw_blend_key &&
               fp_epoch == epoch;
    }

    void record_fp(const void* ps, const void* vs, uint64_t raw_blend_key, uint64_t epoch,
                   const BlendState& effective_blend) {
        fp_ps = ps;
        fp_vs = vs;
        fp_raw_blend_key = raw_blend_key;
        fp_epoch = epoch;
        fp_effective_blend = effective_blend;
    }

    void invalidate_fp() {
        fp_ps = nullptr;
        fp_vs = nullptr;
    }

    // --- Texture/sampler dirty-mask fast-skip ---
    void on_texture_bound(int stage, int slot) {
        if (unsigned(stage) < 2u && unsigned(slot) < 32u) tex_dirty[stage] |= (1u << unsigned(slot));
    }

    void on_sampler_bound(int stage, int slot) {
        if (unsigned(stage) < 2u && unsigned(slot) < 32u) smp_dirty[stage] |= (1u << unsigned(slot));
    }

    void invalidate_textures_stage(int stage) {
        if (unsigned(stage) < 2u) {
            tex_prog[stage] = nullptr;
            tex_sig[stage] = 0;
            tex_dirty[stage] = kAllSlotsMask;
            smp_dirty[stage] = kAllSlotsMask;
        }
    }

    bool textures_unchanged(int stage, const void* prog, uint32_t used_tex_mask, uint32_t used_smp_mask) const {
        return tex_prog[stage] == prog && prog != nullptr && (tex_dirty[stage] & used_tex_mask) == 0u &&
               (smp_dirty[stage] & used_smp_mask) == 0u;
    }

    bool textures_unchanged_sig(int stage, const void* prog, uint64_t sig, uint32_t used_tex_mask,
                                uint32_t used_smp_mask) const {
        const bool layout_ok = (prog != nullptr && tex_prog[stage] == prog) || (sig != 0u && tex_sig[stage] == sig);
        return layout_ok && (tex_dirty[stage] & used_tex_mask) == 0u && (smp_dirty[stage] & used_smp_mask) == 0u;
    }

    void mark_textures_clean(int stage, const void* prog, uint32_t used_tex_mask, uint32_t used_smp_mask,
                             uint64_t sig = 0u) {
        tex_prog[stage] = prog;
        tex_sig[stage] = sig;
        tex_dirty[stage] &= ~used_tex_mask;
        smp_dirty[stage] &= ~used_smp_mask;
    }

    void clear_textures_program(int stage) {
        if (unsigned(stage) < 2u) {
            tex_prog[stage] = nullptr;
            tex_sig[stage] = 0;
        }
    }

    // --- Stencil-aware raster fast-path ---
    bool match_raster(uint32_t rkey, uint32_t bf_bits, uint32_t bu_bits, const StencilState& stencil) const {
        if (!raster_valid || raster_key != rkey || bias_f_bits != bf_bits || bias_u_bits != bu_bits) return false;
        if (!stencil.enabled) return true;
        return stencil_key == pack_stencil_key(stencil);
    }

    void record_raster(uint32_t rkey, uint32_t bf_bits, uint32_t bu_bits, const StencilState& stencil) {
        raster_key = rkey;
        bias_f_bits = bf_bits;
        bias_u_bits = bu_bits;
        stencil_key = pack_stencil_key(stencil);
        raster_valid = true;
    }

    // --- Program retirement ---
    void on_program_released(const void* prog) {
        if (vp_vs == prog) invalidate_vp();
        if (fp_ps == prog || fp_vs == prog) invalidate_fp();
        if (tex_prog[0] == prog) invalidate_textures_stage(0);
        if (tex_prog[1] == prog) invalidate_textures_stage(1);
    }
};

// True when a draw supplies an explicit GPU skin palette in vertex secondary buffer slot 0.
inline bool draw_has_vertex_skin_buffer(const DrawCall& c) {
    for (const UniformBufferBinding* b = c.uniform_buffers; b; b = b->next) {
        if (b->stage == Stage::Vertex && b->slot == 0) return true;
    }
    return false;
}

// Selects the attached rigid-only companion vertex program when a draw has no vertex skin palette.
template <typename ProgramT>
inline ProgramT* select_draw_vertex_program(ProgramT* vs, const DrawCall& c) {
    if (vs && vs->rigid_vs && !draw_has_vertex_skin_buffer(c)) {
        return static_cast<ProgramT*>(vs->rigid_vs.get());
    }
    return vs;
}

}  // namespace radical::gfx::gxm
