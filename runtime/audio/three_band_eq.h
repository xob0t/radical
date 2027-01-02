#pragma once

#include "audio/sample_kernels.h"

namespace radical::audio {

// A zero low crossover disables the entire EQ. Convert dB on the source thread.
struct ThreeBandEqParams {
    float low = 0, mid = 0, high = 0;
    float low_hz = 0, high_hz = 0;
    int slope = 0;

    static ThreeBandEqParams from_db(float low_db, float mid_db, float high_db,
                                     float low_hz, float high_hz, int slope) {
        if ((low_db == 0 && mid_db == 0 && high_db == 0) ||
            !std::isfinite(low_db) || !std::isfinite(mid_db) || !std::isfinite(high_db) ||
            !std::isfinite(low_hz) || !std::isfinite(high_hz) ||
            low_hz < 10 || low_hz >= high_hz || high_hz > 22000 || slope < 0 || slope > 2)
            return {};
        auto gain = [](float db) { return db <= -80 ? 0.f : std::pow(10.f, std::min(db, 10.f) * .05f); };
        return {gain(low_db), gain(mid_db), gain(high_db), low_hz, high_hz, slope};
    }

    bool operator==(const ThreeBandEqParams& b) const {
        return low_hz == b.low_hz && (!low_hz || (high_hz == b.high_hz && slope == b.slope &&
               low == b.low && mid == b.mid && high == b.high));
    }
};

// Parallel low, band and high paths. The middle path sees both crossovers.
// FilterStage processes stereo pairs with NEON on ARM. State belongs to one voice.
struct ThreeBandEq {
    samples::FilterStage low[4], mid_high[4], mid_low[4], high[4];
    float low_gain, mid_gain, high_gain;
    int stages;

    ThreeBandEq(const ThreeBandEqParams& p, int rate)
        : low_gain(p.low), mid_gain(p.slope == 0 ? -p.mid : p.mid), high_gain(p.high), stages(1 << p.slope) {
        auto tangent = [rate](float hz) {
            return std::tan(3.14159265f * std::min(hz / float(rate), 0.499f));
        };
        const float lo = tangent(p.low_hz), hi = tangent(p.high_hz);
        // 12/24/48 dB/octave. A 12 dB split needs opposite middle polarity.
        // The rounded Q pair for 48 dB matches the measured -5.62 dB at crossover.
        constexpr float q[3][2] = {{.5f, .5f}, {.70710678f, .70710678f}, {.54f, 1.34f}};
        for (int i = 0; i < stages; ++i) {
            low[i].tune(lo, q[p.slope][i & 1]);
            mid_high[i] = low[i];
            high[i].tune(hi, q[p.slope][i & 1]);
            mid_low[i] = high[i];
        }
    }

    void clear_history() {
        for (auto* path : {low, mid_high, mid_low, high}) {
            for (int i = 0; i < stages; ++i) {
                path[i].band[0] = path[i].band[1] = 0;
                path[i].low[0] = path[i].low[1] = 0;
            }
        }
    }

    void process(float& l, float& r) {
        float ll = l, lr = r, ml = l, mr = r, hl = l, hr = r;
        for (int i = 0; i < stages; ++i) {
            low[i].process(ll, lr, false);
            mid_high[i].process(ml, mr, true);
            high[i].process(hl, hr, true);
        }
        for (int i = 0; i < stages; ++i) mid_low[i].process(ml, mr, false);
        l = low_gain * ll + mid_gain * ml + high_gain * hl;
        r = low_gain * lr + mid_gain * mr + high_gain * hr;
    }
};

}  // namespace radical::audio
