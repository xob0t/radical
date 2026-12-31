// Transform.localToWorldMatrix / worldToLocalMatrix (bindings/core.cpp) and render::transform_local_to_world count
// every ancestor, however deep. A sprite's bone chain nests about a hundred transforms (Rubinite's puppet strings:
// 89 bones under 5 parents); a cap of 64 dropped the top ancestors from the tip bones' matrices, which SpriteSkin
// multiplies, so the strings' tails drew off by the dropped ancestors' offsets. Headless.
#include <cmath>
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near_eq(float a, float b) { return std::fabs(a - b) < 1e-3f; }

// A chain of `depth` transforms under a root at (5, 7, 0) turned 90 degrees about z; each child 0.25 along its
// parent's x and turned 2 degrees more, so every level changes the tip's world position.
std::vector<Transform*> chain(int depth) {
    std::vector<Transform*> ts;
    for (int i = 0; i < depth; i++) {
        auto* t = new Transform();
        const float half = (i == 0 ? 90.0f : 2.0f) * 0.5f * 3.14159265f / 180.0f;
        t->local_rotation = {0, 0, std::sin(half), std::cos(half)};
        t->set_local_position(i == 0 ? Vector3{5, 7, 0} : Vector3{0.25f, 0, 0});
        if (i > 0) t->set_parent(ts.back(), false);
        ts.push_back(t);
    }
    return ts;
}

}  // namespace

RADICAL_TEST_MAIN() {
    using MatF = void (*)(intptr_t, render::Matrix4*);
    auto l2w = reinterpret_cast<MatF>(icalls::registered_for_test(
        "UnityEngine.Transform::get_localToWorldMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)"));
    auto w2l = reinterpret_cast<MatF>(icalls::registered_for_test(
        "UnityEngine.Transform::get_worldToLocalMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)"));
    if (!l2w || !w2l) {
        expect(false, "the matrix icalls are registered");
        return 1;
    }
    for (int depth : {10, 64, 65, 100}) {
        std::vector<Transform*> ts = chain(depth);
        Transform* tip = ts.back();
        const Vector3 p = tip->position();  // walks every parent
        render::Matrix4 m = render::transform_local_to_world(tip);
        render::Matrix4 mi;
        l2w(reinterpret_cast<intptr_t>(tip), &mi);
        render::Matrix4 inv;
        w2l(reinterpret_cast<intptr_t>(tip), &inv);
        render::Matrix4 id = mi * inv;
        char what[160];
        std::snprintf(what, sizeof what, "depth %d: the matrix's translation is the tip's position (%.3f, %.3f)", depth,
                      p.x, p.y);
        expect(near_eq(m.at(0, 3), p.x) && near_eq(m.at(1, 3), p.y) && near_eq(m.at(2, 3), p.z), what);
        std::snprintf(what, sizeof what, "depth %d: localToWorldMatrix is the renderer's matrix", depth);
        bool same = true;
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) same = same && mi.at(r, c) == m.at(r, c);
        expect(same, what);
        std::snprintf(what, sizeof what, "depth %d: worldToLocalMatrix is its inverse", depth);
        bool identity = true;
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) identity = identity && near_eq(id.at(r, c), r == c ? 1.0f : 0.0f);
        expect(identity, what);

        const Vector3 local_p{1.25f, -0.5f, 0.75f};
        const Vector3 world_p = tip->transform_point(local_p);
        const Vector3 rt_p = tip->inverse_transform_point(world_p);
        std::snprintf(what, sizeof what, "depth %d: iterative inverse_transform_point round-trips", depth);
        expect(near_eq(rt_p.x, local_p.x) && near_eq(rt_p.y, local_p.y) && near_eq(rt_p.z, local_p.z), what);

        const Vector3 local_v{0.5f, 1.5f, -0.25f};
        const Vector3 world_v = tip->transform_vector(local_v);
        const Vector3 rt_v = tip->inverse_transform_vector(world_v);
        std::snprintf(what, sizeof what, "depth %d: iterative inverse_transform_vector round-trips", depth);
        expect(near_eq(rt_v.x, local_v.x) && near_eq(rt_v.y, local_v.y) && near_eq(rt_v.z, local_v.z), what);
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
