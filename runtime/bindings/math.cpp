// Icalls of UnityEngine.Quaternion: the ones Unity 6 keeps native.
//
// T2D's BitmapData.unityDraw builds every rotated sprite's matrix from Quaternion.AngleAxis around
// Vector3.forward; a stub's zero quaternion made each of those sprites a zero-scale matrix, so
// rotated sprites (aimed guns, projectiles, debris) were never seen.
#include <cmath>

#include "core/math.h"
#include "scripting/icalls.h"

using namespace radical;

namespace {

constexpr float kDeg2Rad = 3.14159265358979323846f / 180.0f;

Quaternion axis_angle(Vector3 axis, float radians) {
    // Unity's AxisAngleToQuaternionSafe: an axis too short to normalise gives the identity.
    float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
    if (len <= 1e-5f) return {0, 0, 0, 1};
    float s = std::sin(radians * 0.5f) / len;
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(radians * 0.5f)};
}

}  // namespace

RADICAL_ICALL("UnityEngine.Quaternion::AngleAxis_Injected(System.Single,UnityEngine.Vector3&,UnityEngine.Quaternion&)", void,
              quaternion_angle_axis, (float angle, const Vector3* axis, Quaternion* ret)) {
    *ret = axis_angle(*axis, angle * kDeg2Rad);
}

// Quaternion.Euler: Unity rotates around z, then x, then y, so q = qy * qx * qz.
RADICAL_ICALL("UnityEngine.Quaternion::Internal_FromEulerRad_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&)", void,
              quaternion_from_euler_rad, (const Vector3* euler, Quaternion* ret)) {
    Quaternion qx = axis_angle({1, 0, 0}, euler->x);
    Quaternion qy = axis_angle({0, 1, 0}, euler->y);
    Quaternion qz = axis_angle({0, 0, 1}, euler->z);
    *ret = qy * qx * qz;
}
