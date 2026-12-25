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
#include <chrono>
#include <cmath>

#include "bindings/marshal.h"
#include "core/det_math.h"
#include "core/math.h"
#include "core/unity_math.h"
#include "player/player.h"
#include "player/timing.h"
#include "render/matrix.h"
#include "scripting/icalls.h"

using namespace radical;
namespace um = radical::unity_math;
using render::Matrix4;

namespace {

// --- UnityEngine.Random -------------------------------------------------------------------------
// One generator for the process, as Unity's. Unity seeds it from the clock at start-up; a
// deterministic run (RADICAL_FIXED_DT) uses a fixed seed so frame N is the same on every run.
um::RandomState& rng() {
    static um::RandomState st = [] {
        int32_t seed = player::timing::deterministic()
                           ? 0x5eed
                           : int32_t(std::chrono::steady_clock::now().time_since_epoch().count());
        return um::random_seeded(seed);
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

RADICAL_ICALL("UnityEngine.Quaternion::FromToRotation_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, quaternion_from_to_rotation_6000_0, (const Vector3* from, const Vector3* to, Quaternion* ret)) {
    *ret = um::from_to(*from, *to);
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
    *ret = um::from_to(*from, *to);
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
