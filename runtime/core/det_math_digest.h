// A digest of core/det_math.h's results over fixed inputs, the same constant on every platform Radical runs on.
//
// The unit test (tests/core/det_math_test.cpp) checks it on PC and Linux, and the Vita's engine probes
// (hosts/vita/main.cpp) on Vita3K and on a console: a platform whose arithmetic rounds differently (a flush-to-zero
// mode, a fused multiply-add) gives another digest. A change to det_math.cpp that moves any result changes it too, on
// purpose: update kGolden and say why.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

#include "core/det_math.h"

namespace radical::detmath::digest {

constexpr uint64_t kGolden = 0x60f990f8a11247f0ull;

// A fixed input sequence (a 32-bit LCG).
struct Lcg {
    uint32_t s;
    uint32_t next() { return s = s * 1664525u + 1013904223u; }
    float uniform(float lo, float hi) { return lo + (hi - lo) * float(next() >> 8) / 16777216.0f; }
    float any_finite() {  // any finite float bit pattern
        for (;;) {
            const uint32_t u = next();
            float f;
            std::memcpy(&f, &u, sizeof f);
            if (std::isfinite(f)) return f;
        }
    }
};

constexpr int kParts = 12;  // one per function below, in order
constexpr const char* kPartNames[kParts] = {"sin", "cos", "tan", "atan", "atan2", "asin", "acos", "exp", "log", "pow",
                                            "pow(-x,n)", "hypot"};

// FNV-1a over every function's results (NaN payloads, which C leaves open, count as one NaN). With `parts`, also one
// FNV-1a per function, to say which one differs.
inline uint64_t compute(uint64_t* parts = nullptr) {
    uint64_t h = 14695981039346656037ull;
    uint64_t p[kParts];
    for (uint64_t& v : p) v = 14695981039346656037ull;
    int k = 0;
    auto mix = [&](float f) {
        uint32_t u;
        std::memcpy(&u, &f, sizeof u);
        if (f != f) u = 0x7fc00000u;
        for (int i = 0; i < 4; ++i) {
            h = (h ^ ((u >> (8 * i)) & 0xff)) * 1099511628211ull;
            p[k] = (p[k] ^ ((u >> (8 * i)) & 0xff)) * 1099511628211ull;
        }
        k = (k + 1) % kParts;
    };
    Lcg g{2026};
    for (int i = 0; i < 100000; ++i) {
        const float a = (i % 3 == 0) ? g.uniform(-8, 8) : (i % 3 == 1) ? g.uniform(-2000, 2000) : g.any_finite();
        const float b = g.uniform(-4, 4), u = g.uniform(0, 1);
        float s, c;
        detmath::sincos(a, s, c);
        mix(s);
        mix(c);
        mix(detmath::tan(a));
        mix(detmath::atan(a));
        mix(detmath::atan2(a, b));
        mix(detmath::asin(u * 2 - 1));
        mix(detmath::acos(u * 2 - 1));
        mix(detmath::exp(b * 25));
        mix(detmath::log(std::fabs(a)));
        mix(detmath::pow(u * 8, b * 6));
        mix(detmath::pow(-u * 3, std::nearbyint(b * 5)));
        mix(detmath::hypot(a, b));
    }
    if (parts)
        for (int j = 0; j < kParts; ++j) parts[j] = p[j];
    return h;
}

}  // namespace radical::detmath::digest
