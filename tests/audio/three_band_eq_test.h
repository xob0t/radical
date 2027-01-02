#pragma once

#include "audio/three_band_eq.h"

// Standalone synthetic response check. Reference levels measured with a 48 kHz
// FMOD 2.01.09 sine oscillator, three-band EQ and input/output RMS meters.
inline int three_band_eq_response() {
    using namespace radical::audio;
    constexpr float expected[][3] = {
        {-6.0206f, -6.1037f, -6.0206f},
        {-6.0205f, -6.0214f, -6.0206f},
        {-5.6199f, -5.6189f, -5.6201f},
    };
    for (int slope = 0; slope < 3; ++slope) {
        for (int band = 0; band < 3; ++band) {
            const auto p = ThreeBandEqParams::from_db(band == 0 ? 0 : -80, band == 1 ? 0 : -80,
                                                       band == 2 ? 0 : -80, 375, 3750, slope);
            ThreeBandEq eq(p, 48000);
            const double hz = band == 2 ? 3750 : 375;
            double sum = 0;
            for (int i = 0; i < 8192; ++i) {
                float l = float(std::sin(2 * 3.141592653589793 * hz * i / 48000)), r = 0;
                eq.process(l, r);
                if (!std::isfinite(l) || r != 0) return 1;
                if (i >= 4096) sum += double(l) * l;
            }
            if (std::abs(10 * std::log10(sum / 2048) - expected[slope][band]) > .02) return 2 + slope * 3 + band;
        }
    }
    const ThreeBandEqParams bypass{};
    if (!(ThreeBandEqParams::from_db(0, 0, 0, 375, 3750, 1) == bypass) ||
        !(ThreeBandEqParams::from_db(4, -1, -5, 4000, 400, 1) == bypass) ||
        !(ThreeBandEqParams::from_db(4, -1, -5, 400, 4000, 3) == bypass) ||
        !(ThreeBandEqParams::from_db(4, NAN, -5, 400, 4000, 0) == bypass)) return 11;
    return 0;
}
