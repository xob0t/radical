// LineRenderer (render/line.h, bindings/line.cpp), headless: the strip build_line_geometry makes (two vertices per
// point, the width curve and multiplier, the colour gradient, the texture modes, local or world space, a loop,
// clockwise triangles as the camera sees them) and the position and width icalls.
#include <cmath>
#include <cstdio>

#include "core/object.h"
#include "render/line.h"
#include "scripting/icalls.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool eq(float a, float b) { return std::fabs(a - b) < 1e-4f; }

template <class F>
F icall(const char* name) {
    return reinterpret_cast<F>(icalls::registered_for_test(name));
}

LineRenderer* make_line(Vector3 at) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->set_local_position(at);
    auto* lr = new LineRenderer();
    go->add_component(lr);
    return lr;
}

}  // namespace

int main() {
    const Vector3 cam_forward{0, 0, 1};  // a 2D camera looking down +z

    // 1. Three points along x, world space, width 0.5: the strip, its UVs (Stretch) and winding.
    {
        LineRenderer* lr = make_line({100, 0, 0});
        lr->positions = {{0, 0, 0}, {1, 0, 0}, {3, 0, 0}};
        lr->width_multiplier = 0.5f;
        LineGeometry g;
        expect(build_line_geometry(lr, cam_forward, g) && g.positions.size() == 6 && g.indices.size() == 12,
               "two vertices per point, two triangles per segment");
        expect(eq(g.positions[0].x, 0) && eq(std::fabs(g.positions[0].y), 0.25f) && eq(g.positions[0].y, -g.positions[1].y) &&
                   eq(g.positions[5].x, 3),
               "world space: the points as given, each side at half the width");
        expect(eq(g.uv[0].x, 0) && eq(g.uv[2].x, 1.0f / 3) && eq(g.uv[4].x, 1) && eq(g.uv[0].y, 0) && eq(g.uv[1].y, 1),
               "Stretch: u over the line's length, v across it");
        // Clockwise as seen by a camera looking down +z (x right, y up): a negative signed area in that view.
        const Vector3 &a = g.positions[g.indices[0]], &b = g.positions[g.indices[1]], &c = g.positions[g.indices[2]];
        const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        expect(area < 0, "the triangles are clockwise as the camera sees them (Unity's front faces)");
    }

    // 2. Local space, Tile and per-segment modes, the width curve and the colour gradient.
    {
        LineRenderer* lr = make_line({10, 20, 0});
        lr->use_world_space = false;
        lr->positions = {{0, 0, 0}, {2, 0, 0}, {4, 0, 0}};
        NativeKeyframe k0{}, k1{};
        k0.time = 0;
        k0.value = 1;
        k1.time = 1;
        k1.value = 3;
        k0.in_weight = k0.out_weight = k1.in_weight = k1.out_weight = 1.0f / 3;
        lr->width_curve.set_keys({k0, k1});
        lr->color_gradient.colors[0] = {1, 0, 0, 1};
        lr->color_gradient.colors[1] = {0, 0, 1, 1};
        lr->color_gradient.color_times[0] = 0;
        lr->color_gradient.color_times[1] = 1;
        lr->color_gradient.alphas[0] = lr->color_gradient.alphas[1] = 1;
        lr->color_gradient.alpha_times[1] = 1;
        lr->texture_mode = 1;
        LineGeometry g;
        build_line_geometry(lr, cam_forward, g);
        expect(eq(g.positions[0].x, 10) && eq(g.positions[0].y + g.positions[1].y, 40), "local space: through the transform");
        expect(eq(std::fabs(g.positions[0].y - g.positions[1].y), 1) && eq(std::fabs(g.positions[4].y - g.positions[5].y), 3),
               "the width curve over the length (1 at the start, 3 at the end)");
        expect(eq(g.colors[0].r, 1) && eq(g.colors[4].b, 1), "the colour gradient over the length");
        expect(eq(g.uv[2].x, 2) && eq(g.uv[4].x, 4), "Tile: u in world units");
        lr->texture_mode = 3;
        build_line_geometry(lr, cam_forward, g);
        expect(eq(g.uv[2].x, 1) && eq(g.uv[4].x, 2), "RepeatPerSegment: u = the point's index");
        lr->loop = true;
        build_line_geometry(lr, cam_forward, g);
        expect(g.positions.size() == 8 && eq(g.positions[6].x, g.positions[0].x), "a loop closes back to the first point");
    }

    // 3. The icalls: positionCount, SetPosition / GetPosition, startWidth / endWidth.
    {
        LineRenderer* lr = make_line({0, 0, 0});
        const auto self = reinterpret_cast<intptr_t>(lr);
        auto set_count = icall<void (*)(intptr_t, int32_t)>("UnityEngine.LineRenderer::set_positionCount_Injected(System.IntPtr,System.Int32)");
        auto get_count = icall<int32_t (*)(intptr_t)>("UnityEngine.LineRenderer::get_positionCount_Injected(System.IntPtr)");
        auto set_pos = icall<void (*)(intptr_t, int32_t, const Vector3*)>(
            "UnityEngine.LineRenderer::SetPosition_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&)");
        auto get_pos = icall<void (*)(intptr_t, int32_t, Vector3*)>(
            "UnityEngine.LineRenderer::GetPosition_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&)");
        auto set_start = icall<void (*)(intptr_t, float)>("UnityEngine.LineRenderer::set_startWidth_Injected(System.IntPtr,System.Single)");
        auto get_start = icall<float (*)(intptr_t)>("UnityEngine.LineRenderer::get_startWidth_Injected(System.IntPtr)");
        auto get_end = icall<float (*)(intptr_t)>("UnityEngine.LineRenderer::get_endWidth_Injected(System.IntPtr)");
        if (!set_count || !get_count || !set_pos || !get_pos || !set_start || !get_start || !get_end) {
            expect(false, "the LineRenderer icalls are registered");
        } else {
            set_count(self, 3);
            const Vector3 p{1, 2, 3};
            set_pos(self, 1, &p);
            Vector3 got{0, 0, 0};
            get_pos(self, 1, &got);
            expect(get_count(self) == 3 && eq(got.x, 1) && eq(got.z, 3), "positionCount, SetPosition and GetPosition");
            set_start(self, 0.4f);
            expect(eq(get_start(self), 0.4f) && eq(get_end(self), 1.0f), "startWidth sets the start only");
        }
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
