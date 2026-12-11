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

float random_word_to_value(uint32_t word) { return float(word & 0x7fffffu) * (1.0f / 8388607.0f); }

float random_word_to_range(uint32_t word, float min, float max) {
    float t = random_word_to_value(word);
    return t * min + (1.0f - t) * max;
}

float random_value(RandomState& st) { return random_word_to_value(random_next(st)); }

float random_range(RandomState& st, float min, float max) { return random_word_to_range(random_next(st), min, max); }

Quaternion random_rotation(RandomState& st) {
    Quaternion q;
    q.x = random_range(st, -1, 1);
    q.y = random_range(st, -1, 1);
    q.z = random_range(st, -1, 1);
    q.w = random_range(st, -1, 1);
    // Unity returns the representative with w >= 0 (tests/conformance random-shapes).
    q = qnormalize(q);
    if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
    return q;
}

Quaternion random_rotation_uniform(RandomState& st) {
    // Shoemake's uniform random rotation.
    float u1 = random_value(st), u2 = random_value(st), u3 = random_value(st);
    float a = std::sqrt(1 - u1), b = std::sqrt(u1);
    return {a * detmath::sin(2 * kPi * u2), a * detmath::cos(2 * kPi * u2), b * detmath::sin(2 * kPi * u3),
            b * detmath::cos(2 * kPi * u3)};
}

void matrix_inverse(const float a[16], float out[16]) {
    float inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (det == 0) {
        for (int i = 0; i < 16; i++) out[i] = 0;
        return;
    }
    det = 1.0f / det;
    for (int i = 0; i < 16; i++) out[i] = inv[i] * det;
}

bool matrix_inverse_3d_affine(const float m[16], float out[16]) {
    // Column-major: element (r, c) at m[c * 4 + r].
    auto at = [&](int r, int c) { return m[c * 4 + r]; };
    float c00 = at(1, 1) * at(2, 2) - at(1, 2) * at(2, 1);
    float c01 = at(1, 2) * at(2, 0) - at(1, 0) * at(2, 2);
    float c02 = at(1, 0) * at(2, 1) - at(1, 1) * at(2, 0);
    float det = at(0, 0) * c00 + at(0, 1) * c01 + at(0, 2) * c02;
    if (std::fabs(det) < 1e-30f) {
        for (int i = 0; i < 16; i++) out[i] = m[i];
        return false;
    }
    float s = 1.0f / det;
    float r[3][3];
    r[0][0] = c00 * s;
    r[1][0] = c01 * s;
    r[2][0] = c02 * s;
    r[0][1] = (at(0, 2) * at(2, 1) - at(0, 1) * at(2, 2)) * s;
    r[1][1] = (at(0, 0) * at(2, 2) - at(0, 2) * at(2, 0)) * s;
    r[2][1] = (at(0, 1) * at(2, 0) - at(0, 0) * at(2, 1)) * s;
    r[0][2] = (at(0, 1) * at(1, 2) - at(0, 2) * at(1, 1)) * s;
    r[1][2] = (at(0, 2) * at(1, 0) - at(0, 0) * at(1, 2)) * s;
    r[2][2] = (at(0, 0) * at(1, 1) - at(0, 1) * at(1, 0)) * s;
    const float tx = at(0, 3), ty = at(1, 3), tz = at(2, 3);
    for (int row = 0; row < 3; row++) {
        for (int c = 0; c < 3; c++) out[c * 4 + row] = r[row][c];
        out[12 + row] = -(r[row][0] * tx + r[row][1] * ty + r[row][2] * tz);
    }
    out[3] = out[7] = out[11] = 0;
    out[15] = 1;
    return true;
}

int32_t random_range_int(RandomState& st, int32_t min, int32_t max) {
    if (min < max) return int32_t(int64_t(min) + int64_t(random_next(st) % uint32_t(int64_t(max) - int64_t(min))));
    if (min > max) return int32_t(int64_t(min) - int64_t(random_next(st) % uint32_t(int64_t(min) - int64_t(max))));
    return min;
}

}  // namespace radical::unity_math
