// LineRenderer and TrailRenderer (render/line.h, bindings/line.cpp), headless: the strip build_line_geometry makes (two
// vertices per point, the width curve and multiplier, the colour gradient, the texture modes, local or world space, a
// loop, clockwise triangles as the camera sees them), the position and width icalls, and a trail's points (made as the
// transform moves minVertexDistance, dropped after `time`, the strip from the head, emitting, autodestruct, the icalls).
#include <cmath>
#include <cstdio>
#include <limits>

#include "core/object.h"
#include "player/player.h"
#include "render/line.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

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

RADICAL_TEST_MAIN() {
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
        lr->set_custom_bounds({0, 0, 0}, {7, 7, 7});
        lr->compute_world_bounds(c, e);
        expect(eq(c.x, 100) && eq(e.x, 7), "custom bounds win");
        lr->reset_custom_bounds();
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
        auto set_end = icall<void (*)(intptr_t, float)>("UnityEngine.LineRenderer::set_endWidth_Injected(System.IntPtr,System.Single)");
        auto get_start = icall<float (*)(intptr_t)>("UnityEngine.LineRenderer::get_startWidth_Injected(System.IntPtr)");
        auto get_end = icall<float (*)(intptr_t)>("UnityEngine.LineRenderer::get_endWidth_Injected(System.IntPtr)");
        if (!set_count || !get_count || !set_pos || !get_pos || !set_start || !set_end || !get_start || !get_end) {
            expect(false, "the LineRenderer icalls are registered");
        } else {
            set_count(self, 3);
            const Vector3 p{1, 2, 3};
            set_pos(self, 1, &p);
            Vector3 got{0, 0, 0};
            get_pos(self, 1, &got);
            expect(get_count(self) == 3 && eq(got.x, 1) && eq(got.z, 3), "positionCount, SetPosition and GetPosition");
            set_count(self, -5);
            expect(get_count(self) == 0, "negative positionCount clamps to 0");
            // Unity: setting startWidth on a 1-key curve updates key 0 in place; endWidth splits into 2 keys.
            set_start(self, 0.4f);
            expect(eq(get_start(self), 0.4f) && eq(get_end(self), 0.4f) && lr->width_curve.keys.size() == 1,
                   "startWidth on 1-key curve updates key 0 in place");
            set_end(self, 1.0f);
            expect(eq(get_start(self), 0.4f) && eq(get_end(self), 1.0f) && lr->width_curve.keys.size() == 2,
                   "endWidth splits 1-key curve into 2 keys");
            set_start(self, 0.25f);
            expect(eq(get_start(self), 0.25f) && eq(get_end(self), 1.0f),
                   "startWidth on 2-key curve updates only the start");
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

        // D5a: TrailRenderer.Clear() must reset had_points so a cleared pooled trail does not autodestruct.
        auto clear_icall = icall<void (*)(intptr_t)>("UnityEngine.TrailRenderer::Clear_Injected(System.IntPtr)");
        auto set_pos_span = icall<void (*)(intptr_t, managed::ManagedSpanWrapper*)>(
            "UnityEngine.TrailRenderer::SetPositions_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)");
        auto set_pos_native = icall<void (*)(intptr_t, intptr_t, int32_t)>(
            "UnityEngine.TrailRenderer::SetPositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)");
        auto get_start_col = icall<void (*)(intptr_t, Color*)>(
            "UnityEngine.LineRenderer::get_startColor_Injected(System.IntPtr,UnityEngine.Color&)");
        auto set_start_col = icall<void (*)(intptr_t, const Color*)>(
            "UnityEngine.LineRenderer::set_startColor_Injected(System.IntPtr,UnityEngine.Color&)");
        auto get_end_col = icall<void (*)(intptr_t, Color*)>(
            "UnityEngine.LineRenderer::get_endColor_Injected(System.IntPtr,UnityEngine.Color&)");
        auto set_end_col = icall<void (*)(intptr_t, const Color*)>(
            "UnityEngine.LineRenderer::set_endColor_Injected(System.IntPtr,UnityEngine.Color&)");
        if (clear_icall && set_pos_span && set_pos_native && get_start_col && set_start_col && get_end_col && set_end_col) {
            Transform* t4 = nullptr;
            TrailRenderer* pooled = make_trail(t4);
            pooled->time = 0.5f;
            pooled->autodestruct = true;
            frame(pooled, t4, 40.0, {0, 0, 0});
            pooled->emitting = false;
            clear_icall(reinterpret_cast<intptr_t>(pooled));
            expect(!pooled->had_points && pooled->points.empty(), "TrailRenderer.Clear() resets had_points");
            expect(frame(pooled, t4, 41.0, {0, 0, 0}), "a cleared pooled trail does not autodestruct");

            // D5b: SetPositions with an empty array (length 0, null pointer) clears points.
            pooled->emitting = true;
            frame(pooled, t4, 42.0, {1, 0, 0});
            expect(pooled->points.size() == 1, "trail has 1 point before empty SetPositions");
            managed::ManagedSpanWrapper empty_span{nullptr, 0};
            set_pos_span(reinterpret_cast<intptr_t>(pooled), &empty_span);
            expect(pooled->points.empty(), "TrailRenderer.SetPositions(empty span with null begin) clears points");
            frame(pooled, t4, 42.1, {2, 0, 0});
            set_pos_native(reinterpret_cast<intptr_t>(pooled), 0, 0);
            expect(pooled->points.empty(), "TrailRenderer.SetPositionsWithNativeContainer(0, 0) clears points");

            // D6a: setting endColor on a 1-key gradient splits it into 2 keys instead of overwriting startColor.
            auto* lr = new LineRenderer();
            lr->color_gradient.color_count = 1;
            lr->color_gradient.alpha_count = 1;
            const Color red{1, 0, 0, 0.25f}, blue{0, 0, 1, 0.75f};
            set_start_col(reinterpret_cast<intptr_t>(lr), &red);
            set_end_col(reinterpret_cast<intptr_t>(lr), &blue);
            Color got_start{}, got_end{};
            get_start_col(reinterpret_cast<intptr_t>(lr), &got_start);
            get_end_col(reinterpret_cast<intptr_t>(lr), &got_end);
            auto q8 = [](float v) { return float(uint8_t(v * 255.0f + 0.5f)) * (1.0f / 255.0f); };
            expect(eq(got_start.r, 1) && eq(got_start.b, 0) && eq(got_start.a, q8(0.25f)) &&
                       eq(got_end.r, 0) && eq(got_end.b, 1) && eq(got_end.a, q8(0.75f)) &&
                       lr->color_gradient.color_count == 2 && lr->color_gradient.alpha_count == 2,
                   "setting endColor on a 1-key gradient splits into 2 keys and keeps startColor");

            // D6b: color_count/alpha_count of 0 is clamped to [1, 8] without underflow.
            lr->color_gradient.color_count = 0;
            lr->color_gradient.alpha_count = 0;
            lr->color_gradient.colors[0] = {0.2f, 0.4f, 0.6f, 1};
            lr->color_gradient.alphas[0] = 0.5f;
            get_end_col(reinterpret_cast<intptr_t>(lr), &got_end);
            expect(eq(got_end.r, q8(0.2f)) && eq(got_end.g, q8(0.4f)) && eq(got_end.b, q8(0.6f)) && eq(got_end.a, q8(0.5f)),
                   "color_end clamps 0 key count to [1, 8] without underflow");
            set_end_col(reinterpret_cast<intptr_t>(lr), &blue);
            expect(lr->color_gradient.color_count == 2 && lr->color_gradient.alpha_count == 2 &&
                       eq(lr->color_gradient.colors[0].r, 0.2f) && eq(lr->color_gradient.colors[1].b, 1),
                   "set_color_end clamps 0 key count and splits cleanly");

            // D6c: GetColorGradientCopy / SetColorGradient round-trip on LineRenderer & TrailRenderer.
            auto get_grad = icall<intptr_t (*)(intptr_t)>("UnityEngine.LineRenderer::GetColorGradientCopy_Injected(System.IntPtr)");
            auto set_grad = icall<void (*)(intptr_t, intptr_t)>("UnityEngine.LineRenderer::SetColorGradient_Injected(System.IntPtr,System.IntPtr)");
            auto trail_get_grad = icall<intptr_t (*)(intptr_t)>("UnityEngine.TrailRenderer::GetColorGradientCopy_Injected(System.IntPtr)");
            auto trail_set_grad = icall<void (*)(intptr_t, intptr_t)>("UnityEngine.TrailRenderer::SetColorGradient_Injected(System.IntPtr,System.IntPtr)");
            expect(get_grad && set_grad && trail_get_grad && trail_set_grad, "colorGradient icalls registered on Line & Trail");
            if (get_grad && set_grad && trail_get_grad && trail_set_grad) {
                intptr_t gh = get_grad(reinterpret_cast<intptr_t>(lr));
                expect(gh != 0, "GetColorGradientCopy returns valid Gradient handle");
                trail_set_grad(reinterpret_cast<intptr_t>(pooled), gh);
                expect(pooled->color_gradient.color_count == 2 && eq(pooled->color_gradient.colors[1].b, 1),
                       "TrailRenderer SetColorGradient copies keys from Gradient handle");
                intptr_t tgh = trail_get_grad(reinterpret_cast<intptr_t>(pooled));
                expect(tgh != 0, "TrailRenderer GetColorGradientCopy returns valid Gradient handle");
            }

            // D6d: NaN color quantization and non-finite width_curve values stay finite when rendering/bounding.
            const float nan_f = std::numeric_limits<float>::quiet_NaN();
            const Color nan_col{nan_f, 0.5f, nan_f, nan_f};
            set_start_col(reinterpret_cast<intptr_t>(lr), &nan_col);
            Color got_nan{};
            get_start_col(reinterpret_cast<intptr_t>(lr), &got_nan);
            expect(std::isfinite(got_nan.r) && got_nan.r == 0.0f && std::isfinite(got_nan.a) && got_nan.a == 0.0f,
                   "NaN color components quantize cleanly to 0 without UB");

            LineParameters inf_lp;
            inf_lp.width_multiplier = 0.0f;
            NativeKeyframe ik{};
            ik.time = 0.0f;
            ik.value = std::numeric_limits<float>::infinity();
            inf_lp.width_curve.set_keys({ik});
            expect(std::isfinite(inf_lp.max_half_width()) && inf_lp.max_half_width() == 0.0f,
                   "non-finite width curve key yields finite 0 max_half_width");
            LineGeometry inf_geom;
            expect(build_strip({{0, 0, 0}, {2, 0, 0}}, {0.0f, 1.0f}, {0.0f, 2.0f}, false, inf_lp, {0, 0, 1}, inf_geom) &&
                       !inf_geom.positions.empty() && std::isfinite(inf_geom.positions[0].x) &&
                       std::isfinite(inf_geom.positions[0].y),
                   "build_strip treats non-finite width_at as 0 without NaN vertices");
        }
    }

    // --- World-space culling bounds and cubic width_curve overshoot -------------------------------------------------
    {
        auto* go = new GameObject();
        auto* t = new Transform();
        t->set_local_position({10, 0, 0});
        t->local_scale = {0.01f, 0.01f, 1.0f};  // tiny transform scale must not shrink world-space strip width
        go->add_component(t);
        auto* lr = new LineRenderer();
        go->add_component(lr);
        lr->use_world_space = false;
        lr->positions = {{0, 0, 0}, {100, 0, 0}};  // world x in [10, 11]
        lr->width_multiplier = 2.0f;
        // Hermite curve with keys 1.0 at t=0 and 1.0 at t=1, large slopes overshooting past 2.0 at t=0.5.
        NativeKeyframe k0{}, k1{};
        k0.time = 0.0f; k0.value = 1.0f; k0.out_tangent = 8.0f;
        k1.time = 1.0f; k1.value = 1.0f; k1.in_tangent = -8.0f;
        lr->width_curve.set_keys({k0, k1});
        // At u=0.5: h00=0.5, h10=0.125, h01=0.5, h11=-0.125 -> 1 + 0.125*8 - (-0.125)*(-8) = 3.0 -> half-width 3.0.
        expect(lr->max_half_width() >= 2.99f, "max_half_width covers cubic Hermite overshoot between keys");
        Vector3 c{}, e{};
        expect(line_world_bounds(lr, c, e), "line_world_bounds succeeds");
        expect(eq(c.x, 10.5f) && e.y >= lr->max_half_width() * 4.0f - 1e-4f,
               "line_world_bounds pads width/miter in world units regardless of tiny transform scale");

        auto* tgo = new GameObject();
        auto* tt = new Transform();
        tt->local_scale = {0.01f, 0.01f, 1.0f};
        tgo->add_component(tt);
        auto* tr = new TrailRenderer();
        tgo->add_component(tr);
        tr->width_multiplier = 2.0f;
        NativeKeyframe tk{};
        tk.time = 0.0f; tk.value = 1.0f;
        tr->width_curve.set_keys({tk});
        tr->points = {{{0, 0, 0}, 0.0f}, {{2, 0, 0}, 0.1f}};
        tr->emitting = false;
        expect(trail_world_bounds(tr, c, e) && eq(c.x, 1.0f) && e.y >= tr->max_half_width() * 4.0f - 1e-4f,
               "trail_world_bounds pads width/miter in world units regardless of tiny transform scale");
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
