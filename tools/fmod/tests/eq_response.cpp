// Steady-state RMS gain for the synthetic sine sweep in test_fmod_eq_response.py.
#include "audio/three_band_eq.h"

#include <cmath>
#include <cstdio>
#include <optional>

int main() {
    using namespace radical::audio;
    constexpr int rate = 48000, block = 1024;
    int slope;
    float low, mid, high, lo_hz, hi_hz, hz;
    while (std::scanf("%d%f%f%f%f%f%f", &slope, &low, &mid, &high, &lo_hz, &hi_hz, &hz) == 7) {
        const auto params = ThreeBandEqParams::from_db(low, mid, high, lo_hz, hi_hz, slope);
        // The mixer omits the filter for a flat setting.
        std::optional<ThreeBandEq> eq;
        if (params.low_hz) eq.emplace(params, rate);
        if (eq.has_value() != (low != 0 || mid != 0 || high != 0)) return 1;

        double power = 0;
        for (int i = 0; i < 12 * block; ++i) {
            float left = float(std::sin(2 * 3.141592653589793 * hz * i / rate)), right = 0;
            if (eq) eq->process(left, right);
            if (!std::isfinite(left) || right != 0) return 2;
            if (i >= 11 * block) power += double(left) * left;
        }
        // Each block spans whole cycles of a unit sine (mean square 1/2).
        std::printf("%.10g\n", std::sqrt(2 * power / block));
    }
    return std::feof(stdin) ? 0 : 3;
}
