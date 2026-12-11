// Platform-independent float transcendentals; see det_math.h.
//
// Only IEEE-754 double operations (+ - * / sqrt, exact conversions and bit manipulation) are used, each of
// them correctly rounded on every target, so the results don't depend on the C library. The kernels are
// fdlibm's (Sun Microsystems, "Developed at SunPro, a Sun Microsystems, Inc. business. Permission to use,
// copy, modify, and distribute this software is freely granted, provided that this notice is preserved."):
// k_sin.c, k_cos.c, s_atan.c, e_exp.c, e_log.c. The large-argument reduction is the 2/pi table method of
// glibc's and ARM optimized-routines' sincosf (reduce_large). This file is compiled with -ffp-contract=off
// (CMakeLists.txt): a fused multiply-add would round differently from the separate operations.
#include "core/det_math.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace radical::detmath {

namespace {

uint32_t bits_of(float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof u);
    return u;
}

uint64_t bits_of(double d) {
    uint64_t u;
    std::memcpy(&u, &d, sizeof u);
    return u;
}

double double_from(uint64_t u) {
    double d;
    std::memcpy(&d, &u, sizeof d);
    return d;
}

// 2^k for -1022 <= k <= 1023, exactly.
double pow2(int k) { return double_from(uint64_t(int64_t(k) + 1023) << 52); }

// ---- sin / cos ----------------------------------------------------------------------------------------------

// fdlibm k_sin.c / k_cos.c coefficients: sin(r) and cos(r) on |r| <= pi/4 to about 2^-58.
constexpr double S1 = -1.66666666666666324348e-01, S2 = 8.33333333332248946124e-03,
                 S3 = -1.98412698298579493134e-04, S4 = 2.75573137070700676789e-06,
                 S5 = -2.50507602534068634195e-08, S6 = 1.58969099521155010221e-10;
constexpr double C1 = 4.16666666666666019037e-02, C2 = -1.38888888888741095749e-03,
                 C3 = 2.48015872894767294178e-05, C4 = -2.75573143513906633035e-07,
                 C5 = 2.08757232129817482790e-09, C6 = -1.13596475577881948265e-11;

double sin_kernel(double r) {
    const double z = r * r;
    return r + r * z * (S1 + z * (S2 + z * (S3 + z * (S4 + z * (S5 + z * S6)))));
}

double cos_kernel(double r) {
    const double z = r * r;
    return 1.0 - 0.5 * z + z * z * (C1 + z * (C2 + z * (C3 + z * (C4 + z * (C5 + z * C6)))));
}

// pi/2 in three 33-bit parts (fdlibm e_rem_pio2.c): n * part is exact for n < 2^20.
constexpr double kInvPio2 = 6.36619772367581382433e-01;
constexpr double kPio2_1 = 1.57079632673412561417e+00, kPio2_2 = 6.07710050630396597660e-11,
                 kPio2_3 = 2.02226624871116645580e-21;
constexpr double kToInt = 6755399441055744.0;  // 1.5 * 2^52: adding and subtracting it rounds to an integer

// 2/pi's bits, a 32-bit window every 8 bits (the first three windows are the top 8, 16 and 24 bits).
constexpr uint32_t kInvPio4[24] = {
    0x000000a2, 0x0000a2f9, 0x00a2f983, 0xa2f9836e, 0xf9836e4e, 0x836e4e44, 0x6e4e4415, 0x4e441529,
    0x441529fc, 0x1529fc27, 0x29fc2757, 0xfc2757d1, 0x2757d1f5, 0x57d1f534, 0xd1f534dd, 0xf534ddc0,
    0x34ddc0db, 0xddc0db62, 0xc0db6295, 0xdb629599, 0x6295993c, 0x95993c43, 0x993c4390, 0x3c439041};
constexpr double kPi63 = 0x1.921fb54442d18p-62;  // pi / 2^63

// x - n * pi/2 with |result| <= pi/4 (about), for finite x; the quadrant n (mod 4) is returned.
int reduce(float x, double& r) {
    const uint32_t ax = bits_of(x) & 0x7fffffffu;
    if (ax < 0x49c90fdbu) {  // |x| < 2^20 * pi/2 (1647099.4): n <= 2^20, Cody-Waite with three parts
        const double xd = x;
        const double fn = (xd * kInvPio2 + kToInt) - kToInt;
        // x - fn * pio2_1 is exact (Sterbenz); the two later parts carry pi/2 to 99 bits.
        r = ((xd - fn * kPio2_1) - fn * kPio2_2) - fn * kPio2_3;
        return int(fn);  // |fn| <= 2^20: one conversion (int64_t would call a libgcc helper on ARM)
    }
    // Payne-Hanek: the exact product of x's 24-bit mantissa with 96 bits of 2/pi at x's exponent, as 2.62
    // fixed point (glibc's reduce_large; about 33 bits of the remainder are significant).
    uint32_t xi = bits_of(x);
    const uint32_t* arr = &kInvPio4[(xi >> 26) & 15];
    const int shift = int((xi >> 23) & 7);
    xi = (xi & 0xffffffu) | 0x800000u;
    xi <<= shift;
    uint64_t res0 = uint64_t(uint32_t(xi * arr[0]));
    const uint64_t res1 = uint64_t(xi) * arr[4];
    const uint64_t res2 = uint64_t(xi) * arr[8];
    res0 = (res2 >> 32) | (res0 << 32);
    res0 += res1;
    const uint64_t n = (res0 + (1ull << 61)) >> 62;
    res0 -= n << 62;
    r = double(int64_t(res0)) * kPi63;
    int q = int(n);
    if (bits_of(x) >> 31) {  // the table works on |x|
        r = -r;
        q = -q;
    }
    return q;
}

// ---- atan ---------------------------------------------------------------------------------------------------

constexpr double kAtanHi[4] = {4.63647609000806093515e-01, 7.85398163397448278999e-01, 9.82793723247329054082e-01,
                               1.57079632679489655800e+00};
constexpr double kAtanLo[4] = {2.26987774529616870924e-17, 3.06161699786838301793e-17, 1.39033110312309984516e-17,
                               6.12323399573676603587e-17};
constexpr double kAT[11] = {3.33333333333329318027e-01,  -1.99999999998764832476e-01, 1.42857142725034663711e-01,
                            -1.11111104054623557880e-01, 9.09088713343650656196e-02,  -7.69187620504482999495e-02,
                            6.66107313738753120669e-02,  -5.83357013379057348645e-02, 4.97687799461593236017e-02,
                            -3.65315727442169155270e-02, 1.62858201153657823623e-02};

// fdlibm s_atan.c for a finite double.
double atan_d(double x) {
    const uint32_t hx = uint32_t(bits_of(x) >> 32);
    const uint32_t ix = hx & 0x7fffffffu;
    if (ix >= 0x44100000u)  // |x| >= 2^66
        return (hx >> 31) ? -kAtanHi[3] - kAtanLo[3] : kAtanHi[3] + kAtanLo[3];
    int id;
    if (ix < 0x3fdc0000u) {               // |x| < 0.4375
        if (ix < 0x3e400000u) return x;  // |x| < 2^-27
        id = -1;
    } else {
        x = std::fabs(x);
        if (ix < 0x3ff30000u) {    // |x| < 1.1875
            if (ix < 0x3fe60000u) {  // 7/16 <= |x| < 11/16
                id = 0;
                x = (2.0 * x - 1.0) / (2.0 + x);
            } else {  // 11/16 <= |x| < 19/16
                id = 1;
                x = (x - 1.0) / (x + 1.0);
            }
        } else if (ix < 0x40038000u) {  // |x| < 2.4375
            id = 2;
            x = (x - 1.5) / (1.0 + 1.5 * x);
        } else {  // 2.4375 <= |x| < 2^66
            id = 3;
            x = -1.0 / x;
        }
    }
    const double z = x * x, w = z * z;
    const double s1 = z * (kAT[0] + w * (kAT[2] + w * (kAT[4] + w * (kAT[6] + w * (kAT[8] + w * kAT[10])))));
    const double s2 = w * (kAT[1] + w * (kAT[3] + w * (kAT[5] + w * (kAT[7] + w * kAT[9]))));
    if (id < 0) return x - x * (s1 + s2);
    const double v = kAtanHi[id] - ((x * (s1 + s2) - kAtanLo[id]) - x);
    return (hx >> 31) ? -v : v;
}

constexpr double kPi = 3.1415926535897931160e+00, kPiLo = 1.2246467991473531772e-16;
constexpr double kPio2 = 1.57079632679489655800e+00;

// atan2 for finite, non-zero doubles x (y may be zero).
double atan2_d(double y, double x) {
    const double t = atan_d(std::fabs(y / x));  // in [0, pi/2]
    double v = x > 0 ? t : kPi - (t - kPiLo);
    return y < 0 || (y == 0 && std::signbit(y)) ? -v : v;
}

// ---- exp / log ----------------------------------------------------------------------------------------------

constexpr double kLn2Hi = 6.93147180369123816490e-01, kLn2Lo = 1.90821492927058770002e-10,
                 kInvLn2 = 1.44269504088896338700e+00;
constexpr double P1 = 1.66666666666666019037e-01, P2 = -2.77777777770155933842e-03, P3 = 6.61375632143793436117e-05,
                 P4 = -1.65339022054652515390e-06, P5 = 4.13813679705723846039e-08;

// fdlibm e_exp.c for a double whose result matters as a float: below -110 it is 0, above 100 infinity.
double exp_d(double x) {
    if (x != x) return x;
    if (x > 100.0) return HUGE_VAL;
    if (x < -110.0) return 0.0;
    if (std::fabs(x) < 0x1p-28) return 1.0 + x;
    const double kf = (x * kInvLn2 + kToInt) - kToInt;
    const int k = int(kf);
    const double hi = x - kf * kLn2Hi;  // exact: |k| < 2^8 and ln2_hi has 32 bits
    const double lo = kf * kLn2Lo;
    const double r = hi - lo;
    const double t = r * r;
    const double c = r - t * (P1 + t * (P2 + t * (P3 + t * (P4 + t * P5))));
    const double y = 1.0 - ((lo - (r * c) / (2.0 - c)) - hi);
    return y * pow2(k);  // exact: 2^k and the product are normal doubles
}

constexpr double Lg1 = 6.666666666666735130e-01, Lg2 = 3.999999999940941908e-01, Lg3 = 2.857142874366239149e-01,
                 Lg4 = 2.222219843214978396e-01, Lg5 = 1.818357216161805012e-01, Lg6 = 1.531383769920937332e-01,
                 Lg7 = 1.479819860511658591e-01;
constexpr double kSqrtHalf = 0.70710678118654752440;

// fdlibm e_log.c for a positive, finite, normal double.
double log_d(double x) {
    const uint64_t u = bits_of(x);
    int k = int((u >> 52) & 0x7ff) - 1023;
    double m = double_from((u & 0x000fffffffffffffull) | 0x3ff0000000000000ull);  // [1, 2)
    if (m > 2.0 * kSqrtHalf) {  // to [sqrt(2)/2, sqrt(2))
        m *= 0.5;
        ++k;
    }
    const double f = m - 1.0;  // exact
    const double s = f / (2.0 + f);
    const double z = s * s, w = z * z;
    const double t1 = w * (Lg2 + w * (Lg4 + w * Lg6));
    const double t2 = z * (Lg1 + w * (Lg3 + w * (Lg5 + w * Lg7)));
    const double R = t2 + t1;
    const double hfsq = 0.5 * f * f;
    const double dk = k;
    return dk * kLn2Hi - ((hfsq - (s * (hfsq + R) + dk * kLn2Lo)) - f);
}

// 0 if y isn't an integer, 1 if it is an odd one, 2 if an even one (y finite).
int integer_kind(float y) {
    const float t = std::trunc(y);
    if (t != y) return 0;
    if (std::fabs(y) >= 16777216.0f) return 2;  // 2^24 and above: every float is even
    return (int64_t(y) & 1) ? 1 : 2;
}

}  // namespace

// ---- public -------------------------------------------------------------------------------------------------

void sincos(float x, float& s, float& c) {
    const uint32_t ax = bits_of(x) & 0x7fffffffu;
    if (ax >= 0x7f800000u) {  // inf or NaN
        s = c = x - x;
        return;
    }
    if (ax < 0x39800000u) {  // |x| < 2^-12: sin rounds to x, cos to 1
        s = x;
        c = 1.0f;
        return;
    }
    double r;
    const int n = reduce(x, r);
    const double sr = sin_kernel(r), cr = cos_kernel(r);
    switch (n & 3) {
        case 0: s = float(sr); c = float(cr); break;
        case 1: s = float(cr); c = float(-sr); break;
        case 2: s = float(-sr); c = float(-cr); break;
        default: s = float(-cr); c = float(sr); break;
    }
}

// sin and cos evaluate only the kernel the quadrant needs.
float sin(float x) {
    const uint32_t ax = bits_of(x) & 0x7fffffffu;
    if (ax >= 0x7f800000u) return x - x;
    if (ax < 0x39800000u) return x;
    double r;
    const int n = reduce(x, r);
    const double v = (n & 1) ? cos_kernel(r) : sin_kernel(r);
    return float((n & 2) ? -v : v);
}

float cos(float x) {
    const uint32_t ax = bits_of(x) & 0x7fffffffu;
    if (ax >= 0x7f800000u) return x - x;
    if (ax < 0x39800000u) return 1.0f;
    double r;
    const int n = reduce(x, r);
    const double v = (n & 1) ? sin_kernel(r) : cos_kernel(r);
    return float(((n + 1) & 2) ? -v : v);
}

float tan(float x) {
    const uint32_t ax = bits_of(x) & 0x7fffffffu;
    if (ax >= 0x7f800000u) return x - x;
    if (ax < 0x39800000u) return x;
    double r;
    const int n = reduce(x, r);
    const double sr = sin_kernel(r), cr = cos_kernel(r);
    return float((n & 1) ? -cr / sr : sr / cr);
}

float atan(float x) {
    if (x != x) return x;
    return float(atan_d(x));  // atan_d returns +-pi/2 for infinities (2^66 and above)
}

float atan2(float y, float x) {
    if (x != x || y != y) return x + y;
    const bool yneg = std::signbit(y), xneg = std::signbit(x);
    const double ysign = yneg ? -1.0 : 1.0;
    if (y == 0.0f) return xneg ? float(ysign * kPi) : y;  // atan2(+-0, -0 or x<0) = +-pi, else +-0
    if (x == 0.0f) return float(ysign * kPio2);
    if (std::isinf(x)) {
        if (std::isinf(y)) return float(ysign * (xneg ? 3.0 * kPi / 4.0 : kPi / 4.0));
        return xneg ? float(ysign * kPi) : (yneg ? -0.0f : 0.0f);
    }
    if (std::isinf(y)) return float(ysign * kPio2);
    return float(atan2_d(y, x));
}

float asin(float x) {
    if (x != x) return x;
    const float ax = std::fabs(x);
    if (ax > 1.0f) return std::numeric_limits<float>::quiet_NaN();
    if (ax < 0x1p-12f) return x;
    if (ax == 1.0f) return float(x > 0 ? kPio2 : -kPio2);
    const double xd = x;
    return float(atan_d(xd / std::sqrt((1.0 - xd) * (1.0 + xd))));
}

float acos(float x) {
    if (x != x) return x;
    const float ax = std::fabs(x);
    if (ax > 1.0f) return std::numeric_limits<float>::quiet_NaN();
    if (x == 1.0f) return 0.0f;
    if (x == -1.0f) return float(kPi);
    if (x == 0.0f) return float(kPio2);
    const double xd = x;
    return float(atan2_d(std::sqrt((1.0 - xd) * (1.0 + xd)), xd));
}

float exp(float x) {
    if (x != x) return x;
    if (std::isinf(x)) return x > 0 ? x : 0.0f;
    return float(exp_d(x));
}

float log(float x) {
    if (x != x) return x;
    if (x < 0.0f) return std::numeric_limits<float>::quiet_NaN();
    if (x == 0.0f) return -std::numeric_limits<float>::infinity();
    if (std::isinf(x)) return x;
    if (x == 1.0f) return 0.0f;
    return float(log_d(x));  // a float subnormal is a normal double
}

float pow(float x, float y) {
    if (y == 0.0f || x == 1.0f) return 1.0f;
    if (x != x || y != y) return x + y;
    const bool yinf = std::isinf(y);
    const int yk = yinf ? 2 : integer_kind(y);
    const float ax = std::fabs(x);
    if (yinf) {
        if (ax == 1.0f) return 1.0f;  // (-1)^+-inf
        return (ax < 1.0f) == (y < 0) ? std::numeric_limits<float>::infinity() : 0.0f;
    }
    const bool neg = std::signbit(x) && yk == 1;  // the result's sign
    if (x == 0.0f || std::isinf(x)) {
        // 0^y: y < 0 gives infinity; inf^y: y > 0 gives infinity. The sign is x's for an odd integer y.
        const bool big = (x == 0.0f) == (y < 0);
        const float v = big ? std::numeric_limits<float>::infinity() : 0.0f;
        return neg ? -v : v;
    }
    if (std::signbit(x) && yk == 0) return std::numeric_limits<float>::quiet_NaN();
    const double v = exp_d(double(y) * log_d(ax));
    return float(neg ? -v : v);
}

float hypot(float x, float y) {
    if (std::isinf(x) || std::isinf(y)) return std::numeric_limits<float>::infinity();
    if (x != x || y != y) return x + y;
    const double xd = x, yd = y;
    return float(std::sqrt(xd * xd + yd * yd));  // the squares are exact; one rounding each for the sum and sqrt
}

}  // namespace radical::detmath
