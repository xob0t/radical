// 4x4 matrices with UnityEngine.Matrix4x4's memory layout: column-major, element (row r,
// column c) at m[c * 4 + r]. That is also how Unity's D3D shaders expect them in constant
// buffers (HLSL's default column_major packing), so they are copied as they are.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "core/det_math.h"
#include "core/math.h"

namespace radical::render {

struct Matrix4 {
    float m[16];
    float& at(int r, int c) { return m[c * 4 + r]; }
    float at(int r, int c) const { return m[c * 4 + r]; }

    static Matrix4 identity() {
        Matrix4 o{};
        o.m[0] = o.m[5] = o.m[10] = o.m[15] = 1;
        return o;
    }
    bool is_identity() const {
        return m[12] == 0.0f && m[13] == 0.0f && m[14] == 0.0f && m[0] == 1.0f && m[5] == 1.0f &&
               m[10] == 1.0f && m[15] == 1.0f && m[1] == 0.0f && m[2] == 0.0f && m[3] == 0.0f &&
               m[4] == 0.0f && m[6] == 0.0f && m[7] == 0.0f && m[8] == 0.0f && m[9] == 0.0f && m[11] == 0.0f;
    }
    bool bit_equals(const Matrix4& o) const {
        uint32_t ua[16], ub[16];
        std::memcpy(ua, m, sizeof(ua));
        std::memcpy(ub, o.m, sizeof(ub));
        uint32_t diff = 0;
        for (int i = 0; i < 16; ++i) diff |= (ua[i] ^ ub[i]);
        return diff == 0;
    }
    static Matrix4 scale(float x, float y, float z) {
        Matrix4 o = identity();
        o.m[0] = x;
        o.m[5] = y;
        o.m[10] = z;
        return o;
    }
    // Matrix4x4.TRS.
    static Matrix4 trs(const Vector3& t, const Quaternion& q, const Vector3& s) {
        float x = q.x * 2, y = q.y * 2, z = q.z * 2;
        float xx = q.x * x, yy = q.y * y, zz = q.z * z, xy = q.x * y, xz = q.x * z, yz = q.y * z;
        float wx = q.w * x, wy = q.w * y, wz = q.w * z;
        Matrix4 o{};
        o.at(0, 0) = (1 - (yy + zz)) * s.x;
        o.at(1, 0) = (xy + wz) * s.x;
        o.at(2, 0) = (xz - wy) * s.x;
        o.at(0, 1) = (xy - wz) * s.y;
        o.at(1, 1) = (1 - (xx + zz)) * s.y;
        o.at(2, 1) = (yz + wx) * s.y;
        o.at(0, 2) = (xz + wy) * s.z;
        o.at(1, 2) = (yz - wx) * s.z;
        o.at(2, 2) = (1 - (xx + yy)) * s.z;
        o.at(0, 3) = t.x;
        o.at(1, 3) = t.y;
        o.at(2, 3) = t.z;
        o.at(3, 3) = 1;
        return o;
    }
    // Matrix4x4.Ortho: OpenGL-style, z to [-1, 1].
    static Matrix4 ortho(float l, float r, float b, float t, float n, float f) {
        Matrix4 o = identity();
        o.at(0, 0) = 2 / (r - l);
        o.at(1, 1) = 2 / (t - b);
        o.at(2, 2) = -2 / (f - n);
        o.at(0, 3) = -(r + l) / (r - l);
        o.at(1, 3) = -(t + b) / (t - b);
        o.at(2, 3) = -(f + n) / (f - n);
        return o;
    }
    // Matrix4x4.Perspective (fov in degrees).
    static Matrix4 perspective(float fov, float aspect, float n, float f) {
        Matrix4 o{};
        float cot = 1.0f / detmath::tan(fov * 3.14159265358979f / 360.0f);
        o.at(0, 0) = cot / aspect;
        o.at(1, 1) = cot;
        o.at(2, 2) = (f + n) / (n - f);
        o.at(2, 3) = 2 * f * n / (n - f);
        o.at(3, 2) = -1;
        return o;
    }

    Matrix4 operator*(const Matrix4& b) const {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        // Cortex-A9 NEONv1: unfused vmulq/vmlaq matches left-to-right IEEE-754 float32 rounding.
        const float32x4_t a0 = vld1q_f32(m + 0);
        const float32x4_t a1 = vld1q_f32(m + 4);
        const float32x4_t a2 = vld1q_f32(m + 8);
        const float32x4_t a3 = vld1q_f32(m + 12);
        Matrix4 o;
        for (int c = 0; c < 4; ++c) {
            const float32x4_t bc = vld1q_f32(b.m + c * 4);
            const float32x2_t blo = vget_low_f32(bc);
            const float32x2_t bhi = vget_high_f32(bc);
            float32x4_t col = vmulq_lane_f32(a0, blo, 0);
            col = vmlaq_lane_f32(col, a1, blo, 1);
            col = vmlaq_lane_f32(col, a2, bhi, 0);
            col = vmlaq_lane_f32(col, a3, bhi, 1);
            vst1q_f32(o.m + c * 4, col);
        }
        return o;
#else
        Matrix4 o{};
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++) {
                float s = 0;
                for (int k = 0; k < 4; k++) s += at(r, k) * b.at(k, c);
                o.at(r, c) = s;
            }
        return o;
#endif
    }
    // Fast (*this) * b when b is affine (bottom row [0, 0, 0, 1]), with an axis-aligned
    // (diagonal + translation) sub-path and affine-LHS row-3 elision. Falls back to (*this) * b.
    Matrix4 mul_affine(const Matrix4& b) const {
        if (b.m[3] != 0.0f || b.m[7] != 0.0f || b.m[11] != 0.0f || b.m[15] != 1.0f) return (*this) * b;
        const float* a = m;
        const bool lhs_affine = (a[3] == 0.0f && a[7] == 0.0f && a[11] == 0.0f && a[15] == 1.0f);
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const float32x4_t a0 = vld1q_f32(a + 0);
        const float32x4_t a1 = vld1q_f32(a + 4);
        const float32x4_t a2 = vld1q_f32(a + 8);
        const float32x4_t a3 = vld1q_f32(a + 12);
        Matrix4 o;
        if (b.m[1] == 0.0f && b.m[2] == 0.0f && b.m[4] == 0.0f && b.m[6] == 0.0f && b.m[8] == 0.0f &&
            b.m[9] == 0.0f) {
            vst1q_f32(o.m + 0, vmulq_n_f32(a0, b.m[0]));
            vst1q_f32(o.m + 4, vmulq_n_f32(a1, b.m[5]));
            vst1q_f32(o.m + 8, vmulq_n_f32(a2, b.m[10]));
            const float32x4_t b3 = vld1q_f32(b.m + 12);
            const float32x2_t tlo = vget_low_f32(b3);
            const float32x2_t thi = vget_high_f32(b3);
            float32x4_t c3 = vmulq_lane_f32(a0, tlo, 0);
            c3 = vmlaq_lane_f32(c3, a1, tlo, 1);
            c3 = vmlaq_lane_f32(c3, a2, thi, 0);
            c3 = vaddq_f32(c3, a3);
            vst1q_f32(o.m + 12, c3);
        } else {
            for (int c = 0; c < 3; ++c) {
                const float32x4_t bc = vld1q_f32(b.m + c * 4);
                const float32x2_t blo = vget_low_f32(bc);
                const float32x2_t bhi = vget_high_f32(bc);
                float32x4_t col = vmulq_lane_f32(a0, blo, 0);
                col = vmlaq_lane_f32(col, a1, blo, 1);
                col = vmlaq_lane_f32(col, a2, bhi, 0);
                vst1q_f32(o.m + c * 4, col);
            }
            const float32x4_t b3 = vld1q_f32(b.m + 12);
            const float32x2_t tlo = vget_low_f32(b3);
            const float32x2_t thi = vget_high_f32(b3);
            float32x4_t c3 = vmulq_lane_f32(a0, tlo, 0);
            c3 = vmlaq_lane_f32(c3, a1, tlo, 1);
            c3 = vmlaq_lane_f32(c3, a2, thi, 0);
            c3 = vaddq_f32(c3, a3);
            vst1q_f32(o.m + 12, c3);
        }
        if (lhs_affine) {
            o.m[3] = 0.0f;
            o.m[7] = 0.0f;
            o.m[11] = 0.0f;
            o.m[15] = 1.0f;
        }
        return o;
#else
        const int rows = lhs_affine ? 3 : 4;
        Matrix4 o{};
        if (b.m[1] == 0.0f && b.m[2] == 0.0f && b.m[4] == 0.0f && b.m[6] == 0.0f && b.m[8] == 0.0f &&
            b.m[9] == 0.0f) {
            const float sx = b.m[0], sy = b.m[5], sz = b.m[10];
            const float tx = b.m[12], ty = b.m[13], tz = b.m[14];
            for (int r = 0; r < rows; ++r) {
                const float a0 = a[r], a1 = a[4 + r], a2 = a[8 + r], a3 = a[12 + r];
                o.m[r] = a0 * sx;
                o.m[4 + r] = a1 * sy;
                o.m[8 + r] = a2 * sz;
                o.m[12 + r] = a0 * tx + a1 * ty + a2 * tz + a3;
            }
        } else {
            for (int r = 0; r < rows; ++r) {
                const float a0 = a[r], a1 = a[4 + r], a2 = a[8 + r], a3 = a[12 + r];
                o.m[r] = a0 * b.m[0] + a1 * b.m[1] + a2 * b.m[2];
                o.m[4 + r] = a0 * b.m[4] + a1 * b.m[5] + a2 * b.m[6];
                o.m[8 + r] = a0 * b.m[8] + a1 * b.m[9] + a2 * b.m[10];
                o.m[12 + r] = a0 * b.m[12] + a1 * b.m[13] + a2 * b.m[14] + a3;
            }
        }
        if (lhs_affine) o.m[15] = 1.0f;
        return o;
#endif
    }
    Vector3 point(const Vector3& p) const {  // affine transform of a point
        return {at(0, 0) * p.x + at(0, 1) * p.y + at(0, 2) * p.z + at(0, 3),
                at(1, 0) * p.x + at(1, 1) * p.y + at(1, 2) * p.z + at(1, 3),
                at(2, 0) * p.x + at(2, 1) * p.y + at(2, 2) * p.z + at(2, 3)};
    }
    Vector3 vector(const Vector3& v) const {  // linear part only (rotation and scale, no translation)
        return {at(0, 0) * v.x + at(0, 1) * v.y + at(0, 2) * v.z,
                at(1, 0) * v.x + at(1, 1) * v.y + at(1, 2) * v.z,
                at(2, 0) * v.x + at(2, 1) * v.y + at(2, 2) * v.z};
    }
    Matrix4 inverse() const {
        const float* a = m;
        // Fast paths for 2D/axis-aligned affine transforms (covers nearly all 2D sprite/tile/UI transforms).
        if (a[3] == 0.0f && a[7] == 0.0f && a[11] == 0.0f && a[15] == 1.0f &&
            a[2] == 0.0f && a[6] == 0.0f && a[8] == 0.0f && a[9] == 0.0f) {
            if (a[1] == 0.0f && a[4] == 0.0f) {
                if ((a[0] == 1.0f || a[0] == -1.0f) && (a[5] == 1.0f || a[5] == -1.0f) &&
                    (a[10] == 1.0f || a[10] == -1.0f)) {
                    Matrix4 o{};
                    o.m[0] = a[0];
                    o.m[5] = a[5];
                    o.m[10] = a[10];
                    o.m[12] = -a[12] * a[0];
                    o.m[13] = -a[13] * a[5];
                    o.m[14] = -a[14] * a[10];
                    o.m[15] = 1.0f;
                    return o;
                }
                if (a[0] != 0.0f && a[5] != 0.0f && a[10] != 0.0f) {
                    const float ix = 1.0f / a[0], iy = 1.0f / a[5], iz = 1.0f / a[10];
                    const float tx = -a[12] * ix, ty = -a[13] * iy, tz = -a[14] * iz;
                    if (std::isfinite(ix) && std::isfinite(iy) && std::isfinite(iz) &&
                        std::isfinite(tx) && std::isfinite(ty) && std::isfinite(tz)) {
                        Matrix4 o{};
                        o.m[0] = ix;
                        o.m[5] = iy;
                        o.m[10] = iz;
                        o.m[12] = tx;
                        o.m[13] = ty;
                        o.m[14] = tz;
                        o.m[15] = 1.0f;
                        return o;
                    }
                }
            } else if (a[10] != 0.0f) {
                const float det2 = a[0] * a[5] - a[1] * a[4];
                if (det2 != 0.0f && std::isfinite(det2)) {
                    const float idet2 = 1.0f / det2;
                    const float iz = 1.0f / a[10];
                    if (std::isfinite(idet2) && std::isfinite(iz)) {
                        const float i00 = a[5] * idet2, i10 = -a[1] * idet2;
                        const float i01 = -a[4] * idet2, i11 = a[0] * idet2;
                        const float tx = -(i00 * a[12] + i01 * a[13]);
                        const float ty = -(i10 * a[12] + i11 * a[13]);
                        const float tz = -a[14] * iz;
                        if (std::isfinite(i00) && std::isfinite(i10) && std::isfinite(i01) && std::isfinite(i11) &&
                            std::isfinite(tx) && std::isfinite(ty) && std::isfinite(tz)) {
                            Matrix4 o{};
                            o.m[0] = i00;
                            o.m[1] = i10;
                            o.m[4] = i01;
                            o.m[5] = i11;
                            o.m[10] = iz;
                            o.m[12] = tx;
                            o.m[13] = ty;
                            o.m[14] = tz;
                            o.m[15] = 1.0f;
                            return o;
                        }
                    }
                }
            }
        }
        // General 4x4 cofactor inversion (bit-exact across gameplay physics/transform callers).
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
        Matrix4 o{};
        if (det == 0) return identity();
        det = 1.0f / det;
        for (int i = 0; i < 16; i++) o.m[i] = inv[i] * det;
        return o;
    }

    // Fast path for 3D render/draw affine matrices (bottom row [0, 0, 0, 1]): inverts the upper-left 3x3 +
    // translation in 39 muls + 1 div instead of the general 4x4 cofactor expansion (~112 muls), falling back to
    // inverse() for projective/degenerate matrices. Kept separate from inverse() so gameplay physics/transform
    // callers preserve bit-exact 4x4 cofactor rounding.
    Matrix4 inverse_affine() const {
        const float* a = m;
        if (a[3] == 0.0f && a[7] == 0.0f && a[11] == 0.0f && a[15] == 1.0f) {
            const float c00 = a[5] * a[10] - a[6] * a[9];
            const float c01 = a[6] * a[8] - a[4] * a[10];
            const float c02 = a[4] * a[9] - a[5] * a[8];
            const float det3 = a[0] * c00 + a[1] * c01 + a[2] * c02;
            if (det3 != 0.0f && std::isfinite(det3)) {
                const float idet = 1.0f / det3;
                if (std::isfinite(idet)) {
                    const float i00 = c00 * idet;
                    const float i01 = c01 * idet;
                    const float i02 = c02 * idet;
                    const float i10 = (a[2] * a[9] - a[1] * a[10]) * idet;
                    const float i11 = (a[0] * a[10] - a[2] * a[8]) * idet;
                    const float i12 = (a[1] * a[8] - a[0] * a[9]) * idet;
                    const float i20 = (a[1] * a[6] - a[2] * a[5]) * idet;
                    const float i21 = (a[2] * a[4] - a[0] * a[6]) * idet;
                    const float i22 = (a[0] * a[5] - a[1] * a[4]) * idet;
                    const float tx = -(i00 * a[12] + i01 * a[13] + i02 * a[14]);
                    const float ty = -(i10 * a[12] + i11 * a[13] + i12 * a[14]);
                    const float tz = -(i20 * a[12] + i21 * a[13] + i22 * a[14]);
                    if (std::isfinite(tx) && std::isfinite(ty) && std::isfinite(tz)) {
                        Matrix4 o{};
                        o.m[0] = i00;  o.m[1] = i10;  o.m[2] = i20;
                        o.m[4] = i01;  o.m[5] = i11;  o.m[6] = i21;
                        o.m[8] = i02;  o.m[9] = i12;  o.m[10] = i22;
                        o.m[12] = tx;  o.m[13] = ty;  o.m[14] = tz;
                        o.m[15] = 1.0f;
                        return o;
                    }
                }
            }
        }
        return inverse();
    }
};
static_assert(sizeof(Matrix4) == 64, "UnityEngine.Matrix4x4 is 64 bytes");

// Upper-left 3x3 determinant of a column-major 4x4 matrix (negative for odd-negative scale /
// mirrored transforms that flip triangle winding and unity_WorldTransformParams.w).
inline float matrix_det3(const Matrix4& w) {
    return w.m[0] * (w.m[5] * w.m[10] - w.m[9] * w.m[6]) -
           w.m[4] * (w.m[1] * w.m[10] - w.m[9] * w.m[2]) +
           w.m[8] * (w.m[1] * w.m[6] - w.m[5] * w.m[2]);
}

// GL.GetGPUProjectionMatrix for D3D11: z from [-1, 1] to reversed [1, 0], and y flipped when
// rendering into a texture (so v = 0 stays the bottom row of the image).
inline Matrix4 gpu_projection(const Matrix4& p, bool into_texture) {
    Matrix4 o = p;
    for (int c = 0; c < 4; c++) {
        if (into_texture) o.at(1, c) = -p.at(1, c);
        o.at(2, c) = -0.5f * p.at(2, c) + 0.5f * p.at(3, c);
    }
    return o;
}

}  // namespace radical::render
