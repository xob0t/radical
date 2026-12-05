// Transform.LookAt (bindings/core.cpp, Internal_LookAt): forward toward the point in world space, up as close to the
// given up as it can be, under a rotated parent; a point at the transform's own position changes nothing; an up
// parallel to the direction still faces the point. Headless.
#include <cmath>
#include <cstdio>

#include "core/object.h"
#include "core/unity_math.h"
#include "scripting/icalls.h"

using namespace radical;
namespace um = radical::unity_math;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near_v(const Vector3& a, const Vector3& b) {
    return std::fabs(a.x - b.x) < 1e-4f && std::fabs(a.y - b.y) < 1e-4f && std::fabs(a.z - b.z) < 1e-4f;
}

Vector3 normalized(const Vector3& v) { return um::scale(v, 1.0f / um::length(v)); }

}  // namespace

int main() {
    using LookAtF = void (*)(intptr_t, const Vector3*, const Vector3*);
    auto look_at = reinterpret_cast<LookAtF>(icalls::registered_for_test(
        "UnityEngine.Transform::Internal_LookAt_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)"));
    if (!look_at) {
        expect(false, "Transform.Internal_LookAt is registered");
        return 1;
    }

    // A child at world (1, 2, 3) under a parent turned 90 degrees about z.
    auto* parent = new Transform();
    const float h = 0.25f * 3.14159265f;
    parent->local_rotation = {0, 0, std::sin(h), std::cos(h)};
    parent->set_local_position({5, 0, 0});
    auto* t = new Transform();
    t->set_parent(parent, false);
    t->set_position({1, 2, 3});
    const auto self = reinterpret_cast<intptr_t>(t);
    const Vector3 up{0, 1, 0};

    const Vector3 target{4, 2, 7};
    look_at(self, &target, &up);
    const Vector3 forward = radical::rotate(t->rotation(), {0, 0, 1});
    const Vector3 got_up = radical::rotate(t->rotation(), {0, 1, 0});
    expect(near_v(forward, normalized(um::sub(target, t->position()))), "forward points at the target, in world space");
    expect(std::fabs(um::dot(got_up, forward)) < 1e-4f && got_up.y > 0.99f, "up stays world up (the target is level)");
    expect(near_v(t->position(), {1, 2, 3}), "the position is unchanged");

    const Quaternion before = t->local_rotation;
    const Vector3 self_pos = t->position();
    look_at(self, &self_pos, &up);
    expect(t->local_rotation.x == before.x && t->local_rotation.y == before.y && t->local_rotation.z == before.z &&
               t->local_rotation.w == before.w,
           "a target at the transform's own position leaves the rotation as it was");

    const Vector3 above{1, 10, 3};
    look_at(self, &above, &up);
    expect(near_v(radical::rotate(t->rotation(), {0, 0, 1}), {0, 1, 0}),
           "an up parallel to the direction still faces the target");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
