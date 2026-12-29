// Icalls of UnityEngine's math types and UnityEngine.Random: the parts Unity 6 keeps native.
// The math itself is in core/unity_math.h (unit tested); this file binds it.
//
// Stubs here break games quietly: a zero quaternion from AngleAxis turns a sprite drawn through a
// rotation matrix into a zero-scale one that is never seen, a stubbed Random.Range makes every random
// choice the same (0 or min), and stubbed Quaternion.Inverse / LookRotation give Cinemachine's cameras
// zero rotations.
//
// Unity 6000.3 renamed most of these to Internal_*; 6000.0 games still call the older names, so both
// are bound to the same functions.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "bindings/marshal.h"
#include "core/det_math.h"
#include "core/log.h"
#include "core/math.h"
#include "core/unity_math.h"
#include "player/player.h"
#include "player/timing.h"
#include "render/matrix.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
namespace um = radical::unity_math;
using render::Matrix4;

namespace {

// --- UnityEngine.Random -------------------------------------------------------------------------
// One generator per process. A replay may restore its initial words before the
// first draw. Later Random.InitState and Random.state writes still take effect.
um::RandomState& rng() {
    static um::RandomState st = [] {
        if (!player::timing::deterministic())
            return um::random_seeded(int32_t(std::chrono::steady_clock::now().time_since_epoch().count()));
        const char* text = std::getenv("RADICAL_INITIAL_RANDOM_STATE");
        if (!text) return um::random_seeded(0x5eed);
        um::RandomState initial;
        if (!um::parse_random_state(text, initial)) {
            RERROR("random", "RADICAL_INITIAL_RANDOM_STATE requires four comma-separated eight-digit hex words, "
                             "at least one nonzero");
            std::_Exit(2);
        }
        return initial;
    }();
    return st;
}

}  // namespace

void radical::player::random_state_words(uint32_t out[4]) {
    const um::RandomState& st = rng();
    for (int i = 0; i < 4; i++) out[i] = st.s[i];
}

RADICAL_ICALL("UnityEngine.Bounds::Contains_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&)", bool,
              bounds_contains, (const bindings::Bounds* bounds, const Vector3* point)) {
    if (!bounds || !point) return false;
    const auto& c = bounds->center;
    const auto& e = bounds->extents;
    return point->x >= c.x - e.x && point->x <= c.x + e.x &&
           point->y >= c.y - e.y && point->y <= c.y + e.y &&
           point->z >= c.z - e.z && point->z <= c.z + e.z;
}

RADICAL_ICALL("UnityEngine.Bounds::Internal_Contains(UnityEngine.Vector3&)", bool,
              bounds_internal_contains, (const bindings::Bounds* self, const Vector3* point)) {
    return bounds_contains(self, point);
}

RADICAL_ICALL("UnityEngine.Bounds::SqrDistance_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&)", float,
              bounds_sqr_distance, (const bindings::Bounds* bounds, const Vector3* point)) {
    if (!bounds || !point) return 0.0f;
    auto axis_dist = [](float p, float c, float e) {
        const float lo = c - e;
        const float hi = c + e;
        if (p < lo) return lo - p;
        if (p > hi) return p - hi;
        return 0.0f;
    };
    const float dx = axis_dist(point->x, bounds->center.x, bounds->extents.x);
    const float dy = axis_dist(point->y, bounds->center.y, bounds->extents.y);
    const float dz = axis_dist(point->z, bounds->center.z, bounds->extents.z);
    return dx * dx + dy * dy + dz * dz;
}

RADICAL_ICALL("UnityEngine.Bounds::ClosestPoint_Injected(UnityEngine.Bounds&,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, bounds_closest_point, (const bindings::Bounds* bounds, const Vector3* point, Vector3* ret)) {
    if (!ret) return;
    if (!bounds || !point) {
        *ret = {0.0f, 0.0f, 0.0f};
        return;
    }
    auto clamp_axis = [](float p, float c, float e) {
        const float lo = c - e;
        const float hi = c + e;
        if (p < lo) return lo;
        if (p > hi) return hi;
        return p;
    };
    *ret = {clamp_axis(point->x, bounds->center.x, bounds->extents.x),
            clamp_axis(point->y, bounds->center.y, bounds->extents.y),
            clamp_axis(point->z, bounds->center.z, bounds->extents.z)};
}

// --- Quaternion -----------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Quaternion::AngleAxis_Injected(System.Single,UnityEngine.Vector3&,UnityEngine.Quaternion&)", void,
              quaternion_angle_axis, (float angle, const Vector3* axis, Quaternion* ret)) {
    // AngleAxis rounds the fraction of a turn before converting to radians.
    *ret = um::axis_angle(*axis, (angle / 360.0f) * (2 * um::kPi));
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_AngleAxis_Injected(System.Single,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, quaternion_internal_angle_axis, (float angle, const Vector3* axis, Quaternion* ret)) {
    quaternion_angle_axis(angle, axis, ret);
}

// Quaternion.Euler: Unity rotates around z, then x, then y, so q = qy * qx * qz.
RADICAL_ICALL("UnityEngine.Quaternion::Internal_FromEulerRad_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&)", void,
              quaternion_from_euler_rad, (const Vector3* euler, Quaternion* ret)) {
    *ret = um::from_euler_rad(*euler);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_ToEulerRad_Injected(UnityEngine.Quaternion&,UnityEngine.Vector3&)", void,
              quaternion_to_euler_rad, (const Quaternion* q, Vector3* ret)) {
    *ret = um::to_euler_rad(*q);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_Inverse_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&)", void,
              quaternion_inverse, (const Quaternion* q, Quaternion* ret)) {
    *ret = um::inverse(*q);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_LookRotation_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, quaternion_look_rotation, (const Vector3* forward, const Vector3* up, Quaternion* ret)) {
    *ret = um::look_rotation(*forward, *up);
}

// Unity 6000.0's names of the Quaternion icalls 6000.3 calls Internal_*.
RADICAL_ICALL("UnityEngine.Quaternion::LookRotation_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, quaternion_look_rotation_6000_0, (const Vector3* forward, const Vector3* up, Quaternion* ret)) {
    *ret = um::look_rotation(*forward, *up);
}

RADICAL_ICALL("UnityEngine.Quaternion::Inverse_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&)", void,
              quaternion_inverse_6000_0, (const Quaternion* q, Quaternion* ret)) {
    *ret = um::inverse(*q);
}

namespace {

// Quaternion.FromToRotation matching Unity's antiparallel canonical orthogonal axis and exact w=0.
Quaternion quaternion_from_to_unity(const Vector3& from, const Vector3& to) {
    const float lf = um::length(from), lt = um::length(to);
    if (lf < 1e-6f || lt < 1e-6f) return {0, 0, 0, 1};
    const Vector3 f = um::scale(from, 1.0f / lf);
    const Vector3 t = um::scale(to, 1.0f / lt);
    const float d = um::dot(f, t);
    if (d <= -1.0f + 1e-6f) {
        // Project canonical basis vector (e_x unless nearly parallel to f, else e_y) perpendicular to f.
        const Vector3 basis = std::fabs(f.x) < 0.9f ? Vector3{1.0f, 0.0f, 0.0f} : Vector3{0.0f, 1.0f, 0.0f};
        const Vector3 ortho = um::sub(basis, um::scale(f, um::dot(basis, f)));
        const Vector3 axis = um::normalized(ortho, 1e-6f);
        return {axis.x, axis.y, axis.z, 0.0f};
    }
    const Vector3 c = um::cross(f, t);
    return um::qnormalize({c.x, c.y, c.z, 1.0f + d});
}

float matrix4_determinant(const float a[16]) {
    const float i0 = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
                     a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    const float i4 = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
                     a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    const float i8 = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
                     a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    const float i12 = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
                      a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    return a[0] * i0 + a[1] * i4 + a[2] * i8 + a[3] * i12;
}

bool matrix4_valid_trs(const Matrix4* m) {
    if (!m) return false;
    for (int i = 0; i < 16; i++)
        if (!std::isfinite(m->m[i])) return false;
    if (m->m[3] != 0.0f || m->m[7] != 0.0f || m->m[11] != 0.0f || m->m[15] != 1.0f) return false;
    // Upper-3x3 columns must be non-degenerate (non-zero scale) and mutually orthogonal (no shear).
    const Vector3 cx{m->m[0], m->m[1], m->m[2]};
    const Vector3 cy{m->m[4], m->m[5], m->m[6]};
    const Vector3 cz{m->m[8], m->m[9], m->m[10]};
    const float lx2 = um::dot(cx, cx);
    const float ly2 = um::dot(cy, cy);
    const float lz2 = um::dot(cz, cz);
    constexpr float kMinScale2 = 1e-12f;
    if (!(lx2 > kMinScale2 && ly2 > kMinScale2 && lz2 > kMinScale2)) return false;
    const Vector3 ux = um::scale(cx, 1.0f / std::sqrt(lx2));
    const Vector3 uy = um::scale(cy, 1.0f / std::sqrt(ly2));
    const Vector3 uz = um::scale(cz, 1.0f / std::sqrt(lz2));
    constexpr float kOrthoEps = 1e-3f;
    return std::fabs(um::dot(ux, uy)) <= kOrthoEps && std::fabs(um::dot(ux, uz)) <= kOrthoEps &&
           std::fabs(um::dot(uy, uz)) <= kOrthoEps;
}

Matrix4 matrix4_frustum(float l, float r, float b, float t, float n, float f) {
    Matrix4 o{};
    o.at(0, 0) = (2.0f * n) / (r - l);
    o.at(0, 2) = (r + l) / (r - l);
    o.at(1, 1) = (2.0f * n) / (t - b);
    o.at(1, 2) = (t + b) / (t - b);
    o.at(2, 2) = -(f + n) / (f - n);
    o.at(2, 3) = -(2.0f * f * n) / (f - n);
    o.at(3, 2) = -1.0f;
    return o;
}

Matrix4 matrix4_look_at(const Vector3& from, const Vector3& to, const Vector3& up) {
    const Vector3 fwd = um::sub(to, from);
    const float lf = um::length(fwd);
    if (lf < 1e-6f) {
        Matrix4 o = Matrix4::identity();
        o.at(0, 3) = from.x;
        o.at(1, 3) = from.y;
        o.at(2, 3) = from.z;
        return o;
    }
    const Vector3 z = um::scale(fwd, 1.0f / lf);
    Vector3 x = um::cross(up, z);
    const float lx = um::length(x);
    if (lx < 1e-6f) return Matrix4::trs(from, um::look_rotation(fwd, up), {1.0f, 1.0f, 1.0f});
    x = um::scale(x, 1.0f / lx);
    const Vector3 y = um::cross(z, x);
    Matrix4 o{};
    o.at(0, 0) = x.x; o.at(1, 0) = x.y; o.at(2, 0) = x.z;
    o.at(0, 1) = y.x; o.at(1, 1) = y.y; o.at(2, 1) = y.z;
    o.at(0, 2) = z.x; o.at(1, 2) = z.y; o.at(2, 2) = z.z;
    o.at(0, 3) = from.x; o.at(1, 3) = from.y; o.at(2, 3) = from.z;
    o.at(3, 3) = 1.0f;
    return o;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Quaternion::FromToRotation_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, quaternion_from_to_rotation_6000_0, (const Vector3* from, const Vector3* to, Quaternion* ret)) {
    *ret = quaternion_from_to_unity(*from, *to);
}

RADICAL_ICALL("UnityEngine.Quaternion::Slerp_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_slerp_6000_0, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::slerp_unclamped(*a, *b, um::clamp01(t));
}

RADICAL_ICALL("UnityEngine.Quaternion::SlerpUnclamped_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_slerp_unclamped_6000_0, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::slerp_unclamped(*a, *b, t);
}

RADICAL_ICALL("UnityEngine.Quaternion::Lerp_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_lerp_6000_0, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::lerp_unclamped(*a, *b, um::clamp01(t));
}

RADICAL_ICALL("UnityEngine.Quaternion::LerpUnclamped_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_lerp_unclamped_6000_0, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::lerp_unclamped(*a, *b, t);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_ToAxisAngleRad_Injected(UnityEngine.Quaternion&,UnityEngine.Vector3&,System.Single&)",
              void, quaternion_to_axis_angle_rad_6000_0, (const Quaternion* q, Vector3* axis, float* angle)) {
    um::to_axis_angle(*q, axis, angle);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_FromToRotation_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, quaternion_from_to_rotation, (const Vector3* from, const Vector3* to, Quaternion* ret)) {
    *ret = quaternion_from_to_unity(*from, *to);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_Slerp_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_slerp, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::slerp_unclamped(*a, *b, um::clamp01(t));
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_SlerpUnclamped_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_slerp_unclamped, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::slerp_unclamped(*a, *b, t);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_Lerp_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_lerp, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::lerp_unclamped(*a, *b, um::clamp01(t));
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_LerpUnclamped_Injected(UnityEngine.Quaternion&,UnityEngine.Quaternion&,System.Single,UnityEngine.Quaternion&)",
              void, quaternion_lerp_unclamped, (const Quaternion* a, const Quaternion* b, float t, Quaternion* ret)) {
    *ret = um::lerp_unclamped(*a, *b, t);
}

RADICAL_ICALL("UnityEngine.Quaternion::Internal_ToAxisAngleRad(UnityEngine.Quaternion&,UnityEngine.Vector3&,System.Single&)", void,
              quaternion_to_axis_angle_rad, (const Quaternion* q, Vector3* axis, float* angle)) {
    um::to_axis_angle(*q, axis, angle);
}

// --- Vector3 --------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Vector3::OrthoNormalize2(UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, vector3_ortho_normalize2, (Vector3* normal, Vector3* tangent)) {
    um::ortho_normalize(*normal, *tangent);
}

RADICAL_ICALL("UnityEngine.Vector3::Internal_Slerp_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&)",
              void, vector3_slerp, (const Vector3* a, const Vector3* b, float t, Vector3* ret)) {
    *ret = um::slerp(*a, *b, um::clamp01(t));
}

RADICAL_ICALL("UnityEngine.Vector3::Internal_SlerpUnclamped_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&)",
              void, vector3_slerp_unclamped, (const Vector3* a, const Vector3* b, float t, Vector3* ret)) {
    *ret = um::slerp(*a, *b, t);
}

RADICAL_ICALL("UnityEngine.Vector3::Internal_RotateTowards_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Single,UnityEngine.Vector3&)",
              void, vector3_rotate_towards,
              (const Vector3* current, const Vector3* target, float max_radians, float max_magnitude, Vector3* ret)) {
    *ret = um::rotate_towards(*current, *target, max_radians, max_magnitude);
}

// Unity 6000.0's names.
RADICAL_ICALL("UnityEngine.Vector3::Slerp_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&)",
              void, vector3_slerp_6000_0, (const Vector3* a, const Vector3* b, float t, Vector3* ret)) {
    *ret = um::slerp(*a, *b, um::clamp01(t));
}

RADICAL_ICALL("UnityEngine.Vector3::SlerpUnclamped_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,UnityEngine.Vector3&)",
              void, vector3_slerp_unclamped_6000_0, (const Vector3* a, const Vector3* b, float t, Vector3* ret)) {
    *ret = um::slerp(*a, *b, t);
}

RADICAL_ICALL("UnityEngine.Vector3::RotateTowards_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Single,UnityEngine.Vector3&)",
              void, vector3_rotate_towards_6000_0,
              (const Vector3* current, const Vector3* target, float max_radians, float max_magnitude, Vector3* ret)) {
    *ret = um::rotate_towards(*current, *target, max_radians, max_magnitude);
}

// --- Matrix4x4 ------------------------------------------------------------------------------------

// A singular matrix inverts to the zero matrix, as in Unity (Matrix4::inverse gives the identity).
RADICAL_ICALL("UnityEngine.Matrix4x4::Internal_Inverse_Injected(UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)", void,
              matrix_inverse, (const Matrix4* m, Matrix4* ret)) {
    Matrix4 o;
    um::matrix_inverse(m->m, o.m);
    *ret = o;
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Internal_Inverse3DAffine(UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)", bool,
              matrix_inverse_3d_affine, (const Matrix4* m, Matrix4* ret)) {
    Matrix4 o;
    bool ok = um::matrix_inverse_3d_affine(m->m, o.m);
    *ret = o;
    return ok;
}

// Unity 6000.0's names.
RADICAL_ICALL("UnityEngine.Matrix4x4::Inverse_Injected(UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)", void,
              matrix_inverse_6000_0, (const Matrix4* m, Matrix4* ret)) {
    Matrix4 o;
    um::matrix_inverse(m->m, o.m);
    *ret = o;
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Inverse3DAffine_Injected(UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)", bool,
              matrix_inverse_3d_affine_6000_0, (const Matrix4* m, Matrix4* ret)) {
    Matrix4 o;
    bool ok = um::matrix_inverse_3d_affine(m->m, o.m);
    *ret = o;
    return ok;
}

// Matrix4x4::TRS_Injected (6000.0) is bound in bindings/graphics.cpp.
RADICAL_ICALL("UnityEngine.Matrix4x4::Transpose_Injected(UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)", void,
              matrix_transpose_6000_0, (const Matrix4* m, Matrix4* ret)) {
    Matrix4 o;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o.at(r, c) = m->at(c, r);
    *ret = o;
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Internal_Transpose_Injected(UnityEngine.Matrix4x4&,UnityEngine.Matrix4x4&)", void,
              matrix_transpose, (const Matrix4* m, Matrix4* ret)) {
    Matrix4 o;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o.at(r, c) = m->at(c, r);
    *ret = o;
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Internal_TRS_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&,UnityEngine.Vector3&,UnityEngine.Matrix4x4&)",
              void, matrix_trs, (const Vector3* t, const Quaternion* q, const Vector3* s, Matrix4* ret)) {
    *ret = Matrix4::trs(*t, *q, *s);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Internal_SetTRS(UnityEngine.Matrix4x4&,UnityEngine.Vector3&,UnityEngine.Quaternion&,UnityEngine.Vector3&)",
              void, matrix_set_trs, (Matrix4* self, const Vector3* t, const Quaternion* q, const Vector3* s)) {
    *self = Matrix4::trs(*t, *q, *s);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Ortho_Injected(System.Single,System.Single,System.Single,System.Single,System.Single,System.Single,UnityEngine.Matrix4x4&)",
              void, matrix_ortho, (float l, float r, float b, float t, float n, float f, Matrix4* ret)) {
    *ret = Matrix4::ortho(l, r, b, t, n, f);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Perspective_Injected(System.Single,System.Single,System.Single,System.Single,UnityEngine.Matrix4x4&)",
              void, matrix_perspective, (float fov, float aspect, float n, float f, Matrix4* ret)) {
    *ret = Matrix4::perspective(fov, aspect, n, f);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Frustum_Injected(System.Single,System.Single,System.Single,System.Single,System.Single,System.Single,UnityEngine.Matrix4x4&)",
              void, matrix_frustum, (float l, float r, float b, float t, float n, float f, Matrix4* ret)) {
    *ret = matrix4_frustum(l, r, b, t, n, f);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::Internal_LookAt_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Matrix4x4&)",
              void, matrix_look_at, (const Vector3* from, const Vector3* to, const Vector3* up, Matrix4* ret)) {
    *ret = matrix4_look_at(*from, *to, *up);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::LookAt_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Matrix4x4&)",
              void, matrix_look_at_6000_0, (const Vector3* from, const Vector3* to, const Vector3* up, Matrix4* ret)) {
    *ret = matrix4_look_at(*from, *to, *up);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::ValidTRS()", bool, matrix_valid_trs_direct, (const Matrix4* self)) {
    return matrix4_valid_trs(self);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::ValidTRS_Injected(UnityEngine.Matrix4x4&)", bool, matrix_valid_trs,
              (const Matrix4* self)) {
    return matrix4_valid_trs(self);
}

RADICAL_ICALL("UnityEngine.Matrix4x4::GetDeterminant()", float, matrix_get_determinant_direct, (const Matrix4* self)) {
    return self ? matrix4_determinant(self->m) : 0.0f;
}

RADICAL_ICALL("UnityEngine.Matrix4x4::GetDeterminant_Injected(UnityEngine.Matrix4x4&)", float, matrix_get_determinant,
              (const Matrix4* self)) {
    return self ? matrix4_determinant(self->m) : 0.0f;
}

RADICAL_ICALL("UnityEngine.Matrix4x4::IsIdentity()", bool, matrix_is_identity_direct, (const Matrix4* self)) {
    return self && self->is_identity();
}

RADICAL_ICALL("UnityEngine.Matrix4x4::IsIdentity_Injected(UnityEngine.Matrix4x4&)", bool, matrix_is_identity,
              (const Matrix4* self)) {
    return self && self->is_identity();
}

RADICAL_ICALL("UnityEngine.Matrix4x4::GetLossyScale_Injected(UnityEngine.Matrix4x4&,UnityEngine.Vector3&)", void,
              matrix_lossy_scale, (const Matrix4* m, Vector3* ret)) {
    auto col = [&](int c) { return Vector3{m->at(0, c), m->at(1, c), m->at(2, c)}; };
    Vector3 x = col(0), y = col(1), z = col(2);
    float sx = um::length(x), sy = um::length(y), sz = um::length(z);
    // A mirrored matrix (negative determinant of the 3x3 part) reports a negative x scale.
    if (um::dot(um::cross(x, y), z) < 0) sx = -sx;
    *ret = {sx, sy, sz};
}

RADICAL_ICALL("UnityEngine.Matrix4x4::GetRotation_Injected(UnityEngine.Matrix4x4&,UnityEngine.Quaternion&)", void,
              matrix_get_rotation, (const Matrix4* m, Quaternion* ret)) {
    Vector3 z{m->at(0, 2), m->at(1, 2), m->at(2, 2)};
    Vector3 y{m->at(0, 1), m->at(1, 1), m->at(2, 1)};
    *ret = um::look_rotation(z, y);
}

// --- Hash128 --------------------------------------------------------------------------------------

namespace {

struct Hash128 {
    uint64_t u64_0;
    uint64_t u64_1;
};
static_assert(sizeof(Hash128) == 16, "UnityEngine.Hash128 layout");

struct Color32 {
    uint8_t r, g, b, a;
};
static_assert(sizeof(Color32) == 4, "UnityEngine.Color32 layout");

struct Plane {
    Vector3 normal;
    float distance;
};
static_assert(sizeof(Plane) == 16, "UnityEngine.Plane layout");

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_html_color(std::string_view s, Color32& out) {
    out = {0, 0, 0, 0};
    if (s.empty()) return false;
    if (s[0] == '#') {
        const size_t digits = s.size() - 1;
        if (digits == 3 || digits == 4) {
            int d[4] = {0, 0, 0, 15};
            for (size_t i = 0; i < digits; ++i) {
                d[i] = hex_nibble(s[1 + i]);
                if (d[i] < 0) return false;
            }
            out = {uint8_t(d[0] * 17), uint8_t(d[1] * 17), uint8_t(d[2] * 17), uint8_t(d[3] * 17)};
            return true;
        }
        if (digits == 6 || digits == 8) {
            uint8_t c[4] = {0, 0, 0, 255};
            const size_t channels = digits / 2;
            for (size_t i = 0; i < channels; ++i) {
                const int hi = hex_nibble(s[1 + i * 2]);
                const int lo = hex_nibble(s[2 + i * 2]);
                if (hi < 0 || lo < 0) return false;
                c[i] = uint8_t((hi << 4) | lo);
            }
            out = {c[0], c[1], c[2], c[3]};
            return true;
        }
        return false;
    }

    // Unity's named HTML colors (ASCII case-insensitive).
    if (s.size() > 16) return false;
    char lower[16];
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(s[i]);
        lower[i] = (ch >= 'A' && ch <= 'Z') ? char(ch - 'A' + 'a') : char(ch);
    }
    const std::string_view name(lower, s.size());

    struct NamedColor {
        const char* name;
        Color32 color;
    };
    static constexpr NamedColor kNamedColors[] = {
        {"red",       {255,   0,   0, 255}},
        {"cyan",      {  0, 255, 255, 255}},
        {"blue",      {  0,   0, 255, 255}},
        {"darkblue",  {  0,   0, 160, 255}},
        {"lightblue", {173, 216, 230, 255}},
        {"purple",    {128,   0, 128, 255}},
        {"yellow",    {255, 255,   0, 255}},
        {"lime",      {  0, 255,   0, 255}},
        {"fuchsia",   {255,   0, 255, 255}},
        {"white",     {255, 255, 255, 255}},
        {"silver",    {192, 192, 192, 255}},
        {"grey",      {128, 128, 128, 255}},
        {"gray",      {128, 128, 128, 255}},
        {"black",     {  0,   0,   0, 255}},
        {"orange",    {255, 165,   0, 255}},
        {"brown",     {165,  42,  42, 255}},
        {"maroon",    {128,   0,   0, 255}},
        {"green",     {  0, 128,   0, 255}},
        {"olive",     {128, 128,   0, 255}},
        {"navy",      {  0,   0, 128, 255}},
        {"teal",      {  0, 128, 128, 255}},
        {"aqua",      {  0, 255, 255, 255}},
        {"magenta",   {255,   0, 255, 255}},
    };
    for (const auto& entry : kNamedColors) {
        if (name == entry.name) {
            out = entry.color;
            return true;
        }
    }
    return false;
}

Plane make_normalized_plane(float a, float b, float c, float d) {
    const float len = std::sqrt(a * a + b * b + c * c);
    if (len > 0.0f) {
        const float inv = 1.0f / len;
        return {{a * inv, b * inv, c * inv}, d * inv};
    }
    return {{0.0f, 0.0f, 0.0f}, 0.0f};
}

void hash128_to_hex(const Hash128* hash, char out[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    uint8_t bytes[16] = {};
    if (hash) std::memcpy(bytes, hash, sizeof bytes);
    for (int i = 0; i < 16; ++i) {
        out[i * 2] = kHex[bytes[i] >> 4];
        out[i * 2 + 1] = kHex[bytes[i] & 0x0f];
    }
}

Hash128 parse_hash128(std::string_view s) {
    uint8_t bytes[16] = {};
    size_t idx = 0;
    for (int i = 0; i < 16 && idx < s.size(); ++i) {
        const int hi = hex_nibble(s[idx++]);
        if (hi < 0) break;
        const int lo = (idx < s.size()) ? hex_nibble(s[idx++]) : 0;
        if (lo < 0) {
            bytes[i] = uint8_t(hi << 4);
            break;
        }
        bytes[i] = uint8_t((hi << 4) | lo);
    }
    Hash128 out{};
    std::memcpy(&out, bytes, sizeof bytes);
    return out;
}

void extract_frustum_planes(const Matrix4& m, Plane dst[6]) {
    const float r0x = m.at(0, 0), r0y = m.at(0, 1), r0z = m.at(0, 2), r0w = m.at(0, 3);
    const float r1x = m.at(1, 0), r1y = m.at(1, 1), r1z = m.at(1, 2), r1w = m.at(1, 3);
    const float r2x = m.at(2, 0), r2y = m.at(2, 1), r2z = m.at(2, 2), r2w = m.at(2, 3);
    const float r3x = m.at(3, 0), r3y = m.at(3, 1), r3z = m.at(3, 2), r3w = m.at(3, 3);
    dst[0] = make_normalized_plane(r3x + r0x, r3y + r0y, r3z + r0z, r3w + r0w);  // Left
    dst[1] = make_normalized_plane(r3x - r0x, r3y - r0y, r3z - r0z, r3w - r0w);  // Right
    dst[2] = make_normalized_plane(r3x + r1x, r3y + r1y, r3z + r1z, r3w + r1w);  // Bottom
    dst[3] = make_normalized_plane(r3x - r1x, r3y - r1y, r3z - r1z, r3w - r1w);  // Top
    dst[4] = make_normalized_plane(r3x + r2x, r3y + r2y, r3z + r2z, r3w + r2w);  // Near
    dst[5] = make_normalized_plane(r3x - r2x, r3y - r2y, r3z - r2z, r3w - r2w);  // Far
}

bool test_planes_aabb_impl(const Plane* src, uint32_t count, const bindings::Bounds& bounds) {
    if (!src) return count == 0;
    const Vector3& c = bounds.center;
    const Vector3& e = bounds.extents;
    for (uint32_t i = 0; i < count; ++i) {
        const Vector3& n = src[i].normal;
        const float r = std::fabs(n.x) * e.x + std::fabs(n.y) * e.y + std::fabs(n.z) * e.z;
        const float s = n.x * c.x + n.y * c.y + n.z * c.z + src[i].distance;
        if (s + r < 0.0f) return false;
    }
    return true;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Hash128::Hash128ToStringImpl_Injected(UnityEngine.Hash128&)", Il2CppString*,
              hash128_to_string_impl, (const Hash128* hash)) {
    char out[32];
    hash128_to_hex(hash, out);
    return il2cpp::il2cpp_string_new_len(out, 32);
}

RADICAL_ICALL("UnityEngine.Hash128::Hash128ToStringImpl_Injected(UnityEngine.Hash128&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, hash128_to_string_impl_u6, (const Hash128* hash, managed::ManagedSpanWrapper* ret)) {
    char out[32];
    hash128_to_hex(hash, out);
    managed::set_out_string(ret, std::string_view(out, 32));
}

RADICAL_ICALL("UnityEngine.Hash128::Parse_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
              void, hash128_parse_u6, (const managed::ManagedSpanWrapper* hash_string, Hash128* ret)) {
    if (!ret) return;
    const managed::SpanUtf8 utf8(hash_string);
    *ret = parse_hash128(utf8.view());
}

// --- ColorUtility ---------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.ColorUtility::DoTryParseHtmlColor(System.String,UnityEngine.Color32&)", bool,
              color_utility_try_parse_html, (Il2CppString* html_string, Color32* color)) {
    Color32 parsed{0, 0, 0, 0};
    const bool ok = html_string && parse_html_color(managed::to_utf8(html_string), parsed);
    if (color) *color = parsed;
    return ok;
}

RADICAL_ICALL("UnityEngine.ColorUtility::DoTryParseHtmlColor_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Color32&)",
              bool, color_utility_try_parse_html_u6, (const managed::ManagedSpanWrapper* html_string, Color32* color)) {
    Color32 parsed{0, 0, 0, 0};
    const managed::SpanUtf8 utf8(html_string);
    const bool ok = !utf8.empty() && parse_html_color(utf8.view(), parsed);
    if (color) *color = parsed;
    return ok;
}

// --- GeometryUtility ------------------------------------------------------------------------------

// Gribb-Hartmann frustum plane extraction from world-to-projection matrix (OpenGL clip cube [-w, w]).
// Plane order matches Unity's GeometryUtility.CalculateFrustumPlanes: Left, Right, Bottom, Top, Near, Far.
RADICAL_ICALL("UnityEngine.GeometryUtility::Internal_ExtractPlanes_Injected(UnityEngine.Plane[],UnityEngine.Matrix4x4&)",
              void, geometry_utility_extract_planes, (Il2CppArray* planes, const Matrix4* m)) {
    if (!planes || !m || il2cpp::il2cpp_array_length(planes) < 6) return;
    auto* dst = static_cast<Plane*>(managed::array_data(planes));
    if (!dst) return;
    extract_frustum_planes(*m, dst);
}

RADICAL_ICALL("UnityEngine.GeometryUtility::Internal_ExtractPlanes_Injected(UnityEngine.Bindings.BlittableArrayWrapper&,UnityEngine.Matrix4x4&)",
              void, geometry_utility_extract_planes_u6, (managed::BlittableArrayWrapper* planes, const Matrix4* m)) {
    if (!planes || !m) return;
    if (planes->data && planes->size >= 6) {
        extract_frustum_planes(*m, static_cast<Plane*>(planes->data));
        return;
    }
    Plane tmp[6];
    extract_frustum_planes(*m, tmp);
    bindings::fill_blittable_array(planes, tmp, 6, sizeof(Plane));
}

RADICAL_ICALL("UnityEngine.GeometryUtility::TestPlanesAABB_Injected(UnityEngine.Plane[],UnityEngine.Bounds&)", bool,
              geometry_utility_test_planes_aabb, (Il2CppArray* planes, const bindings::Bounds* bounds)) {
    if (!planes || !bounds) return false;
    const uint32_t count = il2cpp::il2cpp_array_length(planes);
    const auto* src = static_cast<const Plane*>(managed::array_data(planes));
    return test_planes_aabb_impl(src, count, *bounds);
}

RADICAL_ICALL("UnityEngine.GeometryUtility::TestPlanesAABB_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bounds&)",
              bool, geometry_utility_test_planes_aabb_u6,
              (const managed::ManagedSpanWrapper* planes, const bindings::Bounds* bounds)) {
    if (!planes || !bounds) return false;
    if (planes->length <= 0) return true;
    return test_planes_aabb_impl(static_cast<const Plane*>(planes->begin), uint32_t(planes->length), *bounds);
}

// --- Mathf ----------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Mathf::PerlinNoise(System.Single,System.Single)", float, mathf_perlin_noise, (float x, float y)) {
    return um::perlin_noise(x, y);
}

RADICAL_ICALL("UnityEngine.Mathf::PerlinNoise1D(System.Single)", float, mathf_perlin_noise_1d, (float x)) {
    return um::perlin_noise(x, 0);
}

RADICAL_ICALL("UnityEngine.Mathf::GammaToLinearSpace(System.Single)", float, mathf_gamma_to_linear, (float v)) {
    return um::gamma_to_linear(v);
}

RADICAL_ICALL("UnityEngine.Mathf::LinearToGammaSpace(System.Single)", float, mathf_linear_to_gamma, (float v)) {
    return um::linear_to_gamma(v);
}

RADICAL_ICALL("UnityEngine.Mathf::FloatToHalf(System.Single)", uint16_t, mathf_float_to_half, (float v)) {
    return um::float_to_half(v);
}

RADICAL_ICALL("UnityEngine.Mathf::HalfToFloat(System.UInt16)", float, mathf_half_to_float, (uint16_t v)) {
    return um::half_to_float(v);
}

RADICAL_ICALL("UnityEngine.Mathf::NextPowerOfTwo(System.Int32)", int32_t, mathf_next_power_of_two, (int32_t v)) {
    return um::next_power_of_two(v);
}

RADICAL_ICALL("UnityEngine.Mathf::ClosestPowerOfTwo(System.Int32)", int32_t, mathf_closest_power_of_two, (int32_t v)) {
    return um::closest_power_of_two(v);
}

RADICAL_ICALL("UnityEngine.Mathf::IsPowerOfTwo(System.Int32)", bool, mathf_is_power_of_two, (int32_t v)) {
    return um::is_power_of_two(v);
}

// --- Random ---------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Random::InitState(System.Int32)", void, random_init_state, (int32_t seed)) {
    rng() = um::random_seeded(seed);
}

RADICAL_ICALL("UnityEngine.Random::get_seed()", int32_t, random_get_seed, ()) { return int32_t(rng().s[0]); }

RADICAL_ICALL("UnityEngine.Random::set_seed(System.Int32)", void, random_set_seed, (int32_t seed)) {
    rng() = um::random_seeded(seed);
}

RADICAL_ICALL("UnityEngine.Random::get_state_Injected(UnityEngine.Random/State&)", void, random_get_state,
              (um::RandomState * ret)) {
    *ret = rng();
}

RADICAL_ICALL("UnityEngine.Random::set_state_Injected(UnityEngine.Random/State&)", void, random_set_state,
              (const um::RandomState* value)) {
    rng() = *value;
}

RADICAL_ICALL("UnityEngine.Random::Range(System.Single,System.Single)", float, random_range, (float min, float max)) {
    return um::random_range(rng(), min, max);
}

RADICAL_ICALL("UnityEngine.Random::RandomRangeInt(System.Int32,System.Int32)", int32_t, random_range_int,
              (int32_t min, int32_t max)) {
    return um::random_range_int(rng(), min, max);
}

RADICAL_ICALL("UnityEngine.Random::get_value()", float, random_get_value, ()) { return um::random_value(rng()); }

RADICAL_ICALL("UnityEngine.Random::GetRandomUnitCircle(UnityEngine.Vector2&)", void, random_unit_circle, (Vector2 * ret)) {
    // insideUnitCircle: uniform over the disc. Unity's radius is sqrt(Range(0, 1)), which is
    // sqrt(1 - value) for the same draw (tests/conformance random-shapes).
    float a = um::random_range(rng(), 0, 2 * um::kPi);
    float r = std::sqrt(um::random_range(rng(), 0, 1));
    const detmath::SinCos sc = detmath::sincos(a);
    *ret = {r * sc.c, r * sc.s};
}

RADICAL_ICALL("UnityEngine.Random::get_onUnitCircle_Injected(UnityEngine.Vector2&)", void, random_on_unit_circle,
              (Vector2 * ret)) {
    float a = um::random_range(rng(), 0, 2 * um::kPi);
    const detmath::SinCos sc = detmath::sincos(a);
    *ret = {sc.c, sc.s};
}

namespace {
Vector3 on_unit_sphere() {
    float z = um::random_range(rng(), -1, 1);
    float a = um::random_range(rng(), 0, 2 * um::kPi);
    float r = std::sqrt(std::fmax(0.0f, 1 - z * z));
    const detmath::SinCos sc = detmath::sincos(a);
    return {r * sc.c, r * sc.s, z};
}
}  // namespace

RADICAL_ICALL("UnityEngine.Random::get_onUnitSphere_Injected(UnityEngine.Vector3&)", void, random_on_unit_sphere,
              (Vector3 * ret)) {
    *ret = on_unit_sphere();
}

RADICAL_ICALL("UnityEngine.Random::get_insideUnitSphere_Injected(UnityEngine.Vector3&)", void, random_inside_unit_sphere,
              (Vector3 * ret)) {
    // The direction's two draws, then the radius's (in statements: a call's arguments are evaluated in no set
    // order). Unity scales by powf(value, 1/3); cbrtf rounds differently for about half of the values.
    const Vector3 dir = on_unit_sphere();
    const float r = detmath::pow(um::random_value(rng()), 1.0f / 3.0f);
    *ret = um::scale(dir, r);
}

RADICAL_ICALL("UnityEngine.Random::get_rotation_Injected(UnityEngine.Quaternion&)", void, random_rotation, (Quaternion * ret)) {
    *ret = um::random_rotation(rng());
}

RADICAL_ICALL("UnityEngine.Random::get_rotationUniform_Injected(UnityEngine.Quaternion&)", void, random_rotation_uniform,
              (Quaternion * ret)) {
    *ret = um::random_rotation_uniform(rng());
}
