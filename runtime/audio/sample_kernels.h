#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

namespace radical::audio::samples {

// Output rows, input columns.
struct StereoGains {
    float ll, lr, rl, rr;
};

inline void mix_1to1_stereo(float* __restrict dst, const float* __restrict src, int frames, float gll, float grr) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const float gain_arr[4] = {gll, grr, gll, grr};
    const float32x4_t vgain = vld1q_f32(gain_arr);
    int j = 0;
    for (; j + 4 <= frames; j += 4) {
        const float32x4_t d0 = vld1q_f32(dst + 2 * j);
        const float32x4_t d1 = vld1q_f32(dst + 2 * j + 4);
        const float32x4_t s0 = vld1q_f32(src + 2 * j);
        const float32x4_t s1 = vld1q_f32(src + 2 * j + 4);
        vst1q_f32(dst + 2 * j, vmlaq_f32(d0, s0, vgain));
        vst1q_f32(dst + 2 * j + 4, vmlaq_f32(d1, s1, vgain));
    }
    for (; j + 2 <= frames; j += 2) {
        vst1q_f32(dst + 2 * j, vmlaq_f32(vld1q_f32(dst + 2 * j), vld1q_f32(src + 2 * j), vgain));
    }
    for (; j < frames; j++) {
        dst[2 * j] += src[2 * j] * gll;
        dst[2 * j + 1] += src[2 * j + 1] * grr;
    }
#else
    for (int j = 0; j < frames; j++) {
        dst[2 * j] += src[2 * j] * gll;
        dst[2 * j + 1] += src[2 * j + 1] * grr;
    }
#endif
}

inline void mix_1to1_mono(float* __restrict dst, const float* __restrict src, int frames, float gll, float grr) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    int j = 0;
    for (; j + 4 <= frames; j += 4) {
        float32x4x2_t vd = vld2q_f32(dst + 2 * j);
        const float32x4_t vs = vld1q_f32(src + j);
        vd.val[0] = vmlaq_n_f32(vd.val[0], vs, gll);
        vd.val[1] = vmlaq_n_f32(vd.val[1], vs, grr);
        vst2q_f32(dst + 2 * j, vd);
    }
    for (; j < frames; j++) {
        const float s = src[j];
        dst[2 * j] += s * gll;
        dst[2 * j + 1] += s * grr;
    }
#else
    for (int j = 0; j < frames; j++) {
        const float s = src[j];
        dst[2 * j] += s * gll;
        dst[2 * j + 1] += s * grr;
    }
#endif
}

// The caller supplies the two interpolation endpoints for every phase, including
// the last one. Keep the 32.32 cursor exact even for non-integral sample rates.
template <int Channels, bool Crossfeed>
inline void mix_linear(float* __restrict dst, const float* __restrict src, int frames,
                       uint64_t phase, uint64_t step, StereoGains g) {
    int i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const uint32x4_t offsets = {0, uint32_t(step), uint32_t(2 * step), uint32_t(3 * step)};
    for (; i + 4 <= frames; i += 4, phase += 4 * step) {
        // ARMv7 has no gather. Load each adjacent pair, then transpose the
        // endpoints so all four lanes interpolate and pan together.
        const float* a = src + Channels * (phase >> 32);
        const float* b = src + Channels * ((phase + step) >> 32);
        const float* c = src + Channels * ((phase + 2 * step) >> 32);
        const float* d = src + Channels * ((phase + 3 * step) >> 32);
        const uint32x4_t frac = vaddq_u32(vdupq_n_u32(uint32_t(phase)), offsets);
        const float32x4_t f = vcvtq_n_f32_u32(frac, 32);
        auto interp = [f](float32x4_t x, float32x4_t y) {
            return vmlaq_f32(x, vsubq_f32(y, x), f);
        };
        float32x4_t l, r;
        if constexpr (Channels == 1) {
            const auto xy = vuzpq_f32(vcombine_f32(vld1_f32(a), vld1_f32(b)),
                                      vcombine_f32(vld1_f32(c), vld1_f32(d)));
            l = r = interp(xy.val[0], xy.val[1]);
        } else {
            const auto ab = vuzpq_f32(vld1q_f32(a), vld1q_f32(b));
            const auto cd = vuzpq_f32(vld1q_f32(c), vld1q_f32(d));
            const auto left = vuzpq_f32(ab.val[0], cd.val[0]);
            const auto right = vuzpq_f32(ab.val[1], cd.val[1]);
            l = interp(left.val[0], left.val[1]);
            r = interp(right.val[0], right.val[1]);
        }
        auto out = vld2q_f32(dst + 2 * i);
        if constexpr (Crossfeed) {
            out.val[0] = vaddq_f32(out.val[0], vmlaq_n_f32(vmulq_n_f32(l, g.ll), r, g.lr));
            out.val[1] = vaddq_f32(out.val[1], vmlaq_n_f32(vmulq_n_f32(l, g.rl), r, g.rr));
        } else {
            out.val[0] = vmlaq_n_f32(out.val[0], l, g.ll);
            out.val[1] = vmlaq_n_f32(out.val[1], r, g.rr);
        }
        vst2q_f32(dst + 2 * i, out);
    }
#endif
    for (; i < frames; ++i, phase += step) {
        const float* x = src + Channels * (phase >> 32);
        const float f = float(uint32_t(phase)) * (1.f / 4294967296.f);
        const float l = x[0] + (x[Channels] - x[0]) * f;
        const float r = x[Channels - 1] + (x[2 * Channels - 1] - x[Channels - 1]) * f;
        if constexpr (Crossfeed) {
            dst[2 * i] += l * g.ll + r * g.lr;
            dst[2 * i + 1] += l * g.rl + r * g.rr;
        } else {
            dst[2 * i] += l * g.ll;
            dst[2 * i + 1] += r * g.rr;
        }
    }
}

inline void mix_spatial_stereo(float* __restrict dst, const float* __restrict src, int frames, StereoGains g) {
    int i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; i + 4 <= frames; i += 4) {
        const auto x = vld2q_f32(src + 2 * i);
        auto out = vld2q_f32(dst + 2 * i);
        out.val[0] = vaddq_f32(out.val[0], vmlaq_n_f32(vmulq_n_f32(x.val[0], g.ll), x.val[1], g.lr));
        out.val[1] = vaddq_f32(out.val[1], vmlaq_n_f32(vmulq_n_f32(x.val[0], g.rl), x.val[1], g.rr));
        vst2q_f32(dst + 2 * i, out);
    }
#endif
    for (; i < frames; ++i) {
        const float l = src[2 * i], r = src[2 * i + 1];
        dst[2 * i] += l * g.ll + r * g.lr;
        dst[2 * i + 1] += l * g.rl + r * g.rr;
    }
}

// Two-pole state variable filter with trapezoidal integration. Changing cutoff keeps the two
// integrators per channel, so frequent writes need no history reconstruction or restart.
struct FilterStage {
    float g = 0, damping = 0, scale = 0;
    float band[2]{}, low[2]{};

    void tune(float tangent, float q) {
        g = tangent;
        damping = 1.0f / q;
        scale = 1.0f / (1.0f + g * (g + damping));
    }

    float tick(float x, int ch, bool highpass) {
        const float high = (x - (damping + g) * band[ch] - low[ch]) * scale;
        const float b = band[ch] + g * high;
        const float l = low[ch] + g * b;
        band[ch] = b + g * high;
        low[ch] = l + g * b;
        return highpass ? high : l;
    }

    // Adjacent samples depend on the integrators. Only the two channels
    // are independent, so process them in parallel without changing order.
    void process(float& l, float& r, bool highpass) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const float32x2_t x = {l, r};
        const auto old_band = vld1_f32(band), old_low = vld1_f32(low);
        const auto h = vmul_n_f32(vsub_f32(vmls_n_f32(x, old_band, damping + g), old_low), scale);
        const auto b = vmla_n_f32(old_band, h, g);
        const auto y = vmla_n_f32(old_low, b, g);
        vst1_f32(band, vmla_n_f32(b, h, g));
        vst1_f32(low, vmla_n_f32(y, b, g));
        const auto output = highpass ? h : y;
        l = vget_lane_f32(output, 0);
        r = vget_lane_f32(output, 1);
#else
        l = tick(l, 0, highpass);
        r = tick(r, 1, highpass);
#endif
    }
};

// A whole block below the ceiling needs no envelope work when the limiter
// is at unity. Ordered comparisons also reject NaNs and infinities.
inline bool within_ceiling(const float* data, int count) {
    int i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    uint32x4_t ok = vdupq_n_u32(~0u);
    for (; i + 4 <= count; i += 4)
        ok = vandq_u32(ok, vcleq_f32(vabsq_f32(vld1q_f32(data + i)), vdupq_n_f32(1.f)));
    const auto both = vand_u32(vget_low_u32(ok), vget_high_u32(ok));
    if (!(vget_lane_u32(both, 0) & vget_lane_u32(both, 1))) return false;
#endif
    for (; i < count; ++i)
        if (!(std::fabs(data[i]) <= 1.f)) return false;
    return true;
}

inline int16_t float_to_s16(float sample, uint64_t& clipped) {
    if (std::isnan(sample)) return 0;
    const float raw = sample * 32767.0f;
    // A clip is a sample that would round outside s16; the output limiter's ceiling (1.0 -> 32767) is not one.
    if (raw > 32767.5f || raw < -32768.5f) clipped++;
    const float v = std::min(32767.0f, std::max(-32768.0f, raw));
    return int16_t(std::lrintf(v));
}

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
// At 1.5 * 2^23 the float spacing is one throughout the clamped range.
// Adding and removing the bias rounds ties to even, like lrintf in the
// default rounding mode. ARMv7 lacks the later round-to-nearest intrinsic.
inline int16x4_t float4_to_s16x4(float32x4_t sample, uint32x4_t& clip_acc) {
    const float32x4_t vscale = vdupq_n_f32(32767.0f);
    const float32x4_t vclip_hi = vdupq_n_f32(32767.5f);
    const float32x4_t vclip_lo = vdupq_n_f32(-32768.5f);
    const float32x4_t vmax_val = vdupq_n_f32(32767.0f);
    const float32x4_t vmin_val = vdupq_n_f32(-32768.0f);
    const float32x4_t bias = vdupq_n_f32(12582912.f);

    const float32x4_t raw = vmulq_f32(sample, vscale);
    const uint32x4_t clipped = vorrq_u32(vcgtq_f32(raw, vclip_hi), vcltq_f32(raw, vclip_lo));
    clip_acc = vsubq_u32(clip_acc, clipped);
    const float32x4_t clamped = vminq_f32(vmax_val, vmaxq_f32(vmin_val, raw));
    const float32x4_t rounded = vsubq_f32(vaddq_f32(clamped, bias), bias);
    return vqmovn_s32(vcvtq_s32_f32(rounded));
}
#endif

}  // namespace radical::audio::samples
