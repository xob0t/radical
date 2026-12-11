// Unit tests of core/det_math.h, the float transcendentals that give the same bits on every platform.
//
// - Special values follow C99 Annex F.
// - Accuracy: against the platform's double libm rounded to float (itself within an ulp of the true value), every
//   result is within one float ulp, and nearly all are equal.
// - Platform independence: a digest of the results over fixed inputs must be the same constant on every platform
//   (MinGW, Linux, the Vita); a change to det_math.cpp that moves any result shows up here, on purpose.
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

#include "core/det_math.h"
#include "test_assert.h"

namespace dm = radical::detmath;

namespace {

using radical::test::expect;

uint32_t bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof u);
    return u;
}

float from_bits(uint32_t u) {
    float f;
    std::memcpy(&f, &u, sizeof f);
    return f;
}

bool same(float a, float b) { return bits(a) == bits(b) || (a != a && b != b); }

// Distance in ulps between two finite floats of any sign.
int64_t ulps(float a, float b) {
    auto key = [](float f) {
        const int64_t u = bits(f);
        return (u & 0x80000000) ? -(u & 0x7fffffff) : u;
    };
    const int64_t d = key(a) - key(b);
    return d < 0 ? -d : d;
}

struct Lcg {
    uint32_t s;
    uint32_t next() { return s = s * 1664525u + 1013904223u; }
    float uniform(float lo, float hi) { return lo + (hi - lo) * float(next() >> 8) / 16777216.0f; }
    float any_finite() {  // any finite float bit pattern
        for (;;) {
            const float f = from_bits(next());
            if (std::isfinite(f)) return f;
        }
    }
};

constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kPi = 3.14159265358979323846f;

void special_values() {
    expect(same(dm::sin(0.0f), 0.0f) && same(dm::sin(-0.0f), -0.0f), "sin(+-0) = +-0");
    expect(same(dm::cos(-0.0f), 1.0f), "cos(-0) = 1");
    expect(std::isnan(dm::sin(kInf)) && std::isnan(dm::cos(-kInf)) && std::isnan(dm::tan(kInf)), "sin/cos/tan(inf) NaN");
    expect(std::isnan(dm::sin(kNaN)) && std::isnan(dm::atan2(kNaN, 1.0f)) && std::isnan(dm::pow(kNaN, 2.0f)),
           "NaN in, NaN out");
    expect(same(dm::sin(1e-30f), 1e-30f) && same(dm::tan(-1e-30f), -1e-30f), "tiny x: sin(x) = tan(x) = x");
    expect(same(dm::sin(1.4e-45f), 1.4e-45f), "sin of a subnormal");

    expect(same(dm::atan2(0.0f, 1.0f), 0.0f) && same(dm::atan2(-0.0f, 1.0f), -0.0f), "atan2(+-0, x>0) = +-0");
    expect(same(dm::atan2(0.0f, -0.0f), kPi) && same(dm::atan2(-0.0f, -1.0f), -kPi), "atan2(+-0, -0 or x<0) = +-pi");
    expect(same(dm::atan2(0.0f, 0.0f), 0.0f), "atan2(+0, +0) = +0");
    expect(same(dm::atan2(2.0f, 0.0f), kPi / 2) && same(dm::atan2(-2.0f, -0.0f), -kPi / 2), "atan2(y, +-0) = +-pi/2");
    expect(same(dm::atan2(kInf, kInf), kPi / 4) && same(dm::atan2(-kInf, -kInf), -3 * kPi / 4),
           "atan2(+-inf, +-inf)");
    expect(same(dm::atan2(1.0f, kInf), 0.0f) && same(dm::atan2(-1.0f, -kInf), -kPi), "atan2(y, +-inf)");
    expect(same(dm::atan2(kInf, 1.0f), kPi / 2), "atan2(inf, x) = pi/2");
    expect(same(dm::atan(kInf), kPi / 2) && same(dm::atan(-0.0f), -0.0f), "atan(inf), atan(-0)");
    expect(same(dm::asin(1.0f), kPi / 2) && same(dm::acos(-1.0f), kPi) && same(dm::acos(1.0f), 0.0f) &&
               std::isnan(dm::asin(1.0000001f)) && std::isnan(dm::acos(-1.5f)),
           "asin/acos at and beyond +-1");

    expect(same(dm::exp(0.0f), 1.0f) && same(dm::exp(-kInf), 0.0f) && same(dm::exp(kInf), kInf), "exp(0, -inf, inf)");
    expect(same(dm::exp(89.0f), kInf) && same(dm::exp(-104.0f), 0.0f), "exp overflows and underflows");
    expect(dm::exp(-100.0f) > 0 && dm::exp(-100.0f) < 1e-38f, "exp(-100) is a subnormal");
    expect(same(dm::log(1.0f), 0.0f) && same(dm::log(0.0f), -kInf) && std::isnan(dm::log(-1.0f)) &&
               same(dm::log(kInf), kInf),
           "log(1, 0, -1, inf)");
    expect(dm::log(1.4e-45f) < -103.0f && dm::log(1.4e-45f) > -104.0f, "log of the smallest subnormal");

    expect(same(dm::pow(kNaN, 0.0f), 1.0f) && same(dm::pow(1.0f, kNaN), 1.0f), "pow(x, 0) = pow(1, y) = 1");
    expect(same(dm::pow(-1.0f, kInf), 1.0f) && same(dm::pow(0.5f, kInf), 0.0f) && same(dm::pow(0.5f, -kInf), kInf) &&
               same(dm::pow(2.0f, kInf), kInf) && same(dm::pow(2.0f, -kInf), 0.0f),
           "pow(x, +-inf)");
    expect(same(dm::pow(-0.0f, -3.0f), -kInf) && same(dm::pow(0.0f, -2.0f), kInf) && same(dm::pow(-0.0f, 3.0f), -0.0f) &&
               same(dm::pow(-0.0f, 2.0f), 0.0f),
           "pow(+-0, y)");
    expect(same(dm::pow(-kInf, 3.0f), -kInf) && same(dm::pow(-kInf, -3.0f), -0.0f) && same(dm::pow(kInf, -1.0f), 0.0f),
           "pow(+-inf, y)");
    expect(std::isnan(dm::pow(-2.0f, 0.5f)) && same(dm::pow(-2.0f, 3.0f), -8.0f) && same(dm::pow(-2.0f, 2.0f), 4.0f),
           "pow of a negative base");
    expect(same(dm::pow(2.0f, 10.0f), 1024.0f) && same(dm::pow(9.0f, 0.5f), 3.0f) && same(dm::pow(0.5f, 2.0f), 0.25f) &&
               same(dm::pow(10.0f, 39.0f), kInf),
           "pow's exact results");
    expect(same(dm::hypot(3.0f, 4.0f), 5.0f) && same(dm::hypot(kInf, kNaN), kInf) && std::isnan(dm::hypot(1.0f, kNaN)) &&
               same(dm::hypot(-0.0f, 0.0f), 0.0f),
           "hypot");
    float s, c;
    dm::sincos(kPi, s, c);
    expect(same(s, dm::sin(kPi)) && same(c, dm::cos(kPi)) && same(c, -1.0f), "sincos agrees with sin and cos");
}

// Each result within an ulp of the platform's double libm rounded to float, and (nearly) all equal to it.
template <class F, class R>
void accuracy(const char* name, F mine, R ref, float lo, float hi, int n = 200000) {
    Lcg g{0x1234567u};
    int64_t worst = 0, unequal = 0;
    float worst_x = 0;
    for (int i = 0; i < n; ++i) {
        const float x = g.uniform(lo, hi);
        const float a = mine(x), b = float(ref(double(x)));
        if (same(a, b)) continue;
        ++unequal;
        const int64_t d = (std::isfinite(a) && std::isfinite(b)) ? ulps(a, b) : 1 << 30;
        if (d > worst) worst = d, worst_x = x;
    }
    std::printf("%-5s on [%g, %g]: %" PRId64 " of %d differ from this platform's libm, worst %" PRId64 " ulp\n", name,
                double(lo), double(hi), unequal, n, worst);
    radical::test::check(worst <= 1 && unequal * 10000 <= n, "%s on [%g, %g]: %" PRId64 " of %d differ, worst %" PRId64
                         " ulp at %.9g", name, double(lo), double(hi), unequal, n, worst, double(worst_x));
}

void accuracies() {
    accuracy("sin", [](float x) { return dm::sin(x); }, [](double x) { return std::sin(x); }, -10.0f, 10.0f);
    accuracy("cos", [](float x) { return dm::cos(x); }, [](double x) { return std::cos(x); }, -10.0f, 10.0f);
    accuracy("sin", [](float x) { return dm::sin(x); }, [](double x) { return std::sin(x); }, -1e5f, 1e5f);
    accuracy("cos", [](float x) { return dm::cos(x); }, [](double x) { return std::cos(x); }, 1e6f, 1e7f);
    accuracy("tan", [](float x) { return dm::tan(x); }, [](double x) { return std::tan(x); }, -1.5f, 1.5f);
    accuracy("asin", [](float x) { return dm::asin(x); }, [](double x) { return std::asin(x); }, -1.0f, 1.0f);
    accuracy("acos", [](float x) { return dm::acos(x); }, [](double x) { return std::acos(x); }, -1.0f, 1.0f);
    accuracy("atan", [](float x) { return dm::atan(x); }, [](double x) { return std::atan(x); }, -50.0f, 50.0f);
    accuracy("atan2", [](float x) { return dm::atan2(x, 0.75f - x); },
             [](double x) { return std::atan2(x, double(0.75f - float(x))); }, -10.0f, 10.0f);
    accuracy("exp", [](float x) { return dm::exp(x); }, [](double x) { return std::exp(x); }, -87.0f, 88.0f);
    accuracy("log", [](float x) { return dm::log(x); }, [](double x) { return std::log(x); }, 1e-6f, 1e6f);
    accuracy("pow", [](float x) { return dm::pow(x, 2.4f); }, [](double x) { return std::pow(x, double(2.4f)); }, 0.0f,
             4.0f);
    accuracy("pow", [](float x) { return dm::pow(1.7f, x); }, [](double x) { return std::pow(double(1.7f), x); }, -60.0f,
             60.0f);
    accuracy("hypot", [](float x) { return dm::hypot(x, 3.25f); }, [](double x) { return std::hypot(x, 3.25); }, -100.0f,
             100.0f);
    // Large arguments take the 2/pi table reduction (|x| >= 2^20 * pi/2).
    Lcg g{99};
    int64_t worst = 0;
    for (int i = 0; i < 20000; ++i) {
        float x = g.any_finite();
        if (std::fabs(x) < 2e6f) continue;
        worst = std::max(worst, ulps(dm::sin(x), float(std::sin(double(x)))));
        worst = std::max(worst, ulps(dm::cos(x), float(std::cos(double(x)))));
    }
    radical::test::check(worst <= 1, "sin/cos of huge arguments within an ulp (worst %" PRId64 ")", worst);
}

// FNV-1a over every function's results on fixed inputs: must be this constant on every platform.
constexpr uint64_t kGoldenDigest = 0x60f990f8a11247f0ull;

uint64_t digest() {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](float f) {
        uint32_t u = bits(f);
        if (f != f) u = 0x7fc00000u;  // NaN payloads aren't specified
        for (int i = 0; i < 4; ++i) h = (h ^ ((u >> (8 * i)) & 0xff)) * 1099511628211ull;
    };
    Lcg g{2026};
    for (int i = 0; i < 100000; ++i) {
        const float a = (i % 3 == 0) ? g.uniform(-8, 8) : (i % 3 == 1) ? g.uniform(-2000, 2000) : g.any_finite();
        const float b = g.uniform(-4, 4), u = g.uniform(0, 1);
        float s, c;
        dm::sincos(a, s, c);
        mix(s), mix(c), mix(dm::tan(a)), mix(dm::atan(a)), mix(dm::atan2(a, b)), mix(dm::asin(u * 2 - 1));
        mix(dm::acos(u * 2 - 1)), mix(dm::exp(b * 25)), mix(dm::log(std::fabs(a))), mix(dm::pow(u * 8, b * 6));
        mix(dm::pow(-u * 3, std::nearbyint(b * 5))), mix(dm::hypot(a, b));
    }
    return h;
}

// sin and cos take their own path to the kernel they need; they must agree with sincos bit for bit.
void sin_cos_agree_with_sincos() {
    Lcg g{7};
    int bad = 0;
    for (int i = 0; i < 300000; ++i) {
        const float x = (i % 2) ? g.uniform(-20, 20) : g.any_finite();
        float s, c;
        dm::sincos(x, s, c);
        bad += !same(dm::sin(x), s) || !same(dm::cos(x), c);
    }
    radical::test::check(bad == 0, "sin and cos agree with sincos (%d differ)", bad);
}

void platform_independent() {
    const uint64_t d = digest();
    radical::test::check(d == kGoldenDigest, "digest of every function's results is 0x%016" PRIx64 " (want 0x%016" PRIx64
                         "): a change to det_math.cpp moved a result, or this platform computes differently",
                         d, kGoldenDigest);
}

}  // namespace

int main() {
    special_values();
    accuracies();
    sin_cos_agree_with_sincos();
    platform_independent();
    return radical::test::summary("det_math");
}
