// BoxCollider (3D) as data (bindings/box_collider.h), linked against the whole runtime: Collider.ClosestPoint for a
// box under a moved, rotated and non-uniformly scaled Transform, inside and outside, and the Collider / BoxCollider
// icalls that read and write its data; a disabled collider, or one on an inactive GameObject, is out of the scene.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "bindings/box_collider.h"
#include "core/object.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(const Vector3& a, const Vector3& b, float eps = 1e-4f) {
    return std::fabs(a.x - b.x) < eps && std::fabs(a.y - b.y) < eps && std::fabs(a.z - b.z) < eps;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

}  // namespace

RADICAL_TEST_MAIN() {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    go->set_active_self(true);
    auto* box = new BoxCollider();
    go->add_component(box);
    box->center = {1, 0, 0};
    box->size = {2, 4, 6};  // x in [0, 2], y in [-2, 2], z in [-3, 3] in the box's space
    expect(box->is_component(), "a BoxCollider is a component (scenes attach it to its GameObject)");
    expect(std::strcmp(class_id_name(ClassID::BoxCollider), "BoxCollider") == 0,
           "class_id_name(ClassID::BoxCollider) is BoxCollider");

    expect(near(box_collider_closest_point(box, {0.5f, 1, 2}), {0.5f, 1, 2}), "a point inside is its own closest point");
    expect(near(box_collider_closest_point(box, {5, 0, 0}), {2, 0, 0}), "outside along x: the face");
    expect(near(box_collider_closest_point(box, {-3, 5, -9}), {0, 2, -3}), "outside past a corner: the corner");

    // Moved by (10, 0, 0), turned 90 degrees about z, scaled (2, 1, 1): box space x maps to world y (doubled).
    t->local_position = {10, 0, 0};
    t->local_rotation = {0, 0, 0.70710678f, 0.70710678f};
    t->local_scale = {2, 1, 1};
    // The box covers world x in [8, 12] (its y half-size 2, unscaled), world y in [0, 4] (x in [0, 2], doubled).
    expect(near(box_collider_closest_point(box, {10, 2, 0}), {10, 2, 0}), "transformed: the centre region is inside");
    expect(near(box_collider_closest_point(box, {10, 9, 0}), {10, 4, 0}), "transformed: beyond the far end, the face");
    expect(near(box_collider_closest_point(box, {20, 2, 0}), {12, 2, 0}), "transformed: beyond the side, the side");

    auto closest = icall<void (*)(intptr_t, const Vector3*, Vector3*)>(
        "UnityEngine.Collider::ClosestPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)");
    auto get_size = icall<void (*)(intptr_t, Vector3*)>("UnityEngine.BoxCollider::get_size_Injected(System.IntPtr,UnityEngine.Vector3&)");
    auto set_center = icall<void (*)(intptr_t, const Vector3*)>(
        "UnityEngine.BoxCollider::set_center_Injected(System.IntPtr,UnityEngine.Vector3&)");
    auto get_enabled = icall<bool (*)(intptr_t)>("UnityEngine.Collider::get_enabled_Injected(System.IntPtr)");
    auto set_enabled = icall<void (*)(intptr_t, bool)>("UnityEngine.Collider::set_enabled_Injected(System.IntPtr,System.Boolean)");
    auto get_trigger = icall<bool (*)(intptr_t)>("UnityEngine.Collider::get_isTrigger_Injected(System.IntPtr)");
    if (!closest || !get_size || !set_center || !get_enabled || !set_enabled || !get_trigger) return 1;
    const Vector3 far{10, 9, 0};
    Vector3 got{};
    closest(intptr_t(box), &far, &got);
    expect(near(got, {10, 4, 0}), "Collider.ClosestPoint answers through the icall");
    Vector3 size{};
    get_size(intptr_t(box), &size);
    expect(near(size, {2, 4, 6}), "BoxCollider.size");
    const Vector3 c0{0, 0, 0};
    set_center(intptr_t(box), &c0);
    expect(near(box->center, c0), "BoxCollider.center = ...");
    expect(get_enabled(intptr_t(box)) && !get_trigger(intptr_t(box)), "Collider.enabled, isTrigger");
    auto get_bounds = icall<void (*)(intptr_t, Vector3*)>("UnityEngine.Collider::get_bounds_Injected(System.IntPtr,UnityEngine.Bounds&)");
    if (!get_bounds) return 1;
    Vector3 bounds[2];
    get_bounds(intptr_t(box), bounds);
    // The centred box now: box space x in [-1, 1], y in [-2, 2], z in [-3, 3]; world x = 10 - y, world y = 2x.
    expect(near(bounds[0], {10, 0, 0}) && near(bounds[1], {2, 2, 3}), "Collider.bounds: the world box around the corners");

    set_enabled(intptr_t(box), false);
    expect(!box->enabled && !get_enabled(intptr_t(box)), "Collider.enabled = false");
    closest(intptr_t(box), &far, &got);
    expect(near(got, far), "a disabled collider's ClosestPoint is the position given");
    get_bounds(intptr_t(box), bounds);
    expect(near(bounds[0], {0, 0, 0}) && near(bounds[1], {0, 0, 0}), "a disabled collider's bounds are empty");

    set_enabled(intptr_t(box), true);
    go->set_active_self(false);
    closest(intptr_t(box), &far, &got);
    expect(near(got, far), "on an inactive GameObject, ClosestPoint is the position given");
    get_bounds(intptr_t(box), bounds);
    expect(near(bounds[0], {0, 0, 0}) && near(bounds[1], {0, 0, 0}), "on an inactive GameObject, the bounds are empty");
    go->set_active_self(true);
    get_bounds(intptr_t(box), bounds);
    expect(near(bounds[1], {2, 2, 3}), "active again: the bounds are back");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
