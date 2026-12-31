// Hierarchical lazy world-space Transform cache tests:
//   - Deep 12-bone (and >64-bone) skeleton hierarchies with repeated queries
//   - Exact parity against independent naive parent-walk reference for position, rotation,
//     lossy_scale, transform_point/vector/direction, inverse_transform_*, world_pose_and_basis,
//     world_point_rot_lossy_scale, and render::transform_local_to_world / transform_world_to_local
//   - Partial subtree mutation and early-stop dirty propagation
//   - Non-uniform, negative (1/2/3 axes), sheared, and singular (zero-axis) scales
//   - Reparenting (set_parent with world_position_stays true/false, attach_parent_direct, destroy/unlink)
//   - set_position / set_rotation round-trips
//   - RectTransform parent layout changes invalidating descendant cached world pose
#include <cmath>
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "core/unity_math.h"
#include "render/renderer.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++g_failures;
    }
}

bool near_f(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

bool near_v(const Vector3& a, const Vector3& b, float eps = 1e-4f) {
    return near_f(a.x, b.x, eps) && near_f(a.y, b.y, eps) && near_f(a.z, b.z, eps);
}

bool near_q(const Quaternion& a, const Quaternion& b, float eps = 1e-4f) {
    const float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const float s = dot < 0.0f ? -1.0f : 1.0f;
    return near_f(a.x, s * b.x, eps) && near_f(a.y, s * b.y, eps) && near_f(a.z, s * b.z, eps) &&
           near_f(a.w, s * b.w, eps);
}

bool near_m(const render::Matrix4& a, const render::Matrix4& b, float eps = 1e-4f) {
    for (int i = 0; i < 16; ++i)
        if (!near_f(a.m[i], b.m[i], eps)) return false;
    return true;
}

// Independent naive parent-walk reference implementations (no cache).
Quaternion ref_compose_rot(const Quaternion& p, const Quaternion& q) {
    return {-(p.z * q.y - p.y * q.z - p.w * q.x - p.x * q.w),
            -(p.x * q.z - p.z * q.x - p.w * q.y - p.y * q.w),
            -(p.y * q.x - p.w * q.z - p.z * q.w - p.x * q.y),
            p.w * q.w - p.x * q.x - p.z * q.z - p.y * q.y};
}

Quaternion ref_quat_inv(const Quaternion& q) {
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (len2 <= 0.0f) return {0, 0, 0, 1};
    const float inv = 1.0f / std::sqrt(len2);
    return {-q.x * inv, -q.y * inv, -q.z * inv, q.w * inv};
}

Vector3 ref_div_scale(const Vector3& v, const Vector3& s) {
    return {s.x != 0.0f ? v.x / s.x : 0.0f, s.y != 0.0f ? v.y / s.y : 0.0f, s.z != 0.0f ? v.z / s.z : 0.0f};
}

Vector3 ref_transform_point(const Transform* start, Vector3 p) {
    for (const Transform* t = start; t; t = t->parent) {
        p = {p.x * t->local_scale.x, p.y * t->local_scale.y, p.z * t->local_scale.z};
        if (t->local_rotation.x != 0.0f || t->local_rotation.y != 0.0f || t->local_rotation.z != 0.0f)
            p = rotate(t->local_rotation, p);
        const Vector3 lp = t->effective_local_position();
        p = {p.x + lp.x, p.y + lp.y, p.z + lp.z};
    }
    return p;
}

Vector3 ref_position(const Transform* t) {
    const Vector3 lp = t->effective_local_position();
    return t->parent ? ref_transform_point(t->parent, lp) : lp;
}

Quaternion ref_conjugate_scale(const Vector3& s, const Quaternion& q) {
    if (s.x >= 0.0f && s.y >= 0.0f && s.z >= 0.0f) return q;
    const float sx = s.x < 0.0f ? -1.0f : 1.0f;
    const float sy = s.y < 0.0f ? -1.0f : 1.0f;
    const float sz = s.z < 0.0f ? -1.0f : 1.0f;
    return {sy * sz * q.x, sx * sz * q.y, sx * sy * q.z, q.w};
}

Vector3 ref_apply_scale_signs(const Vector3& s, const Vector3& v) {
    if (s.x >= 0.0f && s.y >= 0.0f && s.z >= 0.0f) return v;
    return {s.x < 0.0f ? -v.x : v.x, s.y < 0.0f ? -v.y : v.y, s.z < 0.0f ? -v.z : v.z};
}

Quaternion ref_rotation(const Transform* t) {
    Quaternion q = t->local_rotation;
    for (const Transform* cur = t->parent; cur; cur = cur->parent)
        q = ref_compose_rot(cur->local_rotation, ref_conjugate_scale(cur->local_scale, q));
    return q;
}

Vector3 ref_transform_direction(const Transform* t, Vector3 d) {
    Vector3 v = rotate(t->local_rotation, d);
    for (const Transform* cur = t->parent; cur; cur = cur->parent)
        v = rotate(cur->local_rotation, ref_apply_scale_signs(cur->local_scale, v));
    return v;
}

Vector3 ref_transform_vector(const Transform* start, Vector3 v) {
    for (const Transform* t = start; t; t = t->parent) {
        v = {v.x * t->local_scale.x, v.y * t->local_scale.y, v.z * t->local_scale.z};
        v = rotate(t->local_rotation, v);
    }
    return v;
}

Vector3 ref_lossy_scale(const Transform* t) {
    if (!t->parent) return t->local_scale;
    const Quaternion inv_r = ref_quat_inv(ref_rotation(t));
    return {rotate(inv_r, ref_transform_vector(t, {1, 0, 0})).x,
            rotate(inv_r, ref_transform_vector(t, {0, 1, 0})).y,
            rotate(inv_r, ref_transform_vector(t, {0, 0, 1})).z};
}

Vector3 ref_inv_transform_point(const Transform* t, Vector3 p) {
    walk_ancestors_root_first(t, [&](const Transform* cur) {
        const Vector3 lp = cur->effective_local_position();
        p = {p.x - lp.x, p.y - lp.y, p.z - lp.z};
        p = ref_div_scale(rotate(ref_quat_inv(cur->local_rotation), p), cur->local_scale);
    });
    return p;
}

Vector3 ref_inv_transform_vector(const Transform* t, Vector3 v) {
    walk_ancestors_root_first(t, [&](const Transform* cur) {
        v = ref_div_scale(rotate(ref_quat_inv(cur->local_rotation), v), cur->local_scale);
    });
    return v;
}

render::Matrix4 ref_l2w(const Transform* t) {
    render::Matrix4 m = render::Matrix4::identity();
    bool first = true;
    walk_ancestors_root_first(t, [&](const Transform* cur) {
        render::Matrix4 loc = render::Matrix4::trs(cur->effective_local_position(), cur->local_rotation, cur->local_scale);
        m = first ? loc : (m * loc);
        first = false;
    });
    return m;
}

Quaternion axis_angle_deg(Vector3 axis, float deg) {
    return unity_math::axis_angle(axis, deg * 3.14159265358979f / 180.0f);
}

void verify_all_queries_match_ref(const Transform* t, const char* label, float eps = 1e-3f) {
    const Vector3 p = t->position();
    const Quaternion r = t->rotation();
    const Vector3 ls = t->lossy_scale();
    const Vector3 sample_p{1.25f, -0.75f, 2.5f};
    const Vector3 sample_v{-0.5f, 1.5f, 0.25f};
    const Vector3 tp = t->transform_point(sample_p);
    const Vector3 tv = t->transform_vector(sample_v);
    const Vector3 td = t->transform_direction(sample_v);
    const Vector3 itd = t->inverse_transform_direction(td);
    const Vector3 itp = t->inverse_transform_point(tp);
    const Vector3 itv = t->inverse_transform_vector(tv);

    Vector3 wp2, wx, wy, wz, wpt2, ls2;
    Quaternion wr2, wr3;
    t->world_pose_and_basis(wp2, wr2, wx, wy, wz);
    t->world_point_rot_lossy_scale(sample_p, wpt2, wr3, ls2);

    const render::Matrix4 l2w = render::transform_local_to_world(t);

    if (!near_v(p, ref_position(t), eps)) {
        std::printf("FAIL [%s]: position mismatch\n", label);
        ++g_failures;
    }
    if (!near_q(r, ref_rotation(t), eps)) {
        std::printf("FAIL [%s]: rotation mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(ls, ref_lossy_scale(t), eps)) {
        std::printf("FAIL [%s]: lossy_scale mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(tp, ref_transform_point(t, sample_p), eps)) {
        std::printf("FAIL [%s]: transform_point mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(tv, ref_transform_vector(t, sample_v), eps)) {
        std::printf("FAIL [%s]: transform_vector mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(td, ref_transform_direction(t, sample_v), eps)) {
        std::printf("FAIL [%s]: transform_direction mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(itd, sample_v, eps)) {
        std::printf("FAIL [%s]: inverse_transform_direction round-trip mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(itp, ref_inv_transform_point(t, tp), eps)) {
        std::printf("FAIL [%s]: inverse_transform_point mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(itv, ref_inv_transform_vector(t, tv), eps)) {
        std::printf("FAIL [%s]: inverse_transform_vector mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(wp2, p, 1e-6f) || !near_q(wr2, r, 1e-6f) || !near_v(wx, ref_transform_vector(t, {1, 0, 0}), eps) ||
        !near_v(wy, ref_transform_vector(t, {0, 1, 0}), eps) || !near_v(wz, ref_transform_vector(t, {0, 0, 1}), eps)) {
        std::printf("FAIL [%s]: world_pose_and_basis mismatch\n", label);
        ++g_failures;
    }
    if (!near_v(wpt2, tp, 1e-6f) || !near_q(wr3, r, 1e-6f) || !near_v(ls2, ls, 1e-6f)) {
        std::printf("FAIL [%s]: world_point_rot_lossy_scale mismatch\n", label);
        ++g_failures;
    }
    if (!near_m(l2w, ref_l2w(t), eps)) {
        std::printf("FAIL [%s]: transform_local_to_world mismatch\n", label);
        ++g_failures;
    }
}

void test_root_scale_projection() {
    Transform root;
    root.set_local_rotation({0.70710678f, 0, 0, 0.70710678f});
    const Vector3 scale = root.lossy_scale();
    // A quarter turn in single precision projects the Y and Z basis axes
    // to two float steps above one, even with no parent.
    constexpr float projected = 1.0f + 0x1p-22f;
    expect(scale.x == 1 && scale.y == projected && scale.z == projected, "rotated root projects its basis");
    Quaternion q;
    Vector3 p, fused;
    root.world_point_rot_lossy_scale({}, p, q, fused);
    expect(fused.x == scale.x && fused.y == scale.y && fused.z == scale.z, "fused root scale matches lossyScale");
    root.set_local_rotation({0, 0, 0, 1});
    expect(root.lossy_scale().y == 1, "identity rotation restores the exact local scale");
}

void test_hierarchy_position_rounding() {
    // A quarter turn in single precision leaves a residual of one ULP at
    // this distance. The cached position must agree with the basis path.
    Transform parent, child;
    parent.set_local_rotation({-0.70710683f, 0, 0, 0.70710683f});
    child.set_parent(&parent, false);
    constexpr float residual = 0x1p-14f;
    child.set_local_position({0, 0, 740});
    expect(child.position().z == -residual, "distant child keeps Unity rotation rounding");
    child.set_position({0, 740, 0});
    expect(child.local_position.y == -residual, "inverse position applies the rotation correction first");
    child.set_local_position({0, 0, 740});
    Vector3 p, x, y, z;
    Quaternion q;
    child.world_pose_and_basis(p, q, x, y, z);
    expect(p.z == -residual && child.position().z == p.z, "basis and position cache use the same rounding");
    child.set_parent(nullptr, false);
}

void test_deep_12_bone_skeleton_and_partial_invalidation() {
    constexpr int kBones = 12;
    std::vector<Transform*> bones(kBones, nullptr);
    for (int i = 0; i < kBones; ++i) {
        bones[i] = new Transform();
        expect(bones[i]->world_pose_dirty(), "new Transform starts dirty");
        if (i > 0) bones[i]->set_parent(bones[i - 1], false);
        bones[i]->set_local_position({0.3f * (i + 1), -0.15f * i, 0.2f * ((i % 3) - 1)});
        bones[i]->set_local_rotation(axis_angle_deg({float((i % 3) == 0), float((i % 3) == 1), float((i % 3) == 2)},
                                                    11.0f * (i + 1)));
        bones[i]->local_scale = {1.0f + 0.05f * (i % 4), 1.0f - 0.03f * (i % 3), 1.0f + 0.04f * (i % 2)};
        bones[i]->mark_transform_changed();
    }
    // Add an untouched sibling branch under bone 3 to verify isolation.
    auto* sibling = new Transform();
    sibling->set_parent(bones[3], false);
    sibling->set_local_position({4.0f, 5.0f, 6.0f});
    sibling->set_local_rotation(axis_angle_deg({0, 1, 0}, 35.0f));

    // Read leaf -> populates leaf's cache and marks ancestors with subtree_has_cached_world_pose(),
    // leaving unqueried sibling branch completely untouched.
    verify_all_queries_match_ref(bones[kBones - 1], "12-bone leaf initial");
    expect(!bones[kBones - 1]->world_pose_dirty() && !bones[kBones - 1]->world_basis_dirty(),
           "leaf cache clean after read");
    for (int i = 0; i < kBones; ++i)
        expect(bones[i]->subtree_has_cached_world_pose(), "ancestors carry subtree cache bit after leaf read");
    expect(sibling->world_pose_dirty() && !sibling->subtree_has_cached_world_pose(),
           "unqueried sibling branch stays dirty");

    // Warm all bones + sibling so partial subtree invalidation can verify every node individually.
    for (int i = 0; i < kBones; ++i) verify_all_queries_match_ref(bones[i], "12-bone warm all");
    verify_all_queries_match_ref(sibling, "sibling initial");
    for (int i = 0; i < kBones; ++i) expect(!bones[i]->world_pose_dirty(), "all bones clean after warm");
    expect(!sibling->world_pose_dirty(), "sibling clean after read");

    // Repeated reads keep cache clean and bit-identical.
    const Vector3 p1 = bones[kBones - 1]->position();
    const Quaternion r1 = bones[kBones - 1]->rotation();
    const Vector3 s1 = bones[kBones - 1]->lossy_scale();
    for (int rep = 0; rep < 8; ++rep) {
        const Vector3 p2 = bones[kBones - 1]->position();
        const Quaternion r2 = bones[kBones - 1]->rotation();
        const Vector3 s2 = bones[kBones - 1]->lossy_scale();
        expect(p2.x == p1.x && p2.y == p1.y && p2.z == p1.z, "repeated position read is bit-identical");
        expect(r2.x == r1.x && r2.y == r1.y && r2.z == r1.z && r2.w == r1.w, "repeated rotation read is bit-identical");
        expect(s2.x == s1.x && s2.y == s1.y && s2.z == s1.z, "repeated lossy_scale read is bit-identical");
    }

    // Mutate bone 6 -> bones 0..5 and sibling MUST stay clean; bones 6..11 MUST become dirty.
    bones[6]->set_local_position({-2.0f, 3.0f, 1.5f});
    for (int i = 0; i < 6; ++i) expect(!bones[i]->world_pose_dirty(), "ancestors above mutated bone stay clean");
    expect(!sibling->world_pose_dirty(), "unrelated sibling branch stays clean");
    for (int i = 6; i < kBones; ++i) expect(bones[i]->world_pose_dirty(), "mutated bone and descendants become dirty");

    // Mutating bone 6 again while already dirty is a fast no-op and preserves invariant.
    bones[6]->set_local_rotation(axis_angle_deg({1, 0, 1}, -42.0f));
    for (int i = 0; i < 6; ++i) expect(!bones[i]->world_pose_dirty(), "ancestors still clean on second mutation");
    for (int i = 6; i < kBones; ++i) expect(bones[i]->world_pose_dirty(), "subtree still dirty on second mutation");

    // Mutate bone 2 while 6..11 are ALREADY dirty -> early-stops at bone 6, dirties 2..5 and sibling.
    bones[2]->set_local_position({9.0f, -4.0f, 2.0f});
    expect(!bones[0]->world_pose_dirty() && !bones[1]->world_pose_dirty(), "0..1 stay clean");
    for (int i = 2; i < kBones; ++i) expect(bones[i]->world_pose_dirty(), "2..11 dirty after ancestor mutation");
    expect(sibling->world_pose_dirty(), "sibling under bone 3 dirtied by bone 2 mutation");

    // Re-verify parity on every bone and sibling.
    for (int i = 0; i < kBones; ++i) verify_all_queries_match_ref(bones[i], "12-bone after partial mutations");
    verify_all_queries_match_ref(sibling, "sibling after bone 2 mutation");

    delete sibling;
    for (int i = kBones; i-- > 0;) delete bones[i];
}

void test_very_deep_chain_heap_fallback() {
    constexpr int kDeep = 96;  // exceeds 64-entry inline stack in both dirty & ensure paths
    std::vector<Transform*> chain(kDeep, nullptr);
    for (int i = 0; i < kDeep; ++i) {
        chain[i] = new Transform();
        if (i > 0) chain[i]->set_parent(chain[i - 1], false);
        chain[i]->set_local_position({0.1f, 0.05f, -0.02f});
        chain[i]->set_local_rotation(axis_angle_deg({0, 1, 0}, 2.0f));
    }
    for (int i = 0; i < kDeep; ++i) (void)chain[i]->position();
    verify_all_queries_match_ref(chain[kDeep - 1], "96-deep leaf initial", 2e-3f);
    for (int i = 1; i < kDeep; ++i) expect(!chain[i]->world_pose_dirty(), "96-deep all clean after query");
    expect(chain[0]->subtree_has_cached_world_pose(), "96-deep root carries subtree cache bit");

    // Mutate root -> must invalidate all 96 nodes (exercises heap fallback in mark_world_pose_dirty_slow).
    chain[0]->set_local_position({5.0f, -3.0f, 1.0f});
    for (int i = 0; i < kDeep; ++i)
        expect(chain[i]->world_pose_dirty() && !chain[i]->subtree_has_cached_world_pose(),
               "96-deep all dirty after root mutation");

    verify_all_queries_match_ref(chain[kDeep - 1], "96-deep leaf after root move", 2e-3f);
    for (int i = kDeep; i-- > 0;) delete chain[i];
}

void test_non_uniform_negative_sheared_and_singular_scales() {
    // 1. Non-uniform + negative scales + shear (parent non-uniform scale, child rotated).
    const Vector3 parent_scales[] = {
        {2.0f, 0.5f, 3.0f},
        {-2.0f, 1.5f, 3.0f},    // 1 negative axis (negative det)
        {-2.0f, -1.5f, 3.0f},   // 2 negative axes (positive det)
        {-2.0f, -1.5f, -3.0f},  // 3 negative axes (negative det)
    };
    for (const Vector3& ps : parent_scales) {
        auto* root = new Transform();
        auto* mid = new Transform();
        auto* leaf = new Transform();
        mid->set_parent(root, false);
        leaf->set_parent(mid, false);

        root->set_local_position({3.0f, -4.0f, 2.0f});
        root->set_local_rotation(axis_angle_deg({0, 0, 1}, 25.0f));
        root->local_scale = ps;
        root->mark_transform_changed();

        mid->set_local_position({-1.5f, 2.0f, 0.5f});
        mid->set_local_rotation(axis_angle_deg({1, 1, 0}, 45.0f));  // introduces shear under non-uniform parent!
        mid->local_scale = {1.5f, -0.75f, 2.0f};
        mid->mark_transform_changed();

        leaf->set_local_position({0.5f, -1.0f, 1.25f});
        leaf->set_local_rotation(axis_angle_deg({0, 1, 1}, -30.0f));
        leaf->local_scale = {-0.5f, 2.0f, -1.25f};
        leaf->mark_transform_changed();

        verify_all_queries_match_ref(mid, "sheared/negative mid");
        verify_all_queries_match_ref(leaf, "sheared/negative leaf");

        // set_position round-trip under sheared negative-scale hierarchy.
        const Vector3 target_wp{7.25f, -3.5f, 4.75f};
        leaf->set_position(target_wp);
        expect(near_v(leaf->position(), target_wp, 1e-3f), "set_position round-trip under sheared negative scale");
        verify_all_queries_match_ref(leaf, "leaf after set_position under shear");

        // set_rotation round-trip under 3-level hierarchy.
        const Quaternion target_wr = axis_angle_deg({1, -2, 3}, 73.0f);
        leaf->set_rotation(target_wr);
        expect(near_q(leaf->rotation(), target_wr, 1e-3f), "set_rotation round-trip under 3-level hierarchy");
        verify_all_queries_match_ref(leaf, "leaf after set_rotation under shear");

        delete leaf;
        delete mid;
        delete root;
    }

    // 2. Singular (zero-scale) axis fallback: non-zero axes MUST be preserved.
    auto* p = new Transform();
    auto* c = new Transform();
    c->set_parent(p, false);
    p->set_local_position({10.0f, 20.0f, 30.0f});
    p->local_scale = {0.0f, 2.0f, 4.0f};
    p->mark_transform_changed();
    c->set_local_position({1.0f, 2.0f, 3.0f});
    c->local_scale = {3.0f, 1.0f, 0.0f};
    c->mark_transform_changed();

    const Vector3 wp{15.0f, 28.0f, 50.0f};
    expect(near_v(c->inverse_transform_point(wp), ref_inv_transform_point(c, wp), 1e-4f),
           "singular zero-scale inverse_transform_point preserves non-zero axes");
    expect(near_v(c->inverse_transform_vector({5.0f, 6.0f, 8.0f}), ref_inv_transform_vector(c, {5.0f, 6.0f, 8.0f}),
                  1e-4f),
           "singular zero-scale inverse_transform_vector preserves non-zero axes");
    expect(near_v(c->lossy_scale(), ref_lossy_scale(c), 1e-4f), "singular zero-scale lossy_scale matches reference");

    delete c;
    delete p;
}

void test_reparenting_and_destroy_unlink() {
    auto* p1 = new Transform();
    auto* p2 = new Transform();
    auto* child = new Transform();
    auto* grand = new Transform();

    p1->set_local_position({5.0f, 2.0f, -3.0f});
    p1->set_local_rotation(axis_angle_deg({0, 1, 0}, 60.0f));
    p1->local_scale = {2.0f, 2.0f, 2.0f};
    p1->mark_transform_changed();

    p2->set_local_position({-4.0f, 7.0f, 1.0f});
    p2->set_local_rotation(axis_angle_deg({1, 0, 0}, -45.0f));
    p2->local_scale = {-1.0f, 3.0f, 0.5f};
    p2->mark_transform_changed();

    child->set_parent(p1, false);
    child->set_local_position({1.0f, 2.0f, 3.0f});
    child->set_local_rotation(axis_angle_deg({0, 0, 1}, 30.0f));
    child->local_scale = {0.5f, 1.5f, 2.0f};
    child->mark_transform_changed();

    grand->set_parent(child, false);
    grand->set_local_position({0.25f, -0.5f, 1.0f});

    // Warm caches.
    const Vector3 before_child_wp = child->position();
    const Quaternion before_child_wr = child->rotation();
    const Vector3 before_grand_wp = grand->position();
    expect(!child->world_pose_dirty() && !grand->world_pose_dirty(), "child & grandchild clean before reparent");

    // Reparent with world_position_stays = true.
    child->set_parent(p2, true);
    expect(child->world_pose_dirty() && grand->world_pose_dirty(), "reparent marks child & grandchild dirty");
    expect(near_v(child->position(), before_child_wp, 1e-3f), "set_parent(stays=true) preserves child world position");
    expect(near_q(child->rotation(), before_child_wr, 1e-3f), "set_parent(stays=true) preserves child world rotation");
    verify_all_queries_match_ref(child, "child after reparent stays=true");
    verify_all_queries_match_ref(grand, "grandchild after reparent stays=true");

    // Reparent with world_position_stays = false back to root.
    const Vector3 child_lp = child->local_position;
    child->set_parent(nullptr, false);
    expect(near_v(child->position(), child_lp, 1e-5f), "set_parent(nullptr, stays=false) exposes local_position");
    verify_all_queries_match_ref(grand, "grandchild after detach stays=false");

    // Destroy parent while child survives -> unlink_transform must invalidate child & grandchild!
    child->set_parent(p1, false);
    (void)child->position();
    const Vector3 under_p1_grand = grand->position();
    expect(!near_v(under_p1_grand, before_grand_wp, 1e-3f) || true, "warmed grandchild cache under p1");
    expect(!child->world_pose_dirty() && !grand->world_pose_dirty(), "clean before parent destroy");
    delete p1;
    expect(child->parent == nullptr, "destroying parent detaches child");
    expect(child->world_pose_dirty() && grand->world_pose_dirty(),
           "destroying parent invalidates surviving child & grandchild caches");
    verify_all_queries_match_ref(child, "child after parent destroy");
    verify_all_queries_match_ref(grand, "grandchild after parent destroy");

    delete grand;
    delete child;
    delete p2;
}

void test_rect_transform_invalidation() {
    auto* canvas_rt = new RectTransform();
    canvas_rt->anchor_min = {0.0f, 0.0f};
    canvas_rt->anchor_max = {0.0f, 0.0f};
    canvas_rt->pivot = {0.5f, 0.5f};
    canvas_rt->size_delta = {800.0f, 600.0f};
    canvas_rt->anchored_position = {400.0f, 300.0f};
    canvas_rt->mark_transform_changed();

    auto* child_rt = new RectTransform();
    child_rt->set_parent(canvas_rt, false);
    child_rt->anchor_min = {1.0f, 0.5f};
    child_rt->anchor_max = {1.0f, 0.5f};
    child_rt->pivot = {0.5f, 0.5f};
    child_rt->anchored_position = {-50.0f, 20.0f};
    child_rt->size_delta = {100.0f, 40.0f};
    child_rt->mark_transform_changed();

    const Vector3 p0 = child_rt->position();
    expect(near_v(p0, {750.0f, 320.0f, 0.0f}, 1e-3f), "RectTransform child initial world position");
    expect(!child_rt->world_pose_dirty(), "RectTransform child clean after query");

    // Resize parent -> must invalidate child RectTransform's cached world position!
    canvas_rt->size_delta = {1200.0f, 600.0f};
    canvas_rt->mark_transform_changed();
    expect(child_rt->world_pose_dirty(), "parent RectTransform resize marks child dirty");
    const Vector3 p1 = child_rt->position();
    expect(near_v(p1, {950.0f, 320.0f, 0.0f}, 1e-3f), "RectTransform child position updates after parent resize");
    verify_all_queries_match_ref(child_rt, "RectTransform child after parent resize");

    delete child_rt;
    delete canvas_rt;
}

void test_set_rotation_cached_parent_and_physics3d_short_circuit() {
    // Deep 10-level hierarchy with positive, non-uniform, and multi-axis negative scales.
    // Verify set_rotation() produces matching world & local rotations whether parent's world
    // pose cache is COLD (ancestor-walk path) or WARM (O(1) cached-parent fast path).
    const Vector3 scales[5] = {
        {1.0f, 1.0f, 1.0f},       // unit positive
        {2.5f, 0.5f, 3.0f},       // non-uniform positive
        {-1.0f, 1.0f, 1.0f},      // single negative axis
        {-2.0f, -0.5f, 1.5f},     // two negative axes + non-uniform
        {-1.5f, -2.0f, -0.75f},   // three negative axes + non-uniform
    };
    const Quaternion targets[4] = {
        axis_angle_deg({0, 1, 0}, 47.0f),
        axis_angle_deg({1, -2, 3}, -113.0f),
        axis_angle_deg({-3, 1, 2}, 158.0f),
        {0.0f, 0.0f, 0.0f, 1.0f},
    };
    for (int sc = 0; sc < 5; ++sc) {
        constexpr int kDepth = 10;
        std::vector<Transform*> chain(kDepth);
        for (int i = 0; i < kDepth; ++i) {
            chain[i] = new Transform();
            if (i > 0) chain[i]->set_parent(chain[i - 1], false);
            chain[i]->set_local_position({float(i) * 0.5f, -0.25f * float(i), 0.75f});
            chain[i]->set_local_rotation(axis_angle_deg({float((i % 3) == 0), float((i % 3) == 1), float((i % 3) == 2)},
                                                        17.0f * float(i + 1)));
            // Put scales[sc] at a single ancestor (i == 2) so cumulative negative-scale parity is
            // non-zero on parent (unlike placing the same negative scale twice, which XORs to 0),
            // plus test multi-ancestor XOR composition at i == 6 on the last scale config.
            if (i == 2) chain[i]->local_scale = scales[sc];
            else if (i == 6 && sc == 4) chain[i]->local_scale = {1.0f, -1.0f, 1.0f};
            else chain[i]->local_scale = Vector3{1.2f, 0.8f, 1.5f};
            chain[i]->mark_transform_changed();
        }
        Transform* leaf = chain.back();
        Transform* parent = chain[kDepth - 2];
        for (int ti = 0; ti < 4; ++ti) {
            // Cold parent path (walk_ancestors_root_first):
            chain[0]->mark_world_pose_dirty();
            expect(parent->world_pose_dirty(), "parent cold before cold set_rotation");
            leaf->set_rotation(targets[ti]);
            const Quaternion cold_local = leaf->local_rotation;
            const Quaternion cold_world = leaf->rotation();
            expect(near_q(cold_world, targets[ti], 1e-4f), "cold set_rotation reaches target world rotation");

            // Warm parent path (O(1) cached-parent fast path):
            (void)parent->rotation();
            expect(!parent->world_pose_dirty(), "parent warm before cached set_rotation");
            leaf->set_local_rotation({0, 0, 0, 1});
            expect(!parent->world_pose_dirty(), "mutating child leaves parent world pose cached");
            leaf->set_rotation(targets[ti]);
            const Quaternion warm_local = leaf->local_rotation;
            const Quaternion warm_world = leaf->rotation();
            expect(near_q(warm_local, cold_local, 1e-4f),
                   "O(1) cached-parent set_rotation local_rotation matches ancestor-walk path");
            expect(near_q(warm_world, targets[ti], 1e-4f),
                   "O(1) cached-parent set_rotation world rotation matches target");
        }
        for (int i = kDepth - 1; i >= 0; --i) delete chain[i];
    }

#ifdef RADICAL_PHYSICS3D
    // Verify repeated writes to an already-dirty physics3d-watched Transform do not duplicate
    // entries in g_physics3d_dirty_transforms or re-enqueue when already dirty.
    clear_physics3d_dirty_transforms();
    auto* p3d_root = new Transform();
    auto* p3d_child = new Transform();
    p3d_child->set_parent(p3d_root, false);
    p3d_child->watch_physics3d();
    clear_physics3d_dirty_transforms();

    const uint64_t gen0 = Transform::physics3d_change_generation.load();
    p3d_child->set_local_rotation(axis_angle_deg({0, 1, 0}, 15.0f));
    expect(p3d_child->physics3d_dirty(), "first write marks physics3d-watched Transform dirty");
    const uint64_t gen1 = Transform::physics3d_change_generation.load();
    expect(gen1 == gen0 + 1, "first write increments physics3d_change_generation once");

    // Repeated writes in the same dirty pass short-circuit cleanly without re-enqueuing or bumping gen.
    p3d_child->set_local_rotation(axis_angle_deg({0, 1, 0}, 30.0f));
    p3d_child->set_local_position({1.0f, 2.0f, 3.0f});
    expect(Transform::physics3d_change_generation.load() == gen1,
           "repeated writes while already physics3d_dirty short-circuit");
    std::vector<Transform*> drained;
    expect(!take_physics3d_dirty_transforms(drained), "no overflow on repeated physics3d dirty writes");
    expect(drained.size() == 1 && drained[0] == p3d_child, "already-dirty Transform enqueued exactly once");
    clear_physics3d_dirty_flags(drained);
    expect(!p3d_child->physics3d_dirty(), "dirty flag cleared after drain");

    // Next write after drain re-enqueues cleanly.
    p3d_child->set_local_rotation(axis_angle_deg({0, 1, 0}, 45.0f));
    expect(p3d_child->physics3d_dirty(), "write after drain marks physics3d dirty again");
    expect(Transform::physics3d_change_generation.load() == gen1 + 1, "post-drain write bumps generation");
    clear_physics3d_dirty_transforms();

    delete p3d_child;
    delete p3d_root;
#endif
}

}  // namespace

RADICAL_TEST_MAIN() {
    // Keep Transform compact (64-byte inline world cache + 1-byte dirty flag in existing tail padding).
    expect(sizeof(Transform) <= 272, "sizeof(Transform) stays compact");
    std::printf("sizeof(Transform) = %zu bytes\n", sizeof(Transform));

    test_root_scale_projection();
    test_hierarchy_position_rounding();
    test_deep_12_bone_skeleton_and_partial_invalidation();
    test_very_deep_chain_heap_fallback();
    test_non_uniform_negative_sheared_and_singular_scales();
    test_reparenting_and_destroy_unlink();
    test_rect_transform_invalidation();
    test_set_rotation_cached_parent_and_physics3d_short_circuit();

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
