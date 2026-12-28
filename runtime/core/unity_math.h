// The native halves of UnityEngine's math types (Quaternion, Vector3, Matrix4x4, Mathf) and
// UnityEngine.Random, as pure functions so they can be unit tested without a player
// (tests/core/unity_math_test.cpp). runtime/bindings/math.cpp binds them as icalls.
//
// Conventions follow Unity's: quaternions are (x, y, z, w), rotations are left-handed with
// Euler order z, then x, then y (q = qy * qx * qz), angles in the Internal_*Rad calls are radians,
// matrices are column-major (render/matrix.h).
#pragma once

#include <cmath>
#include <cstdint>

#include "core/det_math.h"
#include "core/math.h"

namespace radical::unity_math {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDeg2Rad = kPi / 180.0f;
constexpr float kRad2Deg = 180.0f / kPi;

inline float dot(const Vector3& a, const Vector3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vector3 cross(const Vector3& a, const Vector3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(const Vector3& v) { return std::sqrt(dot(v, v)); }
inline Vector3 scale(const Vector3& v, float s) { return {v.x * s, v.y * s, v.z * s}; }
inline Vector3 add(const Vector3& a, const Vector3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vector3 sub(const Vector3& a, const Vector3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vector3 normalized(const Vector3& v, float eps = 1e-12f) {
    const float l = length(v);
    return l > eps ? scale(v, 1.0f / l) : Vector3{0, 0, 0};
}

// Vector3.OrthoNormalize keeps the normal's direction, then removes it from the tangent.
inline void ortho_normalize(Vector3& normal, Vector3& tangent) {
    constexpr float eps = 1e-5f;
    const float n = length(normal);
    normal = n > eps ? scale(normal, 1 / n) : Vector3{1, 0, 0};
    tangent = sub(tangent, scale(normal, dot(normal, tangent)));
    const float t = length(tangent);
    if (t > eps) {
        tangent = scale(tangent, 1 / t);
    } else {
        // Unity picks a perpendicular in the yz plane near the z poles and in xy elsewhere.
        tangent = std::fabs(normal.z) > 0.70710678f ? normalized({0, -normal.z, normal.y})
                                                   : normalized({-normal.y, normal.x, 0});
    }
}

inline float qdot(const Quaternion& a, const Quaternion& b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; }

inline Quaternion qnormalize(const Quaternion& q) {
    float n = std::sqrt(qdot(q, q));
    if (n < 1e-5f) return {0, 0, 0, 1};
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

// Unity's AxisAngleToQuaternionSafe: an axis too short to normalise gives the identity.
inline Quaternion axis_angle(const Vector3& axis, float radians) {
    float len = length(axis);
    if (len <= 1e-6f) return {0, 0, 0, 1};
    const detmath::SinCos h = detmath::sincos(radians * 0.5f);
    float s = h.s / len;
    return {axis.x * s, axis.y * s, axis.z * s, h.c};
}

inline Quaternion from_euler_rad(const Vector3& e) {
    return axis_angle({0, 1, 0}, e.y) * axis_angle({1, 0, 0}, e.x) * axis_angle({0, 0, 1}, e.z);
}

// Quaternion.Inverse: the conjugate over the squared norm (a zero quaternion stays zero).
inline Quaternion inverse(const Quaternion& q) {
    float n = qdot(q, q);
    if (n == 0) return {0, 0, 0, 0};
    float s = 1.0f / n;
    return {-q.x * s, -q.y * s, -q.z * s, q.w * s};
}

// Quaternion.eulerAngles (radians here; the managed side converts and wraps to [0, 360)): the
// inverse of from_euler_rad, x from the rotated forward's pitch, with the gimbal-lock case
// (x = +-90 degrees) putting all of the remaining rotation into y.
inline Vector3 to_euler_rad(const Quaternion& qin) {
    Quaternion q = qnormalize(qin);
    // Rows of the rotation matrix that the decomposition needs.
    float m12 = 2 * (q.y * q.z - q.w * q.x);  // -sin(x)
    float m10 = 2 * (q.x * q.y + q.w * q.z);  // cos(x) sin(z)
    float m11 = 1 - 2 * (q.x * q.x + q.z * q.z);  // cos(x) cos(z)
    float sx = -m12;
    if (sx > 1) sx = 1;
    if (sx < -1) sx = -1;
    float y, z;
    // cos(x) from the row it scales, not from asin's input: near x = 90 degrees that keeps y and z exact
    // until cos(x) itself is lost in rounding.
    float cx = std::sqrt(m10 * m10 + m11 * m11);
    float x = detmath::atan2(sx, cx);
    if (cx > 1e-6f) {
        float m02 = 2 * (q.x * q.z + q.w * q.y);
        float m22 = 1 - 2 * (q.x * q.x + q.y * q.y);
        y = detmath::atan2(m02, m22);
        z = detmath::atan2(m10, m11);
    } else {
        // Gimbal lock (x = +-90 degrees): only y - z (or y + z) is defined; z is reported as 0.
        float m20 = 2 * (q.x * q.z - q.w * q.y);
        float m00 = 1 - 2 * (q.y * q.y + q.z * q.z);
        y = detmath::atan2(-m20, m00);
        z = 0;
    }
    return {x, y, z};
}

inline Quaternion lerp_unclamped(const Quaternion& a, const Quaternion& b, float t) {
    float s = qdot(a, b) < 0 ? -1.0f : 1.0f;  // the shorter way round
    Quaternion r{a.x + (b.x * s - a.x) * t, a.y + (b.y * s - a.y) * t, a.z + (b.z * s - a.z) * t,
                 a.w + (b.w * s - a.w) * t};
    return qnormalize(r);
}

inline Quaternion slerp_unclamped(const Quaternion& a, const Quaternion& bin, float t) {
    Quaternion b = bin;
    float d = qdot(a, b);
    if (d < 0) {
        d = -d;
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    if (d > 0.9995f) return lerp_unclamped(a, b, t);
    float theta = detmath::acos(d > 1 ? 1 : d);
    float st = detmath::sin(theta);
    float wa = detmath::sin((1 - t) * theta) / st, wb = detmath::sin(t * theta) / st;
    return qnormalize({a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb});
}

inline float clamp01(float t) { return t < 0 ? 0 : (t > 1 ? 1 : t); }

// Quaternion.FromToRotation: the shortest rotation taking `from`'s direction to `to`'s.
inline Quaternion from_to(const Vector3& from, const Vector3& to) {
    float lf = length(from), lt = length(to);
    if (lf < 1e-6f || lt < 1e-6f) return {0, 0, 0, 1};
    Vector3 f = scale(from, 1 / lf), t = scale(to, 1 / lt);
    float d = dot(f, t);
    // (cross, 1 + d) halves the angle exactly however small it is; only opposite vectors need an axis.
    if (d <= -1 + 1e-6f) {
        // Opposite: half a turn around any axis perpendicular to `from`.
        Vector3 axis = cross({1, 0, 0}, f);
        if (length(axis) < 1e-6f) axis = cross({0, 1, 0}, f);
        return axis_angle(axis, kPi);
    }
    Vector3 c = cross(f, t);
    return qnormalize({c.x, c.y, c.z, 1 + d});
}

// Quaternion.LookRotation: z along `forward`, y as close to `up` as it can be. A zero forward
// gives the identity (Unity logs "Look rotation viewing vector is zero").
inline Quaternion look_rotation(const Vector3& forward, const Vector3& up) {
    float lf = length(forward);
    if (lf < 1e-6f) return {0, 0, 0, 1};
    // The basis uses component division. Only the matrix conversion shares a
    // reciprocal. The last bit matters when scripts measure small angle changes.
    Vector3 z{forward.x / lf, forward.y / lf, forward.z / lf};
    Vector3 x = cross(up, z);
    float lx = length(x);
    if (lx < 1e-6f) return from_to({0, 0, 1}, z);  // up parallel to forward
    x = {x.x / lx, x.y / lx, x.z / lx};
    Vector3 y = cross(z, x);
    // Matrix (columns x, y, z) to quaternion. Choose the first largest diagonal on ties.
    float tr = x.x + y.y + z.z;
    Quaternion q;
    if (tr > 0) {
        float r = std::sqrt(tr + 1), s = 0.5f / r;
        q = {(y.z - z.y) * s, (z.x - x.z) * s, (x.y - y.x) * s, 0.5f * r};
    } else if (x.x >= y.y && x.x >= z.z) {
        float r = std::sqrt(x.x - y.y - z.z + 1), s = 0.5f / r;
        q = {0.5f * r, (y.x + x.y) * s, (z.x + x.z) * s, (y.z - z.y) * s};
    } else if (y.y >= z.z) {
        float r = std::sqrt(y.y - z.z - x.x + 1), s = 0.5f / r;
        q = {(y.x + x.y) * s, 0.5f * r, (z.y + y.z) * s, (z.x - x.z) * s};
    } else {
        float r = std::sqrt(z.z - x.x - y.y + 1), s = 0.5f / r;
        q = {(z.x + x.z) * s, (z.y + y.z) * s, 0.5f * r, (x.y - y.x) * s};
    }
    return qnormalize(q);
}

// Quaternion.ToAngleAxis (radians).
inline void to_axis_angle(const Quaternion& qin, Vector3* axis, float* radians) {
    Quaternion q = qnormalize(qin);
    float w = q.w > 1 ? 1 : (q.w < -1 ? -1 : q.w);
    *radians = 2 * detmath::acos(w);
    float s = std::sqrt(1 - w * w);
    if (s < 1e-6f) {
        *axis = {1, 0, 0};
    } else {
        *axis = {q.x / s, q.y / s, q.z / s};
    }
}

// Vector3.Slerp(Unclamped): direction by spherical interpolation, length linearly.
inline Vector3 slerp(const Vector3& a, const Vector3& b, float t) {
    float la = length(a), lb = length(b);
    if (la < 1e-6f || lb < 1e-6f) return add(a, scale(sub(b, a), t));
    float len = la + (lb - la) * t;
    Vector3 na = scale(a, 1 / la), nb = scale(b, 1 / lb);
    float d = dot(na, nb);
    if (d > 1 - 1e-6f) {
        // Nearly parallel: the directions lerped (the arc is a straight line at this scale), ending at b's.
        Vector3 n = add(na, scale(sub(nb, na), t));
        float ln = length(n);
        return scale(ln > 1e-6f ? scale(n, 1 / ln) : na, len);
    }
    Vector3 axis;
    if (d < -1 + 1e-6f) {
        axis = cross({1, 0, 0}, na);
        if (length(axis) < 1e-6f) axis = cross({0, 1, 0}, na);
    } else {
        axis = cross(na, nb);
    }
    float angle = detmath::acos(d < -1 ? -1 : (d > 1 ? 1 : d));
    return scale(rotate(axis_angle(axis, angle * t), na), len);
}

// Vector3.RotateTowards: turn `current` toward `target` by at most maxRadians, and change its
// length by at most maxMagnitude. A negative maxRadians turns away from the target, and stops at
// the opposite direction.
inline Vector3 rotate_towards(const Vector3& current, const Vector3& target, float max_radians, float max_magnitude) {
    float lc = length(current), lt = length(target);
    if (lc > 1e-6f && lt > 1e-6f) {
        Vector3 nc = scale(current, 1 / lc), nt = scale(target, 1 / lt);
        float d = dot(nc, nt);
        float angle = detmath::acos(d < -1 ? -1 : (d > 1 ? 1 : d));
        float len = lc + std::fmax(-max_magnitude, std::fmin(max_magnitude, lt - lc));
        if (max_radians >= 0 && angle <= max_radians) return scale(nt, len);
        // Away from the target: at most as far as its opposite.
        float turn = max_radians >= 0 ? max_radians : std::fmax(max_radians, angle - kPi);
        Vector3 axis = cross(nc, nt);
        if (length(axis) < 1e-6f) {
            axis = cross({1, 0, 0}, nc);
            if (length(axis) < 1e-6f) axis = cross({0, 1, 0}, nc);
        }
        return scale(rotate(axis_angle(axis, turn), nc), len);
    }
    // A zero vector: move toward the target by magnitude only.
    Vector3 diff = sub(target, current);
    float ld = length(diff);
    if (ld <= max_magnitude || ld == 0) return target;
    return add(current, scale(diff, max_magnitude / ld));
}

// Mathf.PerlinNoise: 2D gradient noise in about [0, 1] (Ken Perlin's improved noise with the
// reference permutation, scaled and offset as Unity does). Unity's own table is not public, so
// values differ from Unity's, but the shape (smooth, 0.5 at integer lattice points) is the same.
float perlin_noise(float x, float y);

// Mathf.FloatToHalf / HalfToFloat (IEEE 754 binary16, round to nearest even).
uint16_t float_to_half(float f);
float half_to_float(uint16_t h);

// Mathf.NextPowerOfTwo / ClosestPowerOfTwo / IsPowerOfTwo: exact two's-complement Unity semantics
// (0 and negative values yield 0 except INT32_MIN which wraps to INT32_MIN; values > 2^30 wrap to INT32_MIN).
inline int32_t next_power_of_two(int32_t value) {
    int32_t v = static_cast<int32_t>(static_cast<uint32_t>(value) - 1u);
    v |= v >> 16;
    v |= v >> 8;
    v |= v >> 4;
    v |= v >> 2;
    v |= v >> 1;
    return static_cast<int32_t>(static_cast<uint32_t>(v) + 1u);
}

inline bool is_power_of_two(int32_t value) {
    const uint32_t u = static_cast<uint32_t>(value);
    return (u & (u - 1u)) == 0;
}

inline int32_t closest_power_of_two(int32_t value) {
    const int32_t next = next_power_of_two(value);
    const int32_t prev = next >> 1;
    const int32_t d_prev = static_cast<int32_t>(static_cast<uint32_t>(value) - static_cast<uint32_t>(prev));
    const int32_t d_next = static_cast<int32_t>(static_cast<uint32_t>(next) - static_cast<uint32_t>(value));
    return d_prev < d_next ? prev : next;
}

inline float gamma_to_linear(float v) {
    if (v <= 0.04045f) return v / 12.92f;
    if (v < 1) return detmath::pow((v + 0.055f) / 1.055f, 2.4f);
    return detmath::pow(v, 2.2f);
}
inline float linear_to_gamma(float v) {
    if (v <= 0) return 0;
    if (v <= 0.0031308f) return 12.92f * v;
    if (v < 1) return 1.055f * detmath::pow(v, 0.4166667f) - 0.055f;
    return detmath::pow(v, 0.45454545f);
}

// UnityEngine.Random: Xorshift128, with Unity's seeding (each word from the previous one by
// 1812433253 * w + 1) and its Random.State layout (s0..s3).
struct RandomState {
    uint32_t s[4];
};

// Replay format: the four state dump words in order. Parse into a temporary so
// a malformed capture never replaces even part of a running generator.
inline bool parse_random_state(const char* text, RandomState& out) {
    if (!text) return false;
    RandomState parsed{};
    for (int i = 0; i < 4; ++i) {
        if (i && *text++ != ',') return false;
        for (int j = 0; j < 8; ++j) {
            const char c = *text++;
            uint32_t digit;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else return false;
            parsed.s[i] = (parsed.s[i] << 4) | digit;
        }
    }
    if (*text || !(parsed.s[0] | parsed.s[1] | parsed.s[2] | parsed.s[3])) return false;
    out = parsed;
    return true;
}

RandomState random_seeded(int32_t seed);
uint32_t random_next(RandomState& st);
// How Unity turns one Xorshift word into floats (matched against values captured from Unity):
// t = (word & 0x7fffff) / 8388607; Random.value is t, Random.Range(min, max) is t * min + (1 - t) * max.
float random_word_to_value(uint32_t word);
float random_word_to_range(uint32_t word, float min, float max);
// A float in [0, 1], both ends included (Random.value).
float random_value(RandomState& st);
// Random.Range(float, float): in [min, max], both ends included, either order.
float random_range(RandomState& st, float min, float max);
// Random.rotation: four draws in [-1, 1], normalized (the identity when they nearly cancel). Not uniform;
// Random.rotationUniform is.
Quaternion random_rotation(RandomState& st);
Quaternion random_rotation_uniform(RandomState& st);
// Random.Range(int, int): in [min, max) (or (max, min] when min > max); min when they are equal.
int32_t random_range_int(RandomState& st, int32_t min, int32_t max);

// Matrix4x4.inverse of a column-major 4x4: a singular matrix gives the zero matrix, as in Unity.
void matrix_inverse(const float in[16], float out[16]);
// Matrix4x4.Inverse3DAffine: the inverse of an affine matrix (the bottom row 0 0 0 1). False for a
// singular 3x3 part, and then `out` is a copy of `in`.
bool matrix_inverse_3d_affine(const float in[16], float out[16]);

}  // namespace radical::unity_math
