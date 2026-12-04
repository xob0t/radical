// Small vector helpers for the particle simulation and its drawing.
#pragma once

#include <cmath>
#include <cstdint>

#include "core/math.h"

namespace radical::particles {

inline Vector3 operator+(Vector3 a, Vector3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vector3 operator-(Vector3 a, Vector3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vector3 operator*(Vector3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vector3 mul(Vector3 a, Vector3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline float dot(Vector3 a, Vector3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vector3 cross(Vector3 a, Vector3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(Vector3 a) { return std::sqrt(dot(a, a)); }
inline Vector3 normalized(Vector3 a) {
    const float l = length(a);
    return l > 1e-12f ? a * (1.0f / l) : Vector3{0, 0, 0};
}

// A 3x3 matrix by columns.
struct Mat3 {
    Vector3 c0{1, 0, 0}, c1{0, 1, 0}, c2{0, 0, 1};
    Vector3 operator*(Vector3 v) const { return c0 * v.x + c1 * v.y + c2 * v.z; }
    Mat3 operator*(const Mat3& b) const { return from_columns((*this) * b.c0, (*this) * b.c1, (*this) * b.c2); }
    Mat3 transposed() const {
        return from_columns({c0.x, c1.x, c2.x}, {c0.y, c1.y, c2.y}, {c0.z, c1.z, c2.z});
    }
    static Mat3 from_columns(Vector3 a, Vector3 b, Vector3 c) {
        Mat3 m;
        m.c0 = a;
        m.c1 = b;
        m.c2 = c;
        return m;
    }
    static Mat3 diagonal(Vector3 s) { return from_columns({s.x, 0, 0}, {0, s.y, 0}, {0, 0, s.z}); }
    static Mat3 rotation(const Quaternion& q) {
        return from_columns(rotate(q, Vector3{1, 0, 0}), rotate(q, Vector3{0, 1, 0}), rotate(q, Vector3{0, 0, 1}));
    }
};

// A random in [0, 1) fixed by a particle's seed and what it is for.
inline float rand01(uint32_t seed, uint32_t salt) {
    uint32_t h = seed ^ (salt * 0x9e3779b9u);
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return float(h >> 8) * (1.0f / 16777216.0f);
}

}  // namespace radical::particles
