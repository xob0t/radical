// Exact cache keys for D3D11 pipeline state objects (blend, rasterizer, depth-stencil).
// Kept free of D3D11 headers so host unit tests can verify collision freedom and canonicalization directly.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#include "gfx/device.h"

namespace radical::gfx::d3d11 {

// Exact cache key for D3D11_BLEND_DESC: all seven uint8_t fields occupy disjoint 8-bit lanes (56 of 64 bits).
inline uint64_t blend_state_key(const BlendState& b) {
    return uint64_t(b.src) | (uint64_t(b.dst) << 8) | (uint64_t(b.src_alpha) << 16) |
           (uint64_t(b.dst_alpha) << 24) | (uint64_t(b.op) << 32) | (uint64_t(b.op_alpha) << 40) |
           (uint64_t(b.write_mask) << 48);
}

// Exact cache key for D3D11_RASTERIZER_DESC. Every field is canonicalized to the value passed to
// CreateRasterizerState (cull mode 0/1/2, clamped int32 depth bias, -0.0f -> +0.0f finite slope bias) so two
// PipelineStates share a key if and only if they produce the same D3D11_RASTERIZER_DESC.
struct RasterKey {
    uint8_t cull = 2;  // 0: None, 1: Front, 2: Back
    bool front_ccw = false;
    bool depth_clip = true;
    bool scissor = false;
    int32_t depth_bias = 0;
    uint32_t slope_bias_bits = 0;

    static RasterKey from(const PipelineState& st) {
        RasterKey k;
        k.cull = st.cull == 0 ? 0 : st.cull == 1 ? 1 : 2;
        k.front_ccw = st.front_ccw;
        k.depth_clip = st.depth_clip;
        k.scissor = st.scissor;
        if (std::isfinite(st.offset_units)) {
            const double d = double(st.offset_units);
            if (d <= double(std::numeric_limits<int32_t>::min()))
                k.depth_bias = std::numeric_limits<int32_t>::min();
            else if (d >= double(std::numeric_limits<int32_t>::max()))
                k.depth_bias = std::numeric_limits<int32_t>::max();
            else
                k.depth_bias = int32_t(d);
        } else {
            k.depth_bias = 0;
        }
        const float slope = (std::isfinite(st.offset_factor) && st.offset_factor != 0.0f) ? st.offset_factor : 0.0f;
        std::memcpy(&k.slope_bias_bits, &slope, sizeof(slope));
        return k;
    }

    float slope_bias() const {
        float slope = 0.0f;
        std::memcpy(&slope, &slope_bias_bits, sizeof(slope));
        return slope;
    }

    bool operator==(const RasterKey& o) const {
        return cull == o.cull && front_ccw == o.front_ccw && depth_clip == o.depth_clip && scissor == o.scissor &&
               depth_bias == o.depth_bias && slope_bias_bits == o.slope_bias_bits;
    }
};

struct RasterKeyHash {
    size_t operator()(const RasterKey& k) const noexcept {
        const uint64_t flags = uint64_t(k.cull) | (uint64_t(k.front_ccw) << 2) | (uint64_t(k.depth_clip) << 3) |
                               (uint64_t(k.scissor) << 4);
        uint64_t h = 14695981039346656037ull;
        h = (h ^ flags) * 1099511628211ull;
        h = (h ^ uint64_t(uint32_t(k.depth_bias))) * 1099511628211ull;
        h = (h ^ uint64_t(k.slope_bias_bits)) * 1099511628211ull;
        return size_t(h ^ (h >> 32));
    }
};

// Canonicalize ShaderLab CompareFunction / StencilOp to the exact domains compare_func() and stencil_op() distinguish
// so out-of-range uint8_t values cannot alias valid enum values via bitmasking.
inline uint8_t canonical_compare(uint8_t f) { return (f >= 1 && f <= 7) ? f : 8; }
inline uint8_t canonical_stencil_op(uint8_t op) { return (op >= 1 && op <= 7) ? op : 0; }

// Exact cache key for D3D11_DEPTH_STENCIL_DESC (52 non-overlapping bits out of 64).
inline uint64_t depth_state_key(const PipelineState& st) {
    uint64_t key = uint64_t(st.ztest) | (uint64_t(st.zwrite) << 8) | (uint64_t(st.stencil.enabled) << 9);
    if (st.stencil.enabled) {
        key |= (uint64_t(st.stencil.read_mask) << 10) | (uint64_t(st.stencil.write_mask) << 18);
        key |= (uint64_t(canonical_compare(st.stencil.front.comp)) << 26) |
               (uint64_t(canonical_stencil_op(st.stencil.front.pass)) << 30) |
               (uint64_t(canonical_stencil_op(st.stencil.front.fail)) << 33) |
               (uint64_t(canonical_stencil_op(st.stencil.front.zfail)) << 36);
        key |= (uint64_t(canonical_compare(st.stencil.back.comp)) << 39) |
               (uint64_t(canonical_stencil_op(st.stencil.back.pass)) << 43) |
               (uint64_t(canonical_stencil_op(st.stencil.back.fail)) << 46) |
               (uint64_t(canonical_stencil_op(st.stencil.back.zfail)) << 49);
    }
    return key;
}

}  // namespace radical::gfx::d3d11
