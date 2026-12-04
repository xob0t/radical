// See unity_math.h.
#include "core/unity_math.h"

#include <cstring>

namespace radical::unity_math {

namespace {

// Ken Perlin's reference permutation (improved noise, 2002), repeated to 512 entries.
const uint8_t kPerm[256] = {
    151, 160, 137, 91,  90,  15,  131, 13,  201, 95,  96,  53,  194, 233, 7,   225, 140, 36,  103, 30,  69,  142,
    8,   99,  37,  240, 21,  10,  23,  190, 6,   148, 247, 120, 234, 75,  0,   26,  197, 62,  94,  252, 219, 203,
    117, 35,  11,  32,  57,  177, 33,  88,  237, 149, 56,  87,  174, 20,  125, 136, 171, 168, 68,  175, 74,  165,
    71,  134, 139, 48,  27,  166, 77,  146, 158, 231, 83,  111, 229, 122, 60,  211, 133, 230, 220, 105, 92,  41,
    55,  46,  245, 40,  244, 102, 143, 54,  65,  25,  63,  161, 1,   216, 80,  73,  209, 76,  132, 187, 208, 89,
    18,  169, 200, 196, 135, 130, 116, 188, 159, 86,  164, 100, 109, 198, 173, 186, 3,   64,  52,  217, 226, 250,
    124, 123, 5,   202, 38,  147, 118, 126, 255, 82,  85,  212, 207, 206, 59,  227, 47,  16,  58,  17,  182, 189,
    28,  42,  223, 183, 170, 213, 119, 248, 152, 2,   44,  154, 163, 70,  221, 153, 101, 155, 167, 43,  172, 9,
    129, 22,  39,  253, 19,  98,  108, 110, 79,  113, 224, 232, 178, 185, 112, 104, 218, 246, 97,  228, 251, 34,
    242, 193, 238, 210, 144, 12,  191, 179, 162, 241, 81,  51,  145, 235, 249, 14,  239, 107, 49,  192, 214, 31,
    181, 199, 106, 157, 184, 84,  204, 176, 115, 121, 50,  45,  127, 4,   150, 254, 138, 236, 205, 93,  222, 114,
    67,  29,  24,  72,  243, 141, 128, 195, 78,  66,  215, 61,  156, 180};

inline int perm(int i) { return kPerm[i & 255]; }
inline float fade(float t) { return t * t * t * (t * (t * 6 - 15) + 10); }
inline float lerp(float t, float a, float b) { return a + t * (b - a); }
inline float grad(int hash, float x, float y) {
    switch (hash & 7) {
        case 0: return x + y;
        case 1: return -x + y;
        case 2: return x - y;
        case 3: return -x - y;
        case 4: return x;
        case 5: return -x;
        case 6: return y;
        default: return -y;
    }
}

}  // namespace

float perlin_noise(float x, float y) {
    float fx = std::floor(x), fy = std::floor(y);
    int xi = int(int64_t(fx) & 255), yi = int(int64_t(fy) & 255);
    x -= fx;
    y -= fy;
    float u = fade(x), v = fade(y);
    int a = perm(xi) + yi, b = perm(xi + 1) + yi;
    float n = lerp(v, lerp(u, grad(perm(a), x, y), grad(perm(b), x - 1, y)),
                   lerp(u, grad(perm(a + 1), x, y - 1), grad(perm(b + 1), x - 1, y - 1)));
    // 2D improved noise lies in about [-1, 1]; Unity's PerlinNoise is in about [0, 1].
    return (n + 1) * 0.5f;
}

uint16_t float_to_half(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = int32_t((bits >> 23) & 0xff);
    uint32_t mant = bits & 0x7fffffu;
    if (exp == 0xff) return uint16_t(sign | 0x7c00u | (mant ? 0x200u : 0));  // inf / nan
    int32_t e = exp - 127 + 15;
    if (e >= 0x1f) return uint16_t(sign | 0x7c00u);  // overflow to inf
    if (e <= 0) {
        if (e < -10) return uint16_t(sign);  // underflow to zero
        mant |= 0x800000u;
        uint32_t shift = uint32_t(14 - e);
        uint32_t half = mant >> shift;
        uint32_t rem = mant & ((1u << shift) - 1);
        uint32_t mid = 1u << (shift - 1);
        if (rem > mid || (rem == mid && (half & 1))) half++;
        return uint16_t(sign | half);
    }
    uint32_t half = sign | (uint32_t(e) << 10) | (mant >> 13);
    uint32_t rem = mant & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (half & 1))) half++;  // may carry into the exponent: correct
    return uint16_t(half);
}

float half_to_float(uint16_t h) {
    uint32_t sign = uint32_t(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1f;
    uint32_t mant = h & 0x3ffu;
    uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 15 + 1;
            while (!(mant & 0x400u)) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x3ffu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 0x1f) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

RandomState random_seeded(int32_t seed) {
    RandomState st;
    st.s[0] = uint32_t(seed);
    for (int i = 1; i < 4; i++) st.s[i] = st.s[i - 1] * 1812433253u + 1u;
    return st;
}

uint32_t random_next(RandomState& st) {
    uint32_t t = st.s[0] ^ (st.s[0] << 11);
    st.s[0] = st.s[1];
    st.s[1] = st.s[2];
    st.s[2] = st.s[3];
    st.s[3] = st.s[3] ^ (st.s[3] >> 19) ^ t ^ (t >> 8);
    return st.s[3];
}

float random_value(RandomState& st) { return float(random_next(st) & 0x7fffffu) * (1.0f / 8388607.0f); }

float random_range(RandomState& st, float min, float max) {
    float t = random_value(st);
    return min + (max - min) * t;
}

int32_t random_range_int(RandomState& st, int32_t min, int32_t max) {
    if (min < max) return int32_t(int64_t(min) + int64_t(random_next(st) % uint32_t(int64_t(max) - int64_t(min))));
    if (min > max) return int32_t(int64_t(min) - int64_t(random_next(st) % uint32_t(int64_t(min) - int64_t(max))));
    return min;
}

}  // namespace radical::unity_math
