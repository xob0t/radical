#pragma once

// Standalone so the same parity checks can also run on an ARMv7 target.
#include "audio/sample_kernels.h"

inline int audio_kernel_parity() {
    using namespace radical::audio::samples;
    float src[512], out[128];
    uint32_t seed = 17;
    for (float& x : src) {
        seed = seed * 1664525u + 1013904223u;
        x = float(int(seed >> 16) - 32768) / 32768.f;
    }
    constexpr int n = 61;  // exercise scalar tails
    constexpr StereoGains g{.37f, .53f, .07f, .81f};
    for (int mode = 0; mode < 6; ++mode) {
        const int ch = mode == 0 || mode == 3 ? 1 : 2;
        const bool cross = mode == 2 || mode == 5;
        for (uint64_t step : {0x100000000ull, 0x40000000ull, 0xeb333333ull, 0x280000000ull}) {
            for (int i = 0; i < 128; ++i) out[i] = .125f;
            uint64_t phase = mode < 3 ? 0 : 0xf0031031;
            if (mode < 3 && step != (1ull << 32)) break;
            switch (mode) {
                case 0: mix_1to1_mono(out, src, n, g.ll, g.rr); break;
                case 1: mix_1to1_stereo(out, src, n, g.ll, g.rr); break;
                case 2: mix_spatial_stereo(out, src, n, g); break;
                case 3: mix_linear<1, false>(out, src, n, phase, step, g); break;
                case 4: mix_linear<2, false>(out, src, n, phase, step, g); break;
                case 5: mix_linear<2, true>(out, src, n, phase, step, g); break;
            }
            for (int i = 0; i < n; ++i, phase += step) {
                const float f = float(uint32_t(phase)) / 4294967296.f;
                const float* x = src + (phase >> 32) * ch;
                const float l = x[0] + (x[ch] - x[0]) * f;
                const float r = ch == 1 ? l : x[1] + (x[3] - x[1]) * f;
                if (out[i * 2] != .125f + (l * g.ll + (cross ? r * g.lr : 0.f)) ||
                    out[i * 2 + 1] != .125f + ((cross ? l * g.rl : 0.f) + r * g.rr))
                    return mode + 1;
            }
            if (out[n * 2] != .125f) return 7;
        }
    }
    FilterStage fast, scalar;
    fast.tune(.17f, .8f);
    scalar = fast;
    for (int i = 0; i < 512; i += 2) {
        float l = src[i], r = src[i + 1];
        fast.process(l, r, i >= 256);
        if (l != scalar.tick(src[i], 0, i >= 256) || r != scalar.tick(src[i + 1], 1, i >= 256)) return 15;
    }
    if (!within_ceiling(src, 511)) return 8;
    src[201] = -1.01f;
    if (within_ceiling(src, 511)) return 9;
    src[201] = __builtin_nanf("");
    if (within_ceiling(src, 511)) return 10;

    const float values[] = {1, -1, 2, -2, .5f, -.5f, .5f / 32767, -2.5f / 32767};
    const int16_t expected[] = {32767, -32767, 32767, -32768, 16384, -16384, 0, -2};
    uint64_t clipped = 0;
    for (int i = 0; i < 8; ++i)
        if (float_to_s16(values[i], clipped) != expected[i]) return 11;
    if (clipped != 2) return 12;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    uint64_t src_clipped = 0;
    for (int i = 0; i < 512; i += 4) {
        uint32x4_t clips = vdupq_n_u32(0);
        int16_t got[4];
        vst1_s16(got, float4_to_s16x4(vld1q_f32(src + i), clips));
        for (int j = 0; j < 4; ++j)
            if (got[j] != float_to_s16(src[i + j], src_clipped)) return 16;
    }
    uint32x4_t counts = vdupq_n_u32(0);
    int16_t samples[8];
    for (int i = 0; i < 8; i += 4)
        vst1_s16(samples + i, float4_to_s16x4(vld1q_f32(values + i), counts));
    for (int i = 0; i < 8; ++i)
        if (samples[i] != expected[i]) return 13;
    const auto both = vadd_u32(vget_low_u32(counts), vget_high_u32(counts));
    if (vget_lane_u32(both, 0) + vget_lane_u32(both, 1) != clipped) return 14;
#endif
    return 0;
}
