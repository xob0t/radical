// Unity's forward-lighting helpers (render/lighting.h): the point-light falloff, the spherical harmonics as ShadeSH9
// reads them, a spot light's unity_WorldToLight, and which lights a renderer gets per pixel, per vertex and in SH.
#include <cmath>
#include <cstdio>

#include "render/lighting.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

Vector3 norm(Vector3 v) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return {v.x / l, v.y / l, v.z / l};
}

}  // namespace

int main() {
    // Falloff: 1 at the light, 1 / (1 + 25 d2) on the way, faded to 0 at the range.
    expect(near(light_attenuation(0.0f), 1.0f), "attenuation 1 at the light");
    expect(near(light_attenuation(0.25f), 1.0f / (1.0f + 25.0f * 0.25f)), "attenuation 1/(1+25 d2) before the fade");
    expect(light_attenuation(1.0f) == 0.0f && light_attenuation(1.5f) == 0.0f, "attenuation 0 at and past the range");
    expect(light_attenuation(0.9f) < 1.0f / (1.0f + 25.0f * 0.9f), "faded over the last part of the range");

    // Flat ambient: the same colour from every direction.
    {
        SHPoly sh;
        const float a[3] = {0.2f, 0.4f, 0.6f};
        sh.add_ambient(a);
        bool ok = true;
        for (Vector3 n : {Vector3{1, 0, 0}, Vector3{0, -1, 0}, norm({1, 2, -3})})
            for (int ch = 0; ch < 3; ch++) ok = ok && near(sh.eval(ch, n), a[ch]);
        float out[7][4];
        sh.to_shader(out);
        ok = ok && near(out[0][3], 0.2f) && near(out[2][3], 0.6f) && near(out[6][3], 1.0f) && out[0][0] == 0.0f;
        expect(ok, "flat ambient is the constant term (unity_SHA*.w)");
    }

    // A directional SH light: peak = its colour facing it, about Lambert elsewhere, small behind.
    {
        SHPoly sh;
        const float c[3] = {1.0f, 1.0f, 1.0f};
        const Vector3 d = norm({0.3f, 0.5f, -0.8f});
        sh.add_directional(d, c);
        const float facing = sh.eval(0, d);
        const float behind = sh.eval(0, {-d.x, -d.y, -d.z});
        expect(near(facing, 1.0f, 1e-3f), "SH light peaks at its colour facing the light");
        expect(std::fabs(behind) < 0.1f, "SH light is near zero facing away");
        // A side normal: Lambert gives 0; the order-2 approximation gives 16/17 (1/4 - 5/32).
        const Vector3 side = norm({d.y, -d.x, 0.0f});
        expect(near(sh.eval(0, side), 16.0f / 17.0f * (0.25f - 5.0f / 32.0f), 1e-3f), "SH light at 90 degrees");
        // The shader layout evaluates the same.
        float o[7][4];
        sh.to_shader(o);
        const Vector3 n = norm({-0.2f, 0.9f, 0.1f});
        const float shade = o[0][0] * n.x + o[0][1] * n.y + o[0][2] * n.z + o[0][3] + o[3][0] * n.x * n.y +
                            o[3][1] * n.y * n.z + o[3][2] * n.z * n.z + o[3][3] * n.z * n.x +
                            o[6][0] * (n.x * n.x - n.y * n.y);
        expect(near(shade, sh.eval(0, n)), "ShadeSH9 on unity_SH* matches the polynomial");
    }

    // Unity's probe order (const, y, z, x, xy, yz, 3z^2-1, xz, x^2-y^2) maps to the shader's.
    {
        float probe[27] = {};
        for (int i = 0; i < 27; i++) probe[i] = 0.01f * float(i + 1);
        SHPoly sh;
        sh.add_unity_probe(probe);
        const Vector3 n = norm({0.4f, -0.3f, 0.7f});
        const float* s = probe;
        const float ref = s[0] + s[1] * n.y + s[2] * n.z + s[3] * n.x + s[4] * n.x * n.y + s[5] * n.y * n.z +
                          s[6] * (3 * n.z * n.z - 1) + s[7] * n.x * n.z + s[8] * (n.x * n.x - n.y * n.y);
        expect(near(sh.eval(0, n), ref), "ambient probe maps to the shader's polynomial");
    }

    // A spot light at the origin looking down +z: the cone's axis at the cookie's centre, its edge at 0/1.
    {
        const Matrix4 w2l = Matrix4::identity();
        const Matrix4 m = spot_world_to_light(w2l, 10.0f, 90.0f);
        auto coord = [&](Vector3 p, float out[4]) {
            for (int r = 0; r < 4; r++) out[r] = m.at(r, 0) * p.x + m.at(r, 1) * p.y + m.at(r, 2) * p.z + m.at(r, 3);
        };
        float c[4];
        coord({0, 0, 5}, c);
        expect(near(c[0] / c[3] + 0.5f, 0.5f) && near(c[1] / c[3] + 0.5f, 0.5f), "spot axis at the cookie centre");
        expect(near(c[0] * c[0] + c[1] * c[1] + c[2] * c[2], 0.25f), "spot: squared distance over range squared");
        coord({5, 0, 5}, c);  // 45 degrees: the edge of a 90-degree cone
        expect(near(std::fabs(c[0] / c[3]), 0.5f), "spot cone edge at the cookie edge");
        coord({0, 0, -5}, c);
        expect(c[2] < 0.0f, "behind the spot: lightCoord.z < 0");
    }

    // Assignment: the brightest directional light is the base pass's; Important lights are always per pixel; Auto
    // ones until pixelLightCount (the main light counts); then up to 4 point lights per vertex; the rest in SH.
    {
        LightCandidate c[] = {
            {Light::Directional, Light::Auto, 0.5f, 10},
            {Light::Directional, Light::Auto, 0.9f, 11},
            {Light::Point, Light::ForcePixel, 0.1f, 12},
            {Light::Spot, Light::ForcePixel, 0.05f, 13},
            {Light::Point, Light::Auto, 0.8f, 14},
            {Light::Point, Light::Auto, 0.7f, 15},
            {Light::Point, Light::Auto, 0.6f, 16},
        };
        LightAssignment a;
        assign_lights(c, 7, 4, a);
        expect(a.main == 11, "the brightest directional light is the main light");
        expect(a.pixel.size() == 3 && a.pixel[0] == 12 && a.pixel[1] == 13 && a.pixel[2] == 14,
               "Important first, then Auto by brightness up to pixelLightCount (main included)");
        expect(a.vertex.size() == 2 && a.vertex[0] == 15 && a.vertex[1] == 16, "the next point lights per vertex");
        expect(a.sh.size() == 1 && a.sh[0] == 10, "the other directional light in SH");

        assign_lights(c, 7, 0, a);
        expect(a.main == 11 && a.pixel.size() == 2, "pixelLightCount 0: the main and Important lights stay per pixel");
        expect(a.vertex.size() == 3 && a.sh.size() == 1, "pixelLightCount 0: Auto point lights per vertex");

        // More Important lights than the per-renderer cap: the brightest keep a pass, the next points go per vertex.
        LightCandidate many[12];
        for (uint32_t i = 0; i < 12; i++) many[i] = {Light::Point, Light::ForcePixel, float(i), i};
        assign_lights(many, 12, 4, a, 8);
        expect(a.pixel.size() == 8 && a.pixel[0] == 11 && a.pixel[7] == 4, "at most 8 add passes, the brightest");
        expect(a.vertex.size() == 4 && a.vertex[0] == 3 && a.sh.empty(), "the capped point lights go per vertex");

        LightCandidate none[] = {{Light::Point, Light::Auto, 1.0f, 3}};
        assign_lights(none, 1, 4, a);
        expect(a.main == -1 && a.pixel.size() == 1 && a.pixel[0] == 3, "no directional light: no main light");
    }

    // Spot-cone vs AABB culling (conservative, zero false negatives).
    {
        const Vector3 apex{0, 0, 0}, right{1, 0, 0}, up{0, 1, 0}, fwd{0, 0, 1};
        const float range = 10.0f;
        const float angle = 60.0f;  // half-angle 30 deg, tan(30) = 0.57735

        expect(spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {0, 0, 5}, {0.5f, 0.5f, 0.5f}),
               "spot AABB: box on axis inside cone");
        expect(!spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {0, 0, -2}, {0.5f, 0.5f, 0.5f}),
               "spot AABB: box wholly behind apex plane");
        expect(!spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {0, 0, 12}, {0.5f, 0.5f, 0.5f}),
               "spot AABB: box wholly beyond range");
        // At z = 5, cone radius is 5 * tan(30) = 2.887. Box at x = 5..6 is well outside.
        expect(!spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {5.5f, 0, 5}, {0.5f, 0.5f, 0.5f}),
               "spot AABB: box laterally outside cone");
        // Box touching cone boundary at z = 5 (x in [2.5, 3.5] overlaps 2.887).
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {3.0f, 0, 5}, {0.5f, 0.5f, 0.5f}),
               "spot AABB: box straddling cone edge");
        // Diagonal corner at z = 5: x = 2.4, y = 2.4 -> |x|,|y| < 2.887 (inside square frustum),
        // but sqrt(x^2+y^2) = 3.394 > 2.887 (outside circular cone even with half-extent 0.1 -> min r ~ 3.25).
        expect(!spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {2.4f, 2.4f, 5}, {0.1f, 0.1f, 0.1f}),
               "spot AABB: diagonal corner outside circular cone culled");
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, true, {2.4f, 2.4f, 5}, {0.1f, 0.1f, 0.1f}),
               "spot AABB: diagonal corner kept for square custom cookie");
        // Apex strictly inside AABB.
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {0, 0, 0}, {1, 1, 1}),
               "spot AABB: box enclosing apex");
        // Giant AABB enclosing entire cone.
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, range, angle, false, {0, 0, 5}, {50, 50, 50}),
               "spot AABB: giant enclosing AABB");
        // Zero range.
        expect(!spot_cone_intersects_aabb(apex, right, up, fwd, 0.0f, angle, false, {0, 0, 0}, {1, 1, 1}),
               "spot AABB: zero range never intersects");
        // Rotated 2D spotlight pointing down-right along (0.6, -0.8, 0).
        const Vector3 rfwd{0.6f, -0.8f, 0.0f}, rright{0.8f, 0.6f, 0.0f}, rup{0.0f, 0.0f, 1.0f};
        expect(spot_cone_intersects_aabb({0, 10, 0}, rright, rup, rfwd, 12.0f, 30.0f, false, {3.0f, 6.0f, 0.0f},
                                         {0.5f, 0.5f, 0.5f}),
               "spot AABB: rotated 2D spotlight hits target on beam");
        expect(!spot_cone_intersects_aabb({0, 10, 0}, rright, rup, rfwd, 12.0f, 30.0f, false, {-3.0f, 6.0f, 0.0f},
                                          {0.5f, 0.5f, 0.5f}),
               "spot AABB: rotated 2D spotlight culls sprite on opposite side");
        // Wide spot angle (130 deg): tan(65) = 2.1445, at z = 5 illuminated radius is > 10.
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, 10.0f, 130.0f, false, {9.0f, 0.0f, 5.0f},
                                         {0.2f, 0.2f, 0.2f}),
               "spot AABB: wide spot cone keeps point inside wide illuminated disc");
    }

    // Screen-space light scissor projection: orthographic camera.
    {
        const int W = 960, H = 544;
        const gfx::Viewport vp{0, 0, W, H};
        // Ortho camera at origin looking down -Z: visible X in [-10, 10], Y in [-5, 5], Z in [-20, 0].
        const Matrix4 view = Matrix4::identity();
        const Matrix4 proj_gl = Matrix4::ortho(-10.0f, 10.0f, -5.0f, 5.0f, 0.0f, 20.0f);
        const Matrix4 proj_gpu = gpu_projection(proj_gl, false);
        const Matrix4 vp_mat = proj_gpu * view;

        // Small point light at (0, 0, -5), range 2 -> X in [-2, 2] (width 20% of 960 = 192px), Y in [-2, 2] (40% of 544 = 218px).
        const LightScissorResult c = project_point_light_scissor({0, 0, -5}, 2.0f, view, proj_gpu, vp, W, H);
        expect(c.kind == LightScissorKind::Clipped && c.rect.x > 370 && c.rect.x < 390 &&
                   c.rect.width >= 192 && c.rect.width <= 202 && c.rect.height >= 216 && c.rect.height <= 228,
               "ortho point scissor: centered light projects symmetrically with conservative pad");

        // Offset light in upper-right world (+5, +2.5, -5), range 1 -> right half, top half (small y in window coords).
        const LightScissorResult ur = project_point_light_scissor({5.0f, 2.5f, -5.0f}, 1.0f, view, proj_gpu, vp, W, H);
        expect(ur.kind == LightScissorKind::Clipped && ur.rect.x >= W / 2 && ur.rect.y + ur.rect.height <= H / 2,
               "ortho point scissor: upper-right world maps to upper-right device coords");

        // Offscreen point light at (+15, 0, -5), range 2 -> Empty.
        const LightScissorResult off = project_point_light_scissor({15.0f, 0.0f, -5.0f}, 2.0f, view, proj_gpu, vp, W, H);
        expect(off.kind == LightScissorKind::Empty, "ortho point scissor: offscreen light is Empty");

        // Huge point light covering entire viewport -> Full.
        const LightScissorResult huge = project_point_light_scissor({0.0f, 0.0f, -5.0f}, 25.0f, view, proj_gpu, vp, W, H);
        expect(huge.kind == LightScissorKind::Full, "ortho point scissor: screen-covering light is Full");

        // Sub-viewport clamping: light overlapping right edge of a [100, 50, 400, 300] viewport.
        const gfx::Viewport sub_vp{100, 50, 400, 300};
        const LightScissorResult sub = project_point_light_scissor({9.0f, 0.0f, -5.0f}, 2.0f, view, proj_gpu, sub_vp, W, H);
        expect(sub.kind == LightScissorKind::Clipped && sub.rect.x >= sub_vp.x &&
                   sub.rect.x + sub.rect.width <= sub_vp.x + sub_vp.width && sub.rect.y >= sub_vp.y &&
                   sub.rect.y + sub.rect.height <= sub_vp.y + sub_vp.height,
               "ortho point scissor: clamped to active sub-viewport");

        // Render-to-texture Y-flip: upper-right world (+5, +2.5) flips to bottom half (y >= H/2) when into_texture=true.
        const Matrix4 proj_tex = gpu_projection(proj_gl, true);
        const LightScissorResult ur_tex =
            project_point_light_scissor({5.0f, 2.5f, -5.0f}, 1.0f, view, proj_tex, vp, W, H);
        expect(ur_tex.kind == LightScissorKind::Clipped && ur_tex.rect.x >= W / 2 && ur_tex.rect.y >= H / 2,
               "ortho point scissor: into_texture Y-flip maps upper world to bottom device Y");

        // Ortho spot light pointing straight down from (0, 4, -5), range 4, angle 30 deg.
        const LightScissorResult sp =
            project_spot_light_scissor({0, 4, -5}, {1, 0, 0}, {0, 0, 1}, {0, -1, 0}, 4.0f, 30.0f, vp_mat, vp, W, H);
        const LightScissorResult pt_same = project_point_light_scissor({0, 4, -5}, 4.0f, view, proj_gpu, vp, W, H);
        expect(sp.kind == LightScissorKind::Clipped && sp.rect.width < pt_same.rect.width / 2,
               "ortho spot scissor: narrow spotlight is much tighter than range sphere");
    }

    // Screen-space light scissor projection: perspective camera (including behind & crossing near plane).
    {
        const int W = 960, H = 544;
        const gfx::Viewport vp{0, 0, W, H};
        const Matrix4 view = Matrix4::identity();
        const Matrix4 proj_gl = Matrix4::perspective(60.0f, float(W) / float(H), 0.5f, 100.0f);
        const Matrix4 proj_gpu = gpu_projection(proj_gl, false);
        const Matrix4 vp_mat = proj_gpu * view;

        // Centered small point light in front of camera at z = -10, range 1.5 -> Clipped.
        const LightScissorResult p = project_point_light_scissor({0, 0, -10}, 1.5f, view, proj_gpu, vp, W, H);
        expect(p.kind == LightScissorKind::Clipped && p.rect.width > 50 && p.rect.width < W / 2,
               "persp point scissor: small light in front is Clipped");

        // Point light wholly behind camera at z = +5, range 2 -> Empty.
        const LightScissorResult beh = project_point_light_scissor({0, 0, 5}, 2.0f, view, proj_gpu, vp, W, H);
        expect(beh.kind == LightScissorKind::Empty, "persp point scissor: light wholly behind camera is Empty");

        // Point light wholly past far plane at z = -120, range 5 -> Empty.
        const LightScissorResult far_l = project_point_light_scissor({0, 0, -120}, 5.0f, view, proj_gpu, vp, W, H);
        expect(far_l.kind == LightScissorKind::Empty, "persp point scissor: light past far plane is Empty");

        // Point light enclosing camera eye -> Full.
        const LightScissorResult enc = project_point_light_scissor({0, 0, 0}, 5.0f, view, proj_gpu, vp, W, H);
        expect(enc.kind == LightScissorKind::Full, "persp point scissor: light enclosing camera eye falls back to Full");

        // Point light crossing near plane off to the left: (-3, 0, -1), range 2 -> Clipped on left half of screen.
        const LightScissorResult cross = project_point_light_scissor({-3.0f, 0.0f, -1.0f}, 2.0f, view, proj_gpu, vp, W, H);
        expect(cross.kind == LightScissorKind::Clipped && cross.rect.x == 0 &&
                   cross.rect.x + cross.rect.width < W / 2,
               "persp point scissor: light crossing near plane on left stays safely clipped to left side");

        // Spot light crossing near plane pointing forward from behind camera (0, 0, +1) -> (0, 0, -1), range 10, angle 40.
        const LightScissorResult sp_cross =
            project_spot_light_scissor({0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {0, 0, -1}, 10.0f, 40.0f, vp_mat, vp, W, H);
        expect(sp_cross.kind != LightScissorKind::Empty,
               "persp spot scissor: spotlight behind camera shining forward into frustum is never culled");

        // Spot light wholly behind camera pointing away (+Z) -> Empty.
        const LightScissorResult sp_beh =
            project_spot_light_scissor({0, 0, 2}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, 10.0f, 40.0f, vp_mat, vp, W, H);
        expect(sp_beh.kind == LightScissorKind::Empty,
               "persp spot scissor: spotlight behind camera pointing away is Empty");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
    return g_failures ? 1 : 0;
}
