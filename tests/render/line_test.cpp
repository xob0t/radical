// LineRenderer and TrailRenderer (render/line.h, bindings/line.cpp), headless: the strip build_line_geometry makes (two
// vertices per point, the width curve and multiplier, the colour gradient, the texture modes, local or world space, a
// loop, clockwise triangles as the camera sees them), the position and width icalls, and a trail's points (made as the
// transform moves minVertexDistance, dropped after `time`, the strip from the head, emitting, autodestruct, the icalls).
#include <cmath>
#include <cstdio>

#include "core/object.h"
#include "player/player.h"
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
    NativeKeyframe k{};
    k.time = 0;
    k.value = 1;
    k.in_weight = k.out_weight = 1.0f / 3;
    lr->width_curve.set_keys({k});  // 1 wide (an empty curve is 0 wide)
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

    // 2b. Bounds: world-space points under a moved transform, padded by the widest key; mitred corners; loops.
    {
        LineRenderer* lr = make_line({100, 0, 0});
        lr->positions = {{0, 0, 0}, {3, 0, 0}};
        lr->width_multiplier = 2;
        Vector3 c, e;
        lr->compute_world_bounds(c, e);
        expect(eq(c.x, 1.5f) && eq(e.x, 2.5f) && eq(e.y, 1.0f),
               "world space: the bounds hold the points where they are, padded by half the width");
        lr->has_custom_bounds = true;
        lr->custom_bounds_center = {0, 0, 0};
        lr->custom_bounds_extents = {7, 7, 7};
        lr->compute_world_bounds(c, e);
        expect(eq(c.x, 100) && eq(e.x, 7), "custom bounds win");
        lr->has_custom_bounds = false;
        lr->positions = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}};
        lr->width_multiplier = 1;
        LineGeometry g;
        build_line_geometry(lr, cam_forward, g);
        const float dx = g.positions[3].x - g.positions[2].x, dy = g.positions[3].y - g.positions[2].y;
        expect(eq(std::sqrt(dx * dx + dy * dy), std::sqrt(2.0f)), "a 90-degree corner is mitred to sqrt(2) wide");
        lr->loop = true;
        build_line_geometry(lr, cam_forward, g);
        expect(g.positions.size() == 8, "a loop of three points closes");
        lr->positions = {{0, 0, 0}, {1, 0, 0}};
        build_line_geometry(lr, cam_forward, g);
        expect(g.positions.size() == 4, "a loop of two points doesn't");
        lr->width_curve.set_keys({});
        build_line_geometry(lr, cam_forward, g);
        expect(eq(g.positions[0].y, g.positions[1].y), "an empty width curve is 0 wide");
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

    // 4. A trail: points as the transform moves, the strip from the head (t = age / time), expiry, emitting.
    {
        auto* go = new GameObject();
        auto* t = new Transform();
        go->add_component(t);
        auto* tr = new TrailRenderer();
        go->add_component(tr);
        NativeKeyframe k0{}, k1{};
        k0.time = 0;
        k0.value = 1;
        k1.time = 1;
        k1.value = 0;
        k0.in_weight = k0.out_weight = k1.in_weight = k1.out_weight = 1.0f / 3;
        tr->width_curve.set_keys({k0, k1});  // 1 wide at the head, 0 at the tail
        tr->time = 1;
        tr->min_vertex_distance = 0.1f;
        auto frame = [&](double time, Vector3 at) {
            player::state.frame_count++;
            player::state.time = time;
            t->set_local_position(at);
            return tr->update();
        };
        frame(0, {0, 0, 0});
        frame(0.25, {1, 0, 0});
        frame(0.5, {1.05f, 0, 0});
        expect(tr->points.size() == 2, "a point each time the transform moves minVertexDistance, not less");
        LineGeometry g;
        expect(build_trail_geometry(tr, cam_forward, g) && g.positions.size() == 6,
               "the strip runs from the head (the transform) through the points");
        expect(eq(g.positions[0].x, 1.05f) && eq(g.positions[2].x, 1) && eq(g.positions[4].x, 0),
               "the head first, then the points newest to oldest");
        const float w_head = std::fabs(g.positions[1].y - g.positions[0].y);
        const float w_mid = std::fabs(g.positions[3].y - g.positions[2].y);  // 0.25 s old
        const float w_tail = std::fabs(g.positions[5].y - g.positions[4].y);  // 0.5 s old
        expect(eq(w_head, 1) && w_mid < w_head && w_tail < w_mid && eq(w_tail, tr->width_at(0.5f)),
               "each point's width from its age over time");
        frame(1.3, {1.05f, 0, 0});
        expect(tr->points.size() == 1 && eq(tr->points[0].position.x, 1.05f),
               "points older than time go, and the trail starts again where the transform is");
        tr->emitting = false;
        frame(1.5, {5, 0, 0});
        expect(tr->points.size() == 1, "not emitting: no new points");
        frame(2.5, {5, 0, 0});
        expect(tr->points.empty() && !build_trail_geometry(tr, cam_forward, g), "once every point expired, nothing draws");
        tr->autodestruct = true;
        expect(!frame(2.6, {5, 0, 0}), "autodestruct: the GameObject goes once the trail is empty for time");

        // The icalls.
        tr->autodestruct = false;
        const auto self = reinterpret_cast<intptr_t>(tr);
        auto add = icall<void (*)(intptr_t, const Vector3*)>("UnityEngine.TrailRenderer::AddPosition_Injected(System.IntPtr,UnityEngine.Vector3&)");
        auto count = icall<int32_t (*)(intptr_t)>("UnityEngine.TrailRenderer::get_positionCount_Injected(System.IntPtr)");
        auto clear = icall<void (*)(intptr_t)>("UnityEngine.TrailRenderer::Clear_Injected(System.IntPtr)");
        auto set_time = icall<void (*)(intptr_t, float)>("UnityEngine.TrailRenderer::set_time_Injected(System.IntPtr,System.Single)");
        auto get_end = icall<float (*)(intptr_t)>("UnityEngine.TrailRenderer::get_endWidth_Injected(System.IntPtr)");
        if (!add || !count || !clear || !set_time || !get_end) {
            expect(false, "the TrailRenderer icalls are registered");
        } else {
            const Vector3 a{1, 0, 0}, b{2, 0, 0};
            add(self, &a);
            add(self, &b);
            expect(count(self) == 2 && eq(tr->points[1].position.x, 2), "AddPosition adds points at the end");
            clear(self);
            set_time(self, 3);
            expect(count(self) == 0 && eq(tr->time, 3) && eq(get_end(self), 0), "Clear, time and endWidth");
        }
    }

    // 5. A trail that stops emitting fades where it was; Stretch UVs over its length; autodestruct when idle.
    {
        auto make_trail = [](Transform*& t) {
            auto* go = new GameObject();
            t = new Transform();
            go->add_component(t);
            auto* tr = new TrailRenderer();
            go->add_component(tr);
            NativeKeyframe k0{}, k1{};
            k0.time = 0;
            k0.value = 1;
            k1.time = 1;
            k1.value = 0;
            k0.in_weight = k0.out_weight = k1.in_weight = k1.out_weight = 1.0f / 3;
            tr->width_curve.set_keys({k0, k1});
            tr->time = 1;
            tr->min_vertex_distance = 0.1f;
            return tr;
        };
        Transform* t = nullptr;
        TrailRenderer* tr = make_trail(t);
        auto frame = [&](TrailRenderer* r, Transform* xf, double time, Vector3 at) {
            player::state.frame_count++;
            player::state.time = time;
            xf->set_local_position(at);
            return r->update();
        };
        frame(tr, t, 10.0, {0, 0, 0});
        frame(tr, t, 10.1, {1, 0, 0});
        frame(tr, t, 10.4, {3, 0, 0});
        tr->emitting = false;
        frame(tr, t, 10.5, {50, 0, 0});  // hit: emitting off, the object moved away (pooled)
        LineGeometry g;
        const bool built = build_trail_geometry(tr, cam_forward, g);
        bool near_new = false;
        for (const Vector3& p : g.positions) near_new |= p.x > 10;
        expect(built && g.positions.size() == 6 && !near_new && eq(g.positions[0].x, 3),
               "not emitting: the strip starts at the newest point, not at the moved transform");
        expect(eq(std::fabs(g.positions[1].y - g.positions[0].y), tr->width_at(0.1f)),
               "not emitting: the newest point's width from its age");
        expect(eq(g.uv[0].x, 0) && eq(g.uv[2].x, 2.0f / 3) && eq(g.uv[4].x, 1),
               "Stretch: u over the trail's length, not the points' ages");

        // Autodestruct on a trail that keeps emitting without moving.
        Transform* t2 = nullptr;
        TrailRenderer* idle = make_trail(t2);
        idle->time = 0.5f;
        idle->autodestruct = true;
        const bool a = frame(idle, t2, 20.0, {0, 0, 0});
        const bool b = frame(idle, t2, 20.4, {0, 0, 0});
        const bool c = frame(idle, t2, 20.6, {0, 0, 0});
        expect(a && b && !c, "autodestruct: an emitting trail that hasn't moved for time goes");
        Transform* t3 = nullptr;
        TrailRenderer* moving = make_trail(t3);
        moving->time = 0.5f;
        moving->autodestruct = true;
        bool alive = true;
        for (int i = 0; i <= 10; i++) alive &= frame(moving, t3, 30.0 + 0.1 * i, {float(i), 0, 0});
        expect(alive, "autodestruct: a moving trail stays");
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
