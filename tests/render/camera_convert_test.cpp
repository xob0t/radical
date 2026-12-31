// Camera point conversions (render/renderer.h: camera_world_to_viewport, camera_viewport_to_screen, camera_aspect,
// camera_pixel_rect), linked against the whole runtime with no device: the screen is player::state's 1920x1080.
// - an orthographic and a perspective camera map world points to viewport and screen pixels, z the distance in front;
// - a half-width viewport rect places the result in its half, with the implicit aspect of that rect;
// - an aspect a script set wins until ResetAspect;
// - a camera with a target texture covers the whole texture whatever its rect;
// - screen to world and back is the identity;
// - a camera's transform scale (its own or a parent canvas's) changes nothing: not the view, not the far plane.
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>

#include "core/object.h"
#include "core/profile.h"
#include "render/camera.h"
#include "test_env.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) < eps; }
bool near3(const Vector3& a, const Vector3& b, float eps = 1e-3f) {
    return near(a.x, b.x, eps) && near(a.y, b.y, eps) && near(a.z, b.z, eps);
}

Camera* new_camera(const Vector3& pos) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->local_position = pos;
    auto* c = new Camera();
    go->add_component(c);
    return c;
}

Vector3 to_screen(const Camera* c, const Vector3& p) {
    return render::camera_viewport_to_screen(c, render::camera_world_to_viewport(c, p));
}

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::set_env("RADICAL_WINDOW", "hidden");  // nothing here should make a device; if something did, no window shows
    player::state.screen_width = 1920;
    player::state.screen_height = 1080;

    // A perspective camera scaled 0.5x under a parent scaled 0.25x (a canvas's scale), with a far plane at 50: a point
    // 40 in front is inside the frustum and lands where it would for an unscaled camera. A view that kept the combined
    // 0.125 scale would put it 320 away, past the far plane.
    {
        Camera* plain = new_camera({1, 2, -30});
        plain->field_of_view = 30;
        plain->far_clip = 50;
        auto* canvas = new GameObject();
        auto* ct = new Transform();
        canvas->add_component(ct);
        ct->local_scale = {0.25f, 0.25f, 0.25f};
        Camera* scaled = new_camera({0, 0, 0});
        scaled->field_of_view = 30;
        scaled->far_clip = 50;
        Transform* st = scaled->game_object->transform();
        st->set_parent(ct, false);
        st->local_position = {4, 8, -120};  // the same world position as `plain`
        st->local_scale = {0.5f, 0.5f, 0.5f};
        const Vector3 p{3, 4, 10};
        expect(near3(st->position(), {1, 2, -30}), "scaled camera: the same world position");
        expect(near3(to_screen(scaled, p), to_screen(plain, p)), "scaled camera: a point lands where it does for an unscaled one");
        auto ndc_z = [&](const Camera* c) {
            const render::Matrix4 vp = render::camera_projection(c) * render::camera_world_to_camera(c);
            const float z = vp.at(2, 0) * p.x + vp.at(2, 1) * p.y + vp.at(2, 2) * p.z + vp.at(2, 3);
            const float w = vp.at(3, 0) * p.x + vp.at(3, 1) * p.y + vp.at(3, 2) * p.z + vp.at(3, 3);
            return z / w;
        };
        expect(near(ndc_z(scaled), ndc_z(plain)) && ndc_z(scaled) > -1.0f && ndc_z(scaled) < 1.0f,
               "scaled camera: a point 40 in front has the unscaled depth, inside a far plane at 50");
    }

    Camera* ortho = new_camera({0, 0, -10});
    ortho->orthographic = true;
    ortho->orthographic_size = 5;
    expect(near3(to_screen(ortho, {0, 0, 0}), {960, 540, 10}), "ortho: the camera's axis is the screen centre, z 10");
    expect(near3(to_screen(ortho, {5 * 16.0f / 9.0f, 5, 0}), {1920, 1080, 10}), "ortho: the view's corner is the screen's");
    expect(near(render::camera_world_to_viewport(ortho, {0, 0, -12}).z, -2), "ortho: behind the camera z is negative");

    ortho->rect = {0.5f, 0, 0.5f, 1};
    expect(near(render::camera_aspect(ortho), 960.0f / 1080.0f), "half-width rect: the implicit aspect is the rect's");
    expect(near3(to_screen(ortho, {0, 0, 0}), {1440, 540, 10}), "half-width rect: the centre is the right half's");
    ortho->aspect = 2;
    expect(near(render::camera_world_to_viewport(ortho, {10, 0, 0}).x, 1), "a script's aspect 2: half-width 10 units");
    ortho->aspect = 0;  // ResetAspect
    expect(near(render::camera_aspect(ortho), 960.0f / 1080.0f), "ResetAspect: back to the rect's aspect");

    auto* rt = new render::RenderTexture();
    rt->width = 256;
    rt->height = 128;
    ortho->target_texture = rt;
    Rect pr = render::camera_pixel_rect(ortho);
    expect(near(pr.x, 0) && near(pr.y, 0) && near(pr.width, 256) && near(pr.height, 128),
           "a target texture: the pixel rect is the whole texture, rect ignored");
    expect(near3(to_screen(ortho, {0, 0, 0}), {128, 64, 10}), "a target texture: the centre is the texture's");
    ortho->target_texture = nullptr;
    ortho->rect = {0, 0, 1, 1};

    // A script can move the camera, or one of its ancestors, between projections in a single frame.
    {
        Camera* child = new_camera({2, 0, -5});
        Transform* t = child->game_object->transform();
        Transform* parent = ortho->game_object->transform();
        t->set_parent(parent, false);
        auto exact_view = [&]() {
            const auto expected = render::Matrix4::trs(t->position(), t->rotation(), {1, 1, 1}).inverse();
            const auto actual = render::camera_world_to_local(child);
            return std::memcmp(expected.m, actual.m, sizeof expected.m) == 0;
        };
        expect(exact_view() && exact_view(), "an unchanged pose gives the exact inverse");
        parent->local_position.x += 1;
        expect(exact_view(), "a parent translation updates the view immediately");
        t->local_rotation = {0, 0, 0.6f, 0.8f};
        expect(exact_view(), "a rotation in place updates the view immediately");
        render::camera_world_to_local(ortho);
        expect(exact_view(), "switching cameras preserves the correct inverse");
        parent->local_position.x -= 1;
    }

    Camera* persp = new_camera({0, 0, -10});
    persp->orthographic = false;
    persp->field_of_view = 60;
    expect(near3(to_screen(persp, {0, 0, 0}), {960, 540, 10}), "perspective: the axis is the centre, z the distance");
    const float top = 10 * std::tan(30.0f * 3.14159265f / 180.0f);
    expect(near(render::camera_world_to_viewport(persp, {0, top, 0}).y, 1), "perspective: the frustum's top edge is y 1");
    const Vector3 p{1.5f, -2.0f, 3.0f};
    const Vector3 s = to_screen(persp, p);
    expect(near3(render::camera_screen_to_world(persp, s), p, 1e-2f), "perspective: screen to world inverts world to screen");
    expect(near3(render::camera_screen_to_world(ortho, to_screen(ortho, p)), p, 1e-2f),
           "ortho: screen to world inverts world to screen");

    // WorldToViewportPoint cache invalidation: every input that affects projection or view invalidates
    // Camera::geo_cache immediately and matches an uncached reference computation.
    {
        auto ref_w2v = [](const Camera* c, const Vector3& wp) -> Vector3 {
            Transform* tr = c->game_object->transform();
            const render::Matrix4 w2l = render::Matrix4::trs(tr->position(), tr->rotation(), {1, 1, 1}).inverse();
            const render::Matrix4 w2c = render::Matrix4::scale(1, 1, -1) * w2l;
            const Vector3 local = w2c.point(wp);
            const float depth = -local.z;
            int tw = player::state.screen_width, th = player::state.screen_height;
            bool to_tex = false;
            if (c->target_texture && !c->target_texture->is_destroyed()) {
                if (auto* r = fast_object_cast<render::RenderTexture>(c->target_texture)) {
                    tw = r->width;
                    th = r->height;
                    to_tex = true;
                }
            }
            const Rect r = to_tex ? Rect{0, 0, 1, 1} : c->rect;
            const float x0 = std::clamp(r.x, 0.0f, 1.0f), y0 = std::clamp(r.y, 0.0f, 1.0f);
            const float x1 = std::clamp(r.x + r.width, 0.0f, 1.0f), y1 = std::clamp(r.y + r.height, 0.0f, 1.0f);
            const float pw = float(std::max(0, int(std::lround(x1 * tw)) - int(std::lround(x0 * tw))));
            const float ph = float(std::max(0, int(std::lround(y1 * th)) - int(std::lround(y0 * th))));
            const float asp = c->aspect > 0 ? c->aspect : (ph > 0 ? pw / ph : 1.0f);
            render::Matrix4 proj;
            if (c->orthographic) {
                proj = render::Matrix4::ortho(-c->orthographic_size * asp, c->orthographic_size * asp,
                                              -c->orthographic_size, c->orthographic_size, c->near_clip, c->far_clip);
            } else {
                const float fov = c->field_of_view > 0.0f ? c->field_of_view : 60.0f;
                proj = render::Matrix4::perspective(fov, asp, c->near_clip, c->far_clip);
                if (c->use_physical_properties && (c->lens_shift.x != 0 || c->lens_shift.y != 0)) {
                    proj.at(0, 2) += 2 * c->lens_shift.x;
                    proj.at(1, 2) += 2 * c->lens_shift.y;
                }
            }
            const float x = proj.at(0, 0) * local.x + proj.at(0, 1) * local.y + proj.at(0, 2) * local.z + proj.at(0, 3);
            const float y = proj.at(1, 0) * local.x + proj.at(1, 1) * local.y + proj.at(1, 2) * local.z + proj.at(1, 3);
            const float w = proj.at(3, 0) * local.x + proj.at(3, 1) * local.y + proj.at(3, 2) * local.z + proj.at(3, 3);
            return w == 0 ? Vector3{0.5f, 0.5f, depth} : Vector3{(x / w + 1) * 0.5f, (y / w + 1) * 0.5f, depth};
        };

        Camera* cam = new_camera({0, 0, -10});
        cam->orthographic = true;
        cam->orthographic_size = 5;
        const Vector3 wp{2.0f, 1.5f, 0.0f};
        auto check_match = [&](const char* label) {
            const Vector3 got = render::camera_world_to_viewport(cam, wp);
            const Vector3 want = ref_w2v(cam, wp);
            expect(near3(got, want, 1e-4f), label);
        };

        check_match("cache: initial ortho warm-up");
        check_match("cache: repeated ortho hit");

        cam->game_object->transform()->set_local_position({3.0f, -1.0f, -12.0f});
        check_match("cache: invalidates on camera transform move");

        cam->game_object->transform()->local_rotation = {0, 0, 0.3826834f, 0.9238795f};  // 45 deg Z
        check_match("cache: invalidates on camera transform rotation");
        cam->game_object->transform()->local_rotation = {0, 0, 0, 1};

        cam->orthographic_size = 10.0f;
        check_match("cache: invalidates on orthographicSize change");

        cam->aspect = 1.25f;
        check_match("cache: invalidates on explicit aspect change");

        cam->aspect = 0.0f;
        check_match("cache: invalidates on ResetAspect (aspect=0)");

        cam->rect = {0.25f, 0.1f, 0.5f, 0.8f};
        check_match("cache: invalidates on camera rect/pixelRect change");

        player::state.screen_width = 960;
        player::state.screen_height = 544;
        check_match("cache: invalidates on screen resize");

        cam->orthographic = false;
        cam->field_of_view = 45.0f;
        check_match("cache: invalidates on switching to perspective + FOV");

        cam->field_of_view = 75.0f;
        check_match("cache: invalidates on FOV change");

        cam->use_physical_properties = true;
        cam->lens_shift = {0.15f, -0.1f};
        check_match("cache: invalidates on physical lensShift change");

        auto* rtt = new render::RenderTexture();
        rtt->width = 512;
        rtt->height = 256;
        cam->target_texture = rtt;
        check_match("cache: invalidates on attaching targetTexture");

        rtt->width = 256;
        rtt->height = 256;
        check_match("cache: invalidates on resizing targetTexture");

        cam->target_texture = nullptr;
        check_match("cache: invalidates on detaching targetTexture");

        // Regression: large-coordinate camera-space precision (separate world_to_camera + projection).
        auto* hi_go = new GameObject();
        auto* hi_t = new Transform();
        hi_t->local_position = {10000.001953125f, 0.0f, 0.0f};
        hi_go->add_component(hi_t, false);
        auto* hi_cam = new Camera();
        hi_cam->orthographic = true;
        hi_cam->orthographic_size = 0.1f;
        hi_cam->aspect = 1.0f;
        hi_cam->near_clip = 0.1f;
        hi_cam->far_clip = 100.0f;
        hi_go->add_component(hi_cam, false);
        const Vector3 hi_vp = render::camera_world_to_viewport(hi_cam, {10000.0f, 0.0f, 5.0f});
        expect(std::fabs(hi_vp.x - 0.490234375f) < 1e-6f,
               "large-coordinate WorldToViewportPoint preserves camera-space subtraction precision");

        // Regression: concurrent worker readers on a cold immutable Camera must not data-race.
        profile::set_main_thread();
        auto* conc_go = new GameObject();
        auto* conc_t = new Transform();
        conc_t->local_position = {12.0f, -4.0f, -10.0f};
        conc_go->add_component(conc_t, false);
        auto* conc_cam = new Camera();
        conc_cam->orthographic = true;
        conc_cam->orthographic_size = 6.0f;
        conc_go->add_component(conc_cam, false);
        std::atomic<bool> conc_ok{true};
        std::thread w1([&] {
            for (int i = 0; i < 200; ++i) {
                const Vector3 v = render::camera_world_to_viewport(conc_cam, {12.0f, -4.0f, 0.0f});
                if (std::fabs(v.x - 0.5f) > 1e-4f || std::fabs(v.y - 0.5f) > 1e-4f) conc_ok.store(false);
            }
        });
        std::thread w2([&] {
            for (int i = 0; i < 200; ++i) {
                const Vector3 v = render::camera_world_to_viewport(conc_cam, {12.0f, -4.0f, 0.0f});
                if (std::fabs(v.x - 0.5f) > 1e-4f || std::fabs(v.y - 0.5f) > 1e-4f) conc_ok.store(false);
            }
        });
        w1.join();
        w2.join();
        expect(conc_ok.load(), "concurrent worker queries on a cold Camera stay race-free and accurate");

        player::state.screen_width = 1920;
        player::state.screen_height = 1080;
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
