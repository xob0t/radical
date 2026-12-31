// Unity's forward-lighting helpers (render/lighting.h): the point-light falloff, the spherical harmonics as ShadeSH9
// reads them, a spot light's unity_WorldToLight, and which lights a renderer gets per pixel, per vertex and in SH.
#include "draw_bench.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/env_switch.h"
#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/lighting.h"
#include "render/lightmap.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/program_source.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_runner.h"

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

RADICAL_TEST_MAIN() {
#ifndef __vita__
    {
        Shader shader;
        shader.data = std::make_shared<ShaderData>();
        shader.data->ok = true;
        shader.data->name = "Standard";
        auto& sub = shader.data->subshaders.emplace_back();
        auto& base = sub.passes.emplace_back();
        base.vs.variants.emplace_back();
        base.ps.variants.emplace_back();
        Material mat;
        mat.shader = &shader;
        mat.render_queue = 3001;
        mat.keywords = {"_ALPHAPREMULTIPLY_ON"};
        expect(!render::detail::material_has_dithered_shadow_caster(&mat), "transparent material needs a caster pass");
        sub.passes.emplace_back().tags["LightMode"] = "ShadowCaster";
        expect(render::detail::material_has_dithered_shadow_caster(&mat) &&
                   !render::detail::material_has_opaque_shadow_caster(&mat),
               "transparent Standard casts a dithered shadow without joining opaque camera depth");
        mat.keywords = {"_ALPHABLEND_ON"};
        expect(render::detail::material_has_dithered_shadow_caster(&mat), "Standard Fade casts a dithered shadow");
        shader.data->name = "Custom";
        expect(!render::detail::material_has_dithered_shadow_caster(&mat), "custom transparency is unchanged");
        shader.data->name = "Standard";
        mat.keywords.clear();
        expect(!render::detail::material_has_dithered_shadow_caster(&mat), "queue alone does not opt into dithering");
    }
#endif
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
        expect(near(c[0] / c[3] + 0.5f, 1.0f), "spot positive X maps to the right cookie edge");
        coord({0, -5, 5}, c);
        expect(near(c[1] / c[3] + 0.5f, 0.0f), "spot negative Y maps to the bottom cookie edge");
        coord({0, 0, -5}, c);
        expect(c[2] < 0.0f, "behind the spot: lightCoord.z < 0");
    }

    // The full projection uses XYZ for squared distance and XY/W for the
    // cookie. A lateral offset must count equally for narrow and wide cones.
    {
        const Matrix4 light = Matrix4::trs({1, 3, 7}, {0, 0, 0, 1}, {1, 1, 1});
        for (float angle : {24.0f, 90.0f, 140.0f}) {
            Matrix4 shader{};
            const Matrix4 packed = spot_world_to_light(light.inverse(), 10.0f, angle, &shader);
            const Vector3 world = light.point({3, -4, 6});
            const Vector3 p = shader.point(world);
            const Vector3 q = packed.point(world);
            const float w = shader.at(3, 2) * world.z + shader.at(3, 3);
            expect(near(p.x * p.x + p.y * p.y + p.z * p.z, 0.61f),
                   "spot shader: off-axis squared distance does not depend on cone angle");
            expect(p.x / w > 0.0f && p.y / w < 0.0f,
                   "spot shader: cookie orientation follows light-local axes");
            expect(near(p.x / w, q.x / q.z) && near(p.y / w, q.y / q.z),
                   "spot shader: cookie matches the packed projection");
        }
#ifndef __vita__
        // Inside the sphere (9.6^2 + 2^2 < 100) and just inside the cone
        // (9.6*tan(12 degrees) > 2). The packed hull alone clips this point.
        expect(spot_cone_intersects_aabb({0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1},
                                         10.0f, 24.0f, true, {2, 0, 9.6f}, {0.001f, 0.001f, 0.001f}),
               "spot shader: retain narrow-cone receivers near the range limit");
#endif
    }

    // Directional cookie unity_WorldToLight: orthographic UV projection centered at (0.5, 0.5).
    {
        auto mul4 = [](const Matrix4& m, Vector3 p, float out[4]) {
            for (int r = 0; r < 4; ++r)
                out[r] = m.at(r, 0) * p.x + m.at(r, 1) * p.y + m.at(r, 2) * p.z + m.at(r, 3);
        };
        const Matrix4 m = directional_world_to_light(Matrix4::identity(), 20.0f);
        float c[4];
        mul4(m, {0, 0, 0}, c);
        expect(near(c[0], 0.5f) && near(c[1], 0.5f) && near(c[3], 1.0f),
               "directional cookie: light position maps to UV (0.5, 0.5) with w=1");
        mul4(m, {10.0f, 0, 0}, c);
        expect(near(c[0], 1.0f) && near(c[1], 0.5f),
               "directional cookie: +cookie_size/2 along right maps to U=1.0");
        mul4(m, {-10.0f, 0, 0}, c);
        expect(near(c[0], 0.0f) && near(c[1], 0.5f),
               "directional cookie: -cookie_size/2 along right maps to U=0.0");
        mul4(m, {0, 10.0f, 0}, c);
        expect(near(c[0], 0.5f) && near(c[1], 1.0f),
               "directional cookie: +cookie_size/2 along up maps to V=1.0");
        mul4(m, {0, -10.0f, 0}, c);
        expect(near(c[0], 0.5f) && near(c[1], 0.0f),
               "directional cookie: -cookie_size/2 along up maps to V=0.0");
        mul4(m, {3.0f, -4.0f, 0.0f}, c);
        const float u0 = c[0], v0 = c[1];
        mul4(m, {3.0f, -4.0f, 125.0f}, c);
        expect(near(c[0], u0) && near(c[1], v0),
               "directional cookie: offset along light forward leaves UV invariant");

        // Rotated & translated light transform (90 deg yaw: right=(0,0,-1), up=(0,1,0), fwd=(1,0,0)).
        const float s45 = std::sqrt(0.5f);
        const Quaternion rot_y90{0.0f, s45, 0.0f, s45};
        const Vector3 pos{5.0f, -3.0f, 8.0f};
        const Vector3 right = rotate(rot_y90, {1, 0, 0});
        const Vector3 up = rotate(rot_y90, {0, 1, 0});
        const Vector3 fwd = rotate(rot_y90, {0, 0, 1});
        const float size = 8.0f;
        const Matrix4 rot_m = directional_world_to_light(Matrix4::trs(pos, rot_y90, {1, 1, 1}).inverse(), size);
        mul4(rot_m, pos, c);
        expect(near(c[0], 0.5f) && near(c[1], 0.5f),
               "directional cookie (rotated): light origin maps to (0.5, 0.5)");
        mul4(rot_m, {pos.x + right.x * 4.0f, pos.y + right.y * 4.0f, pos.z + right.z * 4.0f}, c);
        expect(near(c[0], 1.0f) && near(c[1], 0.5f),
               "directional cookie (rotated): +size/2 along rotated right maps to (1.0, 0.5)");
        mul4(rot_m, {pos.x - up.x * 4.0f, pos.y - up.y * 4.0f, pos.z - up.z * 4.0f}, c);
        expect(near(c[0], 0.5f) && near(c[1], 0.0f),
               "directional cookie (rotated): -size/2 along rotated up maps to (0.5, 0.0)");
        mul4(rot_m, {pos.x + fwd.x * 40.0f, pos.y + fwd.y * 40.0f, pos.z + fwd.z * 40.0f}, c);
        expect(near(c[0], 0.5f) && near(c[1], 0.5f),
               "directional cookie (rotated): offset along rotated forward leaves UV invariant");

        // Non-square cookie_size_2d (Unity 6 m_CookieSize2D): independent X and Y scale.
        const Matrix4 rect_m = directional_world_to_light(Matrix4::identity(), 20.0f, 8.0f);
        mul4(rect_m, {10.0f, 0.0f, 0.0f}, c);
        expect(near(c[0], 1.0f) && near(c[1], 0.5f),
               "directional cookie (non-square): +size_x/2 maps to U=1.0, V=0.5");
        mul4(rect_m, {0.0f, 4.0f, 0.0f}, c);
        expect(near(c[0], 0.5f) && near(c[1], 1.0f),
               "directional cookie (non-square): +size_y/2 maps to U=0.5, V=1.0");
        mul4(rect_m, {-10.0f, -4.0f, 50.0f}, c);
        expect(near(c[0], 0.0f) && near(c[1], 0.0f),
               "directional cookie (non-square): (-size_x/2, -size_y/2) maps to (0.0, 0.0) invariant along Z");

        // Non-positive and non-finite cookie_size guards fall back to Unity's default 10.0.
        for (float bad : {0.0f, -5.0f, std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity()}) {
            const Matrix4 gm = directional_world_to_light(Matrix4::identity(), bad);
            bool all_finite = true;
            for (int i = 0; i < 16; ++i) all_finite = all_finite && std::isfinite(gm.m[i]);
            mul4(gm, {5.0f, -5.0f, 10.0f}, c);
            expect(all_finite && near(c[0], 1.0f) && near(c[1], 0.0f),
                   "directional cookie: non-positive/non-finite cookie_size falls back safely to default 10.0");
        }
        expect(std::strcmp(add_kind_keyword(AddKind::DirectionalCookie), "DIRECTIONAL_COOKIE") == 0,
               "add_kind_keyword(AddKind::DirectionalCookie) returns DIRECTIONAL_COOKIE");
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

        // The stack and overflow paths must both keep creation order on equal importance.
        LightCandidate tied[17];
        for (uint32_t i = 0; i < 17; ++i) tied[i] = {Light::Point, Light::Auto, 1.0f, i};
        for (int n : {16, 17, 16}) {
            assign_lights(tied, n, 4, a, 8);
            expect(a.pixel.front() == 0 && a.vertex.front() == 4 && a.sh.front() == 8 &&
                       a.sh.back() == uint32_t(n - 1), "stable order across the local light sort capacity");
        }

        LightCandidate none[] = {{Light::Point, Light::Auto, 1.0f, 3}};
        assign_lights(none, 1, 4, a);
        expect(a.main == -1 && a.pixel.size() == 1 && a.pixel[0] == 3, "no directional light: no main light");

        // Directional light with cookie is excluded from ForwardBase main and routed to ForwardAdd.
        LightCandidate only_cookie[] = {
            {Light::Directional, Light::Auto, 2.0f, 20, true},
        };
        assign_lights(only_cookie, 1, 4, a);
        expect(a.main == -1 && a.pixel.size() == 1 && a.pixel[0] == 20 && a.sh.empty(),
               "assign_lights: directional with cookie excluded from ForwardBase and routed to ForwardAdd");

        // Mixed: brighter directional with cookie + dimmer directional without cookie -> non-cookie is main.
        LightCandidate mixed_dir[] = {
            {Light::Directional, Light::Auto, 0.4f, 30, false},
            {Light::Directional, Light::Auto, 2.0f, 31, true},
        };
        assign_lights(mixed_dir, 2, 4, a);
        expect(a.main == 30 && a.pixel.size() == 1 && a.pixel[0] == 31,
               "assign_lights: non-cookie directional becomes main even when cookie directional is brighter");

        // pixelLightCount == 0: ForcePixel cookie directional stays in ForwardAdd; Auto falls back to SH.
        LightCandidate cookie_plc0[] = {
            {Light::Directional, Light::ForcePixel, 1.0f, 40, true},
            {Light::Directional, Light::Auto, 1.0f, 41, true},
        };
        assign_lights(cookie_plc0, 2, 0, a);
        expect(a.main == -1 && a.pixel.size() == 1 && a.pixel[0] == 40 && a.sh.size() == 1 && a.sh[0] == 41,
               "assign_lights: pixelLightCount 0 keeps ForcePixel cookie directional in ForwardAdd, Auto in SH");

        // ForceVertex cookie directional is excluded from both ForwardBase and ForwardAdd (falls back to SH).
        LightCandidate cookie_fv[] = {
            {Light::Directional, Light::ForceVertex, 2.0f, 50, true},
        };
        assign_lights(cookie_fv, 1, 4, a);
        expect(a.main == -1 && a.pixel.empty() && a.vertex.empty() && a.sh.size() == 1 && a.sh[0] == 50,
               "assign_lights: ForceVertex cookie directional falls back to SH (not ForwardBase or ForwardAdd)");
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

    // Analytic soft spot cookie attenuation (matches g_tex.spot: smoothstep(1.0, 0.5, r)).
    {
        const Vector3 apex{0, 0, 0}, right{1, 0, 0}, up{0, 1, 0}, fwd{0, 0, 1};
        const float angle = 90.0f;  // half-angle 45 deg, tan = 1.0 -> cone radius at z=4 is 4.0
        expect(near(spot_cookie_at(apex, right, up, fwd, angle, {0, 0, 4}), 1.0f),
               "spot cookie: 1.0 on cone axis");
        expect(near(spot_cookie_at(apex, right, up, fwd, angle, {1.5f, 0, 4}), 1.0f),
               "spot cookie: 1.0 inside inner half of cone (r <= 0.5)");
        const float mid = spot_cookie_at(apex, right, up, fwd, angle, {3.0f, 0, 4});  // r = 0.75 -> a = 0.5 -> 0.5
        expect(near(mid, 0.5f), "spot cookie: 0.5 at r = 0.75 (smoothstep midpoint)");
        expect(spot_cookie_at(apex, right, up, fwd, angle, {4.0f, 0, 4}) == 0.0f,
               "spot cookie: 0.0 at cone edge (r = 1.0)");
        expect(spot_cookie_at(apex, right, up, fwd, angle, {0, 0, -2}) == 0.0f,
               "spot cookie: 0.0 behind spot apex");
        const float nan_v = std::numeric_limits<float>::quiet_NaN();
        expect(spot_cookie_at(apex, right, up, fwd, nan_v, {0, 0, 4}) == 0.0f,
               "spot cookie: NaN angle returns 0");
    }

    // Hardening edge cases (#619): negative custom Renderer.localBounds extents & NaN spot angle.
    {
        const Vector3 apex{0, 0, 0}, right{1, 0, 0}, up{0, 1, 0}, fwd{0, 0, 1};
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, 10.0f, 60.0f, false, {0, 0, 4}, {-1, -1, -1}),
               "spot cull: negative extents inside cone stay intersecting");
        expect(!spot_cone_intersects_aabb(apex, right, up, fwd, 10.0f, 30.0f, false, {8, 0, 4}, {-0.5f, -0.5f, -0.5f}),
               "spot cull: negative extents outside cone still cull cleanly");
        const float nan_v = std::numeric_limits<float>::quiet_NaN();
        expect(spot_cone_intersects_aabb(apex, right, up, fwd, 10.0f, nan_v, false, {50, 0, 50}, {1, 1, 1}),
               "spot cull: NaN spot angle conservatively returns true");
        const gfx::Viewport vp{0, 0, 960, 544};
        const Matrix4 proj_gpu = gpu_projection(Matrix4::ortho(-10, 10, -5.6f, 5.6f, 0.1f, 50.0f), false);
        const LightScissorResult sc_nan =
            project_spot_light_scissor(apex, right, up, fwd, 10.0f, nan_v, proj_gpu, vp, 960, 544);
        expect(sc_nan.kind == LightScissorKind::Full,
               "spot scissor: NaN spot angle conservatively falls back to Full");
    }

    // Wide point-light Gouraud guard (can_fold_wide_point_light).
    {
        expect(!can_fold_wide_point_light({0, 0, 0}, 20.0f, {0, 0, 0}, {5, 5, 0}),
               "wide point guard: range < 25 never folds on large quad");
        expect(!can_fold_wide_point_light({0, 0, 0}, 25.0f, {0, 0, 0}, {20, 20, 0}),
               "wide point guard: quad extent > 0.5*range stays in ForwardAdd");
        expect(!can_fold_wide_point_light({0, 0, 0}, 25.0f, {15, 0, 0}, {10, 10, 0}),
               "wide point guard: quad with corner outside 0.85*range stays in ForwardAdd");
        expect(can_fold_wide_point_light({0, 0, 0}, 100.0f, {15, 0, 0}, {20, 10, 0}),
               "wide point guard: room-spanning range=100 point light folds cleanly");
    }

    // object_lights(OnePassLightMode::Enabled): 4-light packing, >4 SH overflow, custom cookies, cullingMask,
    // renderMode, be.z check, wide-point large-quad guard, assign.sh large-quad spot retention, and intern_base eviction.
    {
        struct BoxCtx {
            Vector3 c, e;
        };
        auto box_bounds = [](const void* p, Vector3& c, Vector3& e) {
            const auto* b = static_cast<const BoxCtx*>(p);
            c = b->c;
            e = b->e;
        };
        std::vector<Object*> created;
        auto make_light = [&](Light::Type type, Vector3 pos, float range, float intensity,
                              Light::RenderMode mode = Light::Auto, uint32_t mask = 0xffffffffu,
                              float angle = 60.0f) -> Light* {
            auto* go = new GameObject();
            auto* tr = new Transform();
            tr->local_position = pos;
            go->add_component(tr);
            auto* l = new Light();
            l->type = type;
            l->range = range;
            l->intensity = intensity;
            l->color = {1, 1, 1, 1};
            l->render_mode = mode;
            l->culling_mask = mask;
            l->spot_angle = angle;
            go->add_component(l);
            created.push_back(l);
            created.push_back(tr);
            created.push_back(go);
            return l;
        };
        auto clear_created = [&]() {
            for (Object* o : created) retire_object(o);
            created.clear();
            flush_graveyard();
            note_light_changed();
            begin_camera_lighting();
        };

        const int32_t saved_plc = pixel_light_count();
        set_pixel_light_count(8);
        active_render_settings().spot_cookie_id = 0;
        active_render_settings().ambient_mode = 3;
        active_render_settings().ambient_sky = {0, 0, 0, 1};
        active_render_settings().changed();

        {
            auto* sun = make_light(Light::Directional, {}, 10, 1);
            auto* baked = make_light(Light::Directional, {}, 10, 5);
            auto* point = make_light(Light::Point, {0, 0, -2}, 12, 1);
            baked->baking.is_baked = point->baking.is_baked = true;
            baked->baking.bake_type = point->baking.bake_type = LightBakingOutput::Baked;
            BoxCtx small{{0, 0, 0}, {1, 1, 0}};
            LightTarget lt{nullptr, 0, box_bounds, &small};
            ScopedLightTarget slt(&lt);
            begin_camera_lighting();
            const auto a = object_lights(OnePassLightMode::Off);
            expect(a.base && a.base->light_color[0] == sun->intensity && !a.add_count && baked->enabled,
                   "baked lights stay enabled without displacing or adding to realtime lights");
            point->baking.bake_type = LightBakingOutput::Mixed;
            baked->baking.is_baked = false;
            note_light_changed();
            begin_camera_lighting();
            const auto b = object_lights(OnePassLightMode::Off);
            expect(b.base && b.base->light_color[0] == baked->intensity && b.add_count == 2,
                   "mixed lights and lights without completed baking still contribute");
            clear_created();
        }

#ifndef __vita__
        {
            auto* point = make_light(Light::Point, {31, -70, 8}, 12, 1);
            begin_camera_lighting();
            BoxCtx box{{31, -70, 6}, {1, 1, 0}};
            LightTarget lt{nullptr, 0, box_bounds, &box};
            ScopedLightTarget slt(&lt);
            const auto ol = object_lights(OnePassLightMode::Off);
            const auto* l = ol.add_count == 1 ? ol.add[0] : nullptr;
            expect(l && near(l->light_pos[0], 31) && near(l->light_pos[1], -70) && near(l->light_pos[2], 8) &&
                       near(l->light_pos[3], 1) && near(l->inverse_range, 1.0f / 12.0f),
                   "point shadow origin follows the light and inverse range is separate from homogeneous W");
            auto* cube = new Cubemap();
            created.push_back(cube);
            point->cookie_id = cube->instance_id;
            note_light_changed();
            begin_camera_lighting();
            const auto with = object_lights(OnePassLightMode::Enabled);
            expect(with.add_count == 1 && with.add_kind[0] == AddKind::PointCookie &&
                       with.add[0]->cookie_id == cube->instance_id && with.add[0]->point_cookie &&
                       std::string(add_kind_keyword(AddKind::PointCookieShadow)) == "POINT_COOKIE",
                   "a cube cookie keeps a point light in ForwardAdd with the cookie keyword");
            point->cookie_id = 0;
            note_light_changed();
            begin_camera_lighting();
            const auto plain = object_lights(OnePassLightMode::Off);
            expect(plain.add_count == 1 && plain.add_kind[0] == AddKind::Point && !plain.add[0]->point_cookie,
                   "removing the cookie restores regular point attenuation");
            clear_created();
        }
#endif

        // A short-range light can touch a large receiver without reaching its centre.
        // The pixel pass has a range cutoff, while a demoted vertex light would bleed.
        {
            set_pixel_light_count(1);
            make_light(Light::Point, {0, 0, -1}, 16.0f, 0.25f);
            make_light(Light::Point, {8, 0, -1}, 4.0f, 50.0f);
            make_light(Light::Point, {16, 0, -1}, 4.0f, 1000.0f);  // Outside the receiver.
            begin_camera_lighting();
            BoxCtx floor{{0, 0, 0}, {10, 10, 0}};
            LightTarget lt{nullptr, 0, box_bounds, &floor};
            ScopedLightTarget slt(&lt);
            const auto ol = object_lights(OnePassLightMode::Off);
            expect(ol.add_count == 1 && ol.add[0]->light_pos[0] == 8.0f && ol.vertex_lights &&
                       ol.base->pos_x[0] == 0.0f && ol.base->vertex_colors[1][0] == 0.0f,
                   "a bright edge light wins the pixel pass while an out-of-range light stays culled");
            clear_created();
            set_pixel_light_count(8);
        }

        // 1. 6 point lights on a small sprite -> 4 packed in vertex lights + 2 folded into SH, 0 ForwardAdd.
        {
            for (int k = 0; k < 6; k++) {
                make_light(Light::Point, {float(k) * 0.2f, 0.0f, -2.0f}, 12.0f, 1.0f + float(k) * 0.5f);
            }
            begin_camera_lighting();
            BoxCtx small{{0, 0, 0}, {1.0f, 1.0f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &small};
            ScopedLightTarget slt(&lt);

            const ObjectLights ol_off = object_lights(OnePassLightMode::Off);
            expect(ol_off.add_count == 6 && !ol_off.vertex_lights,
                   "onepass Off: 6 point lights stay in ForwardAdd");

            const ObjectLights ol_on = object_lights(OnePassLightMode::Enabled);
            expect(ol_on.add_count == 0 && ol_on.vertex_lights && ol_on.base != nullptr,
                   "onepass Enabled: 6 point lights on small box fold to 0 ForwardAdd + VERTEXLIGHT_ON");
            const LightBlock b = *ol_on.base;
            bool all4_lit = true;
            for (int k = 0; k < 4; k++)
                all4_lit = all4_lit && (b.vertex_colors[k][0] > 0.0f && b.atten4[k] > 0.0f);
            expect(all4_lit, "onepass Enabled: 4 brightest point lights packed into vertex_colors/atten4");
            const bool sh_nonzero = (b.sh[0][3] > 0.0f || b.sh[0][2] != 0.0f);
            expect(sh_nonzero, "onepass Enabled: >4 point lights overflow into SH");

            // 2. be.z > kOnePassSmallExtent (3D mesh bounds) is NOT small -> keeps ForwardAdd.
            BoxCtx deep{{0, 0, 0}, {1.0f, 1.0f, 4.0f}};
            lt.ctx = &deep;
            const ObjectLights ol_deep = object_lights(OnePassLightMode::Enabled);
            expect(ol_deep.add_count == 6 && !ol_deep.vertex_lights,
                   "onepass Enabled: be.z > 2.5 is not treated as small (keeps ForwardAdd)");
            clear_created();
        }

        // 3. Wide-point large-quad guard in object_lights.
        {
            make_light(Light::Point, {0, 0, -2}, 30.0f, 2.0f);
            make_light(Light::Point, {0, 0, -2}, 100.0f, 1.5f);
            begin_camera_lighting();
            BoxCtx giant{{0, 0, 0}, {20.0f, 20.0f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &giant};
            ScopedLightTarget slt(&lt);
            const ObjectLights ol = object_lights(OnePassLightMode::Enabled);
            // range=30 fails extent > 0.5*30 so stays in ForwardAdd; range=100 fits well inside range so folds!
            expect(ol.add_count == 1 && ol.add_kind[0] == AddKind::Point && ol.vertex_lights,
                   "onepass Enabled: range=30 stays ForwardAdd on 40x40 quad while range=100 folds");
            clear_created();
        }

        // 4. Custom spot cookies (Light.cookie & RenderSettings.m_SpotCookie) keep ForwardAdd + AddKind::SpotCookie.
        {
            auto* cookie_tex = new Texture2D();
            created.push_back(cookie_tex);
            Light* sp = make_light(Light::Spot, {0, 0, -4}, 12.0f, 2.0f, Light::Auto, 0xffffffffu, 60.0f);
            begin_camera_lighting();
            BoxCtx small{{0, 0, 0}, {1.0f, 1.0f, 0.0f}};
            BoxCtx large{{0, 0, 0}, {6.0f, 6.0f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &small};
            ScopedLightTarget slt(&lt);

            // Default spot on small box -> folded.
            const ObjectLights ol_def_small = object_lights(OnePassLightMode::Enabled);
            expect(ol_def_small.add_count == 0 && ol_def_small.vertex_lights,
                   "onepass Enabled: default spot on small box folds into ForwardBase");

            // Default spot on large box -> AddKind::Spot (keyword "SPOT").
            lt.ctx = &large;
            const ObjectLights ol_def_large = object_lights(OnePassLightMode::Enabled);
            expect(ol_def_large.add_count == 1 && ol_def_large.add_kind[0] == AddKind::Spot &&
                       std::string(add_kind_keyword(ol_def_large.add_kind[0])) == "SPOT",
                   "onepass Enabled: default spot on large box uses AddKind::Spot");

            // Light.cookie set -> NOT folded even on small box, uses AddKind::SpotCookie (keyword "SPOT").
            sp->cookie_id = cookie_tex->instance_id;
            note_light_changed();
            begin_camera_lighting();
            lt.ctx = &small;
            const ObjectLights ol_lcookie = object_lights(OnePassLightMode::Enabled);
            expect(ol_lcookie.add_count == 1 && !ol_lcookie.add[0]->pending_cookie &&
                       ol_lcookie.add_kind[0] == AddKind::SpotCookie &&
                       std::string(add_kind_keyword(ol_lcookie.add_kind[0])) == "SPOT",
                   "onepass Enabled: Light.cookie spot stays ForwardAdd with AddKind::SpotCookie");

            // Light.cookie cleared, RenderSettings.spot_cookie_id set to a custom cookie -> ForwardAdd + SpotCookie!
            sp->cookie_id = 0;
            active_render_settings().default_spot_cookie_id = 0;
            active_render_settings().spot_cookie_id = cookie_tex->instance_id;
            active_render_settings().changed();
            note_light_changed();
            begin_camera_lighting();
            const ObjectLights ol_rscookie = object_lights(OnePassLightMode::Enabled);
            expect(ol_rscookie.add_count == 1 && !ol_rscookie.add[0]->pending_cookie &&
                       ol_rscookie.add_kind[0] == AddKind::SpotCookie,
                   "onepass Enabled: custom RenderSettings.m_SpotCookie spot stays ForwardAdd with AddKind::SpotCookie");

            // When RenderSettings.spot_cookie_id is Unity's built-in default "Soft" cookie, treat it as analytic default!
            active_render_settings().default_spot_cookie_id = cookie_tex->instance_id;
            active_render_settings().changed();
            note_light_changed();
            begin_camera_lighting();
            const ObjectLights ol_rsdef_small = object_lights(OnePassLightMode::Enabled);
            expect(ol_rsdef_small.add_count == 0 && ol_rsdef_small.vertex_lights,
                   "onepass Enabled: Unity default Soft m_SpotCookie folds cleanly on small box");
            lt.ctx = &large;
            const ObjectLights ol_rsdef_large = object_lights(OnePassLightMode::Enabled);
            expect(ol_rsdef_large.add_count == 1 && ol_rsdef_large.add_kind[0] == AddKind::Spot,
                   "onepass Enabled: Unity default Soft m_SpotCookie uses analytic AddKind::Spot on large box");

            active_render_settings().spot_cookie_id = 0;
            active_render_settings().default_spot_cookie_id = 0;
            active_render_settings().changed();
            clear_created();
        }

        // A gathered spot shares its cone across renderers, but a change must invalidate that cone.
        {
            Light* spot = make_light(Light::Spot, {0, 0, -4}, 12.0f, 2.0f, Light::Auto, 0xffffffffu, 20.0f);
            begin_camera_lighting();
            BoxCtx center{{0, 0, 0}, {0.1f, 0.1f, 0.0f}};
            BoxCtx side{{3, 0, 0}, {0.1f, 0.1f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &center};
            ScopedLightTarget slt(&lt);
            expect(object_lights(OnePassLightMode::Off).add_count == 1, "narrow spot reaches the center");
            lt.ctx = &side;
            expect(!object_lights(OnePassLightMode::Off).add_count, "same narrow spot misses a second renderer");
            spot->spot_angle = 90.0f;
            note_light_changed();
            expect(object_lights(OnePassLightMode::Off).add_count == 1, "widening a spot refreshes its bounds");
            expect(object_lights(OnePassLightMode::Enabled).vertex_lights, "folding uses the widened cone");
            spot->spot_angle = 20.0f;
            begin_camera_lighting();
            expect(!object_lights(OnePassLightMode::Off).add_count, "the next camera gathers a fresh cone");
            clear_created();
        }

        // 5. cullingMask & ForceVertex spot in assign.sh on large quad (interior hit, center outside cone).
        {
            // Spotlight at (4, 0, -4) pointing +Z with narrow 20 deg cone: hits right half of large quad at (0,0,0),
            // ext=(6,6,0), while center (0,0,0) and all 4 corners are outside the cone.
            make_light(Light::Spot, {4, 0, -4}, 12.0f, 3.0f, Light::ForceVertex, 1u << 3, 20.0f);
            begin_camera_lighting();
            BoxCtx large{{0, 0, 0}, {6.0f, 6.0f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &large};
            ScopedLightTarget slt(&lt);
            const ObjectLights ol_wrong_layer = object_lights(OnePassLightMode::Enabled);
            expect(ol_wrong_layer.base && ol_wrong_layer.base->sh[0][3] == 0.0f && ol_wrong_layer.add_count == 0,
                   "onepass Enabled: cullingMask excludes mismatched layer");

            lt.layer = 3;
            const ObjectLights ol_hit_layer = object_lights(OnePassLightMode::Enabled);
            expect(ol_hit_layer.base && ol_hit_layer.base->sh[0][3] > 0.0f,
                   "onepass Enabled: ForceVertex spot on large quad keeps SH contribution even when center is outside cone");
            clear_created();
        }

        {
            Light* left = make_light(Light::Point, {-2, 0, 0}, 10.0f, 1.0f, Light::ForceVertex);
            make_light(Light::Point, {2, 0, 0}, 10.0f, 1.0f, Light::ForceVertex);
            begin_camera_lighting();
            BoxCtx box{{-1, 0, 0}, {0.5f, 0.5f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &box};
            ScopedLightTarget slt(&lt);
            const auto* first = object_lights(OnePassLightMode::Off).base;
            expect(first && first->pos_x[0] == -2 && first->pos_x[1] == 2, "nearer vertex light first");
            radical::test::draw_bench("moving bounds, two vertex lights", 300000, [&](int i) {
                box.c.x = -1.0f - float(i & 31) * 0.01f;
                return unsigned(object_lights(OnePassLightMode::Off).base->version);
            });
            box.c.x = 1;
            const auto* other = object_lights(OnePassLightMode::Off).base;
            expect(other != first && other->pos_x[0] == 2, "moving bounds reorder vertex lights");
            left->range = 5;
            note_light_changed();
            const auto* resized = object_lights(OnePassLightMode::Off).base;
            expect(resized != other && resized->atten4[1] == 1, "local change refreshes vertex attenuation");
            clear_created();
        }

        // Same light, same epoch, different analytic cookie weights.
        {
            make_light(Light::Spot, {0, 0, -4}, 12, 1, Light::ForcePixel, 1u, 90);
            begin_camera_lighting();
            BoxCtx box{{0, 0, 0}, {0.1f, 0.1f, 0}};
            LightTarget lt{nullptr, 0, box_bounds, &box};
            ScopedLightTarget slt(&lt);
            const auto* centre = object_lights(OnePassLightMode::Enabled).base;
            box.c.x = 3;
            const auto* edge = object_lights(OnePassLightMode::Enabled).base;
            expect(edge->vertex_colors[0][0] > 0 && edge->vertex_colors[0][0] < centre->vertex_colors[0][0],
                   "moving inside a spot updates the folded vertex color");
            clear_created();
        }

        // 6. intern_base 512-slot table holds >64 distinct blocks in one epoch without evicting, and 512-slot FIFO
        //    eviction bumps LightBlock::version even when slot pointer aliases.
        {
            Light* sp = make_light(Light::Spot, {0, 0, -4}, 12.0f, 1.0f, Light::ForcePixel, 1u, 90.0f);
            begin_camera_lighting();
            BoxCtx small{{0, 0, 0}, {0.1f, 0.1f, 0.0f}};
            LightTarget lt{nullptr, 0, box_bounds, &small};
            ScopedLightTarget slt(&lt);

            const ObjectLights ol0 = object_lights(OnePassLightMode::Enabled);
            const LightBlock* ptr0 = ol0.base;
            const uint64_t ver0 = ptr0->version;
            // Insert 80 genuinely distinct blocks in the same lighting epoch: slot 0 must survive with exact ptr & version.
            int inserted = 0;
            for (int k = 1; k <= 80; k++) {
                small.c.x = 2.01f + float(k) * 0.02f;  // Inside spot smoothstep falloff band -> distinct vertex_colors.
                const ObjectLights olk = object_lights(OnePassLightMode::Enabled);
                if (olk.base != ptr0) inserted++;
            }
            expect(inserted == 80, "intern_base: 80 distinct spot falloff positions allocate 80 distinct slots");
            small.c.x = 0.0f;
            const ObjectLights ol0_again = object_lights(OnePassLightMode::Enabled);
            expect(ol0_again.base == ptr0 && ol0_again.base->version == ver0,
                   "intern_base: 80 distinct blocks in one epoch do not evict slot 0");

            // Now wrap the remaining 512 - 80 = 432 FIFO slots across epochs and verify pointer reuse gets a distinct version.
            const LightBlock* ptr_wrap = nullptr;
            uint64_t ver_wrap = 0;
            for (int k = 81; k <= 512; k++) {
                sp->intensity = 1.0f + float(k) * 0.25f;
                note_light_changed();
                begin_camera_lighting();
                const ObjectLights olk = object_lights(OnePassLightMode::Enabled);
                if (k == 512) {
                    ptr_wrap = olk.base;
                    ver_wrap = olk.base->version;
                }
            }
            expect(ptr_wrap == ptr0 && ver_wrap != ver0,
                   "intern_base: 512-slot FIFO wrap reuses slot pointer with a distinct version");
            clear_created();
        }

        set_pixel_light_count(saved_plc);
    }

    // A cone centered on the left edge spans the full height of this thin world-space strip.
    // Put its right edge halfway between pixels, accounting for the two-pixel pad.
    {
        SpriteSpotPlane plane{{0, -0.01f, 0}, {1, 0.01f, 0}, {1, 1}, {7, 11, 100, 200}};
        auto clip = [&](int width, const gfx::Viewport* volume = nullptr, bool opaque = false) {
            LightBlock light{};
            auto* m = light.world_to_light;
            m[11] = 1;
            m[14] = m[15] = 2 * (width - 2.5f) / 100;
            return sprite_spot_scissor(plane, light, volume, opaque);
        };
        const auto small = clip(49), half = clip(50), wide = clip(59);
        expect(small.kind == LightScissorKind::Clipped && small.rect.width == 49 && !small.requires_alpha_program,
               "sprite plane: below 50% allows the base replay");
        expect(half.kind == LightScissorKind::Clipped && half.rect.width == 50 && half.requires_alpha_program &&
                   wide.kind == LightScissorKind::Clipped && wide.rect.width == 59 && wide.requires_alpha_program,
               "sprite plane: 50% through just below 60% requires the dedicated replay");
        expect(clip(60).kind == LightScissorKind::Full, "sprite plane: exactly 60% keeps the original draw");

        // The effective footprint is the padded visible sprite intersected with the volume.
        const gfx::Viewport left{0, 0, 97, 256};  // [7, 97) on the sprite
        expect(clip(45, &left).requires_alpha_program && clip(54, &left).kind == LightScissorKind::Full,
               "sprite volume: apply both thresholds to the original clipped footprint");
        const gfx::Viewport edge{21, 12, 90, 199}, adjacent{22, 12, 90, 199}, small_volume{26, 11, 90, 200};
        const auto pixel = clip(15, &edge);
        expect(pixel.kind == LightScissorKind::Clipped && pixel.rect.x == 21 && pixel.rect.width == 1 &&
                   pixel.rect.y == 12 && pixel.rect.height == 199,
               "sprite volume: a one-column intersection survives both pads and the offset viewport");
        expect(clip(15, &adjacent).kind == LightScissorKind::Empty,
               "sprite volume: touching half-open edges have no RGB overlap");
        expect(clip(15, &small_volume).kind == LightScissorKind::Full,
               "sprite volume: keep the original pass when the overlap falls below the area floor");

        plane.visible.height = 512;
        const auto opaque = clip(84, nullptr, true);
        expect(opaque.kind == LightScissorKind::Clipped && opaque.rect.width == 84 && !opaque.requires_alpha_program,
               "opaque sprite: clip at an estimated 8192 pixels saved");
        expect(clip(85, nullptr, true).kind == LightScissorKind::Full && clip(84).kind == LightScissorKind::Full,
               "opaque sprite: reject smaller savings and keep the alpha replay threshold");
        expect(clip(15, &adjacent, true).kind == LightScissorKind::Empty &&
                   clip(15, &small_volume, true).kind == LightScissorKind::Full,
               "opaque sprite: respect the existing volume and minimum footprint");
    }

    // Use a small offset viewport so that the middle node lies exactly under each light.
    {
        SpriteLightGrid grid;
        SpriteSpotPlane plane{{0, 0, 0}, {}, {}, {16, 32, 32, 32}};
        const auto vp = Matrix4::identity();
        LightBlock point{}, spot{}, behind{};
        point.light_pos[2] = spot.light_pos[2] = -1;
        point.light_color[0] = 1;
        spot.light_color[1] = 8;
        spot.world_to_light[14] = 0.125f;
        behind.light_color[2] = 1;
        const LightBlock* blocks[] = {&point, &spot, &behind};
        AddKind kinds[] = {AddKind::Point, AddKind::Spot, AddKind::Point};
        ObjectLights lights{};
        lights.add_count = 3;
        lights.add = blocks;
        lights.add_kind = kinds;
        auto compute = [&](int step) { return grid.compute(plane, vp, plane.visible, lights, step); };
        expect(compute(16) && grid.w == 3 && grid.h == 3 && grid.x == 16 && grid.y == 32 &&
                   grid.bytes.size() == 36 && grid.bytes[16] == 64 && grid.bytes[17] == 255 &&
                   grid.bytes[18] == 0 && grid.bytes[19] == 255 && !grid.bytes[0] && !grid.bytes[1],
               "sprite grid samples point and spot attenuation, saturates RGB and rejects back lights");
        spot.world_to_light[14] = -0.125f;
        expect(compute(16) && !grid.bytes[17], "sprite grid rejects the opposite half of the cone");
        plane.visible = {0, 2, 960, 540};
        expect(compute(16) && grid.w == 61 && grid.h == 35 && !grid.y &&
                   compute(24) && grid.w == 41 && grid.h == 24, "sprite grid covers the full letterboxed viewport");
        const gfx::Viewport view = plane.visible;
        lights.add_count = 2;
        plane.visible = {120, 2, 120, 540};
        expect(plane.covers_eighth(view) && grid.compute(plane, vp, view, lights, 24),
               "two-light grid accepts exactly one eighth of an offset viewport");
        --plane.visible.width;
        expect(!plane.covers_eighth(view), "two-light grid rejects one column below the cutoff");
        plane.visible = {0, 2, 960, 67};
        expect(!plane.covers_eighth(view), "two-light grid checks height as well as width");
        plane.visible = {0, 2, 960, 68};
        expect(plane.covers_eighth(view), "two-light grid accepts smallest height above one eighth");
        lights.add_count = 1;
        expect(!grid.compute(plane, vp, view, lights, 24), "a single point light never uses a grid");
        const LightBlock* spot_only[] = {&spot};
        AddKind spot_kind[] = {AddKind::Spot};
        ObjectLights one_spot{};
        one_spot.add_count = 1;
        one_spot.add = spot_only;
        one_spot.add_kind = spot_kind;
        spot.world_to_light[14] = 0.125f;
        plane.visible = {16, 32, 32, 32};
        expect(grid.compute(plane, vp, plane.visible, one_spot, 16) && grid.bytes[17] == 255 && !grid.bytes[16],
               "a single ordinary spotlight can use the grid");
        lights.add_count = 3;
        plane.visible = {7, 5, 954, 539};
        expect(!compute(16), "sprite grid rejects out-of-bounds footprints");
        plane.visible = {0, 0, 960, 544};
        expect(!compute(0) && !compute(8) && !compute(32), "sprite grid rejects unsupported spacings");
        kinds[1] = AddKind::SpotCookie;
        expect(!compute(16), "sprite grid keeps custom cookies on the original passes");
    }

    // Keep every potentially lit sample of a rotating cone, including a flipped offset viewport.
    {
        Sprite sp;
        sp.positions = {{-12, -6, 0}, {12, -6, 0}, {12, 6, 0}, {-12, 6, 0}};
        SpriteRenderer sr;
        sr.sprite = &sp;
        sr.flip_x = true;
        const auto world = Matrix4::trs({0, 0, -5}, {0, 0, 0, 1}, {1, 1, 1});
        const Matrix4 proj = Matrix4::ortho(-10, 10, -5, 5, 0.1f, 100);
        const gfx::Viewport v{40, 32, 800, 400};
        SpriteSpotPlane plane{};
        for (bool rt : {false, true}) {
            expect(sprite_spot_plane(sr, world, gpu_projection(proj, rt), v, 960, 544, plane),
                   "sprite plane: ordinary orthographic projection");
            bool contains = true;
            int clipped = 0, samples = 0;
            for (int step = -6; step <= 6; step++) {
                const float a = step * 0.08f;
                const Matrix4 local = Matrix4::trs({1, 2, -8}, {0, std::sin(a), 0, std::cos(a)}, {1, 1, 1});
                const Matrix4 spot = spot_world_to_light(local.inverse(), 50, 52);
                LightBlock light;
                std::memcpy(light.world_to_light, spot.m, sizeof spot.m);
                const auto sc = sprite_spot_scissor(plane, light);
                if (sc.kind == LightScissorKind::Full) continue;
                if (sc.kind == LightScissorKind::Clipped) clipped++;
                for (int y = 0; y < v.height; y += 3)
                    for (int x = 0; x < v.width; x += 3) {
                        auto q = spot.point({(x + 0.5f) / 40 - 10, (rt ? 1 : -1) * ((y + 0.5f) / 40 - 5), -5});
                        const float z = std::max(q.z, 1e-4f);
                        if (q.z <= 0 || 4 * (q.x * q.x + q.y * q.y) >= z * z) continue;
                        samples++;
                        const auto& r = sc.rect;
                        contains &= sc.kind == LightScissorKind::Clipped && x + v.x >= r.x && y + v.y >= r.y &&
                                    x + v.x < r.x + r.width && y + v.y < r.y + r.height;
                    }
            }
            expect(contains && clipped >= 6 && samples > 500, "sprite plane: clipped spot contains all lit samples");
        }
        LightBlock light;
        const Matrix4 outside = spot_world_to_light(Matrix4::trs({-20, 0, 8}, {0, 0, 0, 1}, {1, 1, 1}), 50, 30);
        std::memcpy(light.world_to_light, outside.m, sizeof outside.m);
        expect(sprite_spot_scissor(plane, light).kind == LightScissorKind::Empty, "sprite plane: cone misses");
        light.world_to_light[1] = std::numeric_limits<float>::infinity();
        expect(sprite_spot_scissor(plane, light).kind == LightScissorKind::Full, "sprite plane: invalid light");
        const Matrix4 broad = spot_world_to_light(Matrix4::trs({0, 0, 35}, {0, 0, 0, 1}, {1, 1, 1}), 50, 90);
        std::memcpy(light.world_to_light, broad.m, sizeof broad.m);
        expect(sprite_spot_scissor(plane, light).kind == LightScissorKind::Full, "sprite plane: broad cone");
        auto rejected = [&](const Matrix4& w, const Matrix4& p) {
            return !sprite_spot_plane(sr, w, gpu_projection(p, false), v, 960, 544, plane);
        };
        // A two-pixel strip on a tall target would pass the area threshold with padding alone.
        auto visible = [&](float x, float y) {
            Matrix4 w = world;
            w.m[12] = x;
            w.m[13] = y;
            return sprite_spot_plane(sr, w, gpu_projection(proj, false), {0, 0, 16384, 16384}, 16384, 16384, plane);
        };
        expect(!visible(23, 0) && !visible(-23, 0) && !visible(0, 12) && !visible(0, -12),
               "sprite plane: wholly offscreen before padding");
        expect(!visible(22, 0) && visible(21.9f, 0), "sprite plane: touching vs crossing the viewport edge");
        Matrix4 invalid = world;
        invalid.m[0] = std::numeric_limits<float>::quiet_NaN();
        Matrix4 oblique = proj;
        oblique.m[2] = 0.01f;
        expect(rejected(invalid, proj) && rejected(world, oblique) &&
                   rejected(world, Matrix4::perspective(60, 2, 1, 100)) && rejected(Matrix4::identity(), proj),
               "sprite plane: invalid, oblique, perspective or behind near");
        Matrix4 tilted = world;
        tilted.m[2] = 0.1f;
        expect(rejected(tilted, proj), "sprite plane: tilted transform");
        auto accepts = [&](SpritePlaneLimit limit) {
            return sprite_spot_plane(sr, world, gpu_projection(proj, false), v, 960, 544, plane, limit);
        };
        sp.indices = {0, 1, 2, 0, 2, 3};
        expect(accepts(SpritePlaneLimit::QuadGrid), "two-light grid accepts a four-vertex sprite");
        sp.indices.resize(3);
        expect(!accepts(SpritePlaneLimit::QuadGrid), "two-light grid needs six indices");
        sp.indices.resize(6);
        sp.positions.resize(5);
        expect(!accepts(SpritePlaneLimit::QuadGrid) && accepts(SpritePlaneLimit::Grid),
               "two-light grid rejects detailed sprites before the bounds scan");
        sp.positions.resize(128);
        expect(rejected(world, proj) && accepts(SpritePlaneLimit::Grid),
               "sprite grid accepts larger planar sprites without widening the ordinary scissor path");
        sp.positions.resize(129);
        expect(!accepts(SpritePlaneLimit::Grid) && accepts(SpritePlaneLimit::ComplexGrid),
               "only the extended grid accepts more than 128 vertices");
        sp.positions.resize(1024);
        expect(accepts(SpritePlaneLimit::ComplexGrid), "extended grid accepts 1024 vertices");
        sp.positions.back().z = 1;
        expect(!accepts(SpritePlaneLimit::ComplexGrid), "extended grid checks the final vertex for planarity");
        sp.positions.back().z = 0;
        sp.positions.resize(1025);
        expect(!accepts(SpritePlaneLimit::ComplexGrid), "extended grid stops at 1024 vertices");
        sp.positions.resize(4);
        sp.positions[1].z = 0.01f;
        expect(rejected(world, proj), "sprite plane: non-planar geometry keeps original pass");
    }

    // RADICAL_SPRITE_ONEPASS_LIGHTS test hook.
    {
        set_sprite_onepass_lights_for_test(1);
        expect(sprite_onepass_lights_enabled(), "one-pass sprite lights test hook on");
        set_sprite_onepass_lights_for_test(0);
        expect(!sprite_onepass_lights_enabled(), "one-pass sprite lights test hook off");
        set_sprite_onepass_lights_for_test(-1);
    }

    // One-pass lit sprite dynamic batching & break conditions + draw_pass_lit VERTEXLIGHT_ON guard.
    {
        struct DummyBuf final : gfx::Buffer {
            std::vector<uint8_t> data;
        };
        struct CountingDev final : gfx::Device {
            bool hdr_targets() const override { return true; }
            int draw_calls = 0;
            gfx::PipelineState states[4]{};
            gfx::Program* programs[4]{};
            gfx::Program* vertices[4]{};
            gfx::Program* replay = nullptr;
            int replay_requests = 0;
            bool opaque = false, split_scene = false;
            int spacing = 0, grid_requests = 0, grid_base_requests = 0, grid_uploads = 0;
            int last_grid_w = 0, last_grid_h = 0;
            std::vector<uint8_t> last_grid_bytes;
            std::vector<uint8_t> last_frag_cb0;
            gfx::Program* grid_program = nullptr;
            gfx::Program* grid_base_program = nullptr;
            bool upload = false;
            int sprite_grid_spacing() const override { return spacing; }
            gfx::Program* sprite_grid_program(gfx::Program* v, gfx::Program* base, const gfx::ProgramLayout&,
                                             const gfx::BlendState& blend) override {
                ++grid_requests;
                expect(draw_calls == 1 && v == vertices[0] && base == programs[0] &&
                           blend.src == 1 && blend.dst == 1 && blend.write_mask == 15,
                       "sprite grid patches against the base pair with additive blending");
                return grid_program;
            }
            gfx::Program* sprite_grid_base_program(gfx::Program* v, gfx::Program* base, const gfx::ProgramLayout&,
                                                   const gfx::BlendState& blend) override {
                ++grid_base_requests;
                expect(draw_calls == 0 && v != nullptr && base != nullptr &&
                           blend.src == 1 && blend.dst == 10 && blend.src_alpha == 1 && blend.dst_alpha == 10 &&
                           blend.write_mask == 15,
                       "fused sprite grid patches before base draw with premultiplied alpha blending");
                return grid_base_program;
            }
            std::unique_ptr<gfx::Texture> sprite_grid_texture(int w, int h, const uint8_t* data) override {
                expect(w > 1 && w <= 61 && h > 1 && h <= 35 && data, "sprite grid upload dimensions");
                ++grid_uploads;
                if (!upload) return nullptr;
                last_grid_w = w;
                last_grid_h = h;
                last_grid_bytes.assign(data, data + size_t(w) * size_t(h) * 4);
                return std::make_unique<gfx::Texture>();
            }
            mutable gfx::Viewport queried{};
            bool target_opaque(const gfx::Viewport& v) const override {
                queried = v;
                return opaque && !(split_scene && draw_calls > 1);
            }
            gfx::Program* sprite_alpha_program(gfx::Program* vs, gfx::Program* base, const gfx::ProgramLayout& layout,
                                                const gfx::BlendState& blend) override {
                ++replay_requests;
                // In the three-light case the broad spot can precede the narrow one.
                expect(draw_calls == (split_scene || spacing ? 2 : 1) && vs == vertices[0] && base == programs[0] &&
                           layout.textures.size() == 1 && layout.textures[0].name == "_MainTex" && layout.textures[0].sampler_slot == 0 &&
                           blend.write_mask == 1 && blend.src_alpha == 1 && blend.dst_alpha == 1 && !blend.op_alpha,
                       "sprite spot: patch against the base pair, sampler layout and additive alpha mask");
                return replay;
            }
            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void* data,
                                                       gfx::BufferUsage u) override {
                auto b = std::make_unique<DummyBuf>();
                b->kind = k;
                b->usage = u;
                b->size = (std::max<size_t>(sz, 16) + 15) & ~size_t(15);
                b->data.assign(b->size, 0);
                if (data && sz) std::memcpy(b->data.data(), data, sz);
                return b;
            }
            bool update_buffer(gfx::Buffer* buf, const void* data, size_t sz) override {
                if (!buf || !data || !sz || sz > buf->size) return false;
                std::memcpy(static_cast<DummyBuf*>(buf)->data.data(), data, sz);
                return true;
            }
            bool write_buffer(gfx::Buffer* buf, size_t off, const void* data, size_t sz) override {
                if (!buf || !data || !sz || off >= buf->size || sz > buf->size - off) return false;
                std::memcpy(static_cast<DummyBuf*>(buf)->data.data() + off, data, sz);
                return true;
            }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage st, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                auto p = std::make_unique<gfx::Program>();
                p->stage = st;
                return p;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override {}
            void target_size(int& w, int& h) const override { w = 960; h = 544; }
            void set_viewport(const gfx::Viewport&) override {}
            gfx::Viewport current_clip{}, clips[4]{};
            void set_scissor(const gfx::Viewport& v) override { current_clip = v; }
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            Vector4 atlas{}, decode{};
            Vector2 uv1{};
            gfx::Texture* maps[3]{};
            void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
                if (stage == gfx::Stage::Fragment && slot == 0 && data && size)
                    last_frag_cb0.assign(static_cast<const uint8_t*>(data),
                                         static_cast<const uint8_t*>(data) + size);
                if (slot == 7 && size == sizeof(Vector4))
                    std::memcpy(stage == gfx::Stage::Vertex ? &atlas : &decode, data, size);
            }
            gfx::Texture* spot_texture = nullptr;
            gfx::Texture* main_texture = nullptr;
            void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override {
                if (stage == gfx::Stage::Fragment && slot == 0) main_texture = t;
                if (stage == gfx::Stage::Fragment && slot == 1) spot_texture = t;
                if (stage == gfx::Stage::Fragment && slot >= 2 && slot <= 4) maps[slot - 2] = t;
            }
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& c) override {
                for (int i = 0; i < c.attrib_count; ++i) {
                    const auto& a = c.attribs[i];
                    if (a.semantic != gfx::Semantic::TexCoord || a.index != 1 || a.format != gfx::AttribFormat::Float32 ||
                        a.dim != 2) continue;
                    const auto& stream = c.streams[a.stream];
                    const auto& data = static_cast<DummyBuf*>(stream.buffer)->data;
                    const size_t at = stream.offset + a.offset;
                    if (at + sizeof uv1 <= data.size()) std::memcpy(&uv1, data.data() + at, sizeof uv1);
                }
                if (draw_calls < 4) {
                    states[draw_calls] = c.state;
                    programs[draw_calls] = c.ps;
                    vertices[draw_calls] = c.vs;
                    clips[draw_calls] = current_clip;
                }
                ++draw_calls;
            }
            void backbuffer_size(int& w, int& h) const override { w = 960; h = 544; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        CountingDev dev;
        set_device_for_test(&dev);
        {
            Camera camera;
            camera.orthographic = false;
            camera.allow_hdr = false;
            Mesh mesh;
            const Vector3 points[] = {{0, 0, 1}, {0, 1, 1}, {1, 0, 1}};
            const uint32_t indices[] = {0, 1, 2};
            mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(points), 3);
            mesh.set_indices(-1, 0, indices, 3, true, 0);
            Shader shader;
            shader.data = std::make_shared<ShaderData>();
            shader.data->ok = true;
            shader.data->keyword_names = {"UNITY_HDR_ON"};
            auto& passes = shader.data->subshaders.emplace_back().passes;
            auto add_pass = [&](const char* mode) {
                ShaderPass& pass = passes.emplace_back();
                pass.tags["LIGHTMODE"] = mode;
                pass.vs.variants.emplace_back().program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
                pass.ps.variants.emplace_back().program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
            };
            add_pass("PREPASSBASE");
            add_pass("PrePassFinal");
            passes[1].state.zwrite.value = 0;
            passes[1].state.ztest.value = 3;
            auto& variants = passes[1].ps.variants;
            variants[0].textures = {{property_id("_MainTex"), "_MainTex", 0, 0},
                                    {property_id("_LightBuffer"), "_LightBuffer", 1, 1}};
            Texture2D texture;
            texture.width = texture.height = 1;
            texture.texture_format = 4;
            texture.pixels.assign(4, 23);
            Material mat;
            mat.shader = &shader;
            MaterialPropertyBlock block;
            block.props.set_texture(property_id("_MainTex"), &texture);
            mat.props.set_texture(property_id("_LightBuffer"), &texture);
            auto draw = [&] {
                dev.draw_calls = 0;
                dev.main_texture = dev.spot_texture = nullptr;
                queue_mesh(&mesh, 0, Matrix4::identity(), &mat, 0, &camera, &block);
                render_camera_scene(&camera);
                return dev.draw_calls;
            };
            expect(draw() == 0, "prepass: no fallback on default cameras");
            camera.rendering_path = Camera::DeferredLighting;
            expect(draw() == 2 && dev.states[0].zwrite && !dev.states[0].blend.write_mask &&
                       !dev.states[1].zwrite && dev.states[1].ztest == 3 && dev.states[1].blend.write_mask == 15 &&
                       dev.programs[0] == passes[0].ps.variants[0].program.get() &&
                       dev.programs[1] == variants[0].program.get(),
                   "prepass: depth-only base, authored equal-depth final");
            expect(dev.main_texture == texture.gpu() && dev.spot_texture == default_texture("white"),
                   "prepass: keeps property block and binds zero logarithmic light");
            camera.allow_hdr = true;
            expect(draw() == 2 && dev.spot_texture == default_texture("white"),
                   "prepass: an HDR camera with a stripped HDR variant still gets logarithmic light");
            auto& hdr = variants.emplace_back();
            hdr.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
            hdr.textures = variants[0].textures;
            hdr.keywords = {0};
            passes[1].ps.cache = std::make_shared<VariantCache>();
            expect(draw() == 2 && dev.programs[1] == hdr.program.get() && dev.spot_texture == default_texture("black"),
                   "prepass: zero linear light for the selected HDR variant");
            mat.render_queue = 2501;
            expect(draw() == 0, "prepass: transparent queue excluded");
            mat.render_queue = -1;
            camera.orthographic = true;
            expect(draw() == 0, "prepass: orthographic cameras stay forward");
            camera.orthographic = false;
            auto program = std::move(hdr.program);
            expect(draw() == 0, "prepass: missing final program leaves depth untouched");
            hdr.program = std::move(program);
            passes[0].state.zwrite.value = 0;
            expect(draw() == 0, "prepass: a non-writing base cannot seed depth");
            passes[0].state.zwrite.value = 1;

            // A MeshRenderer can share this same material with an unbaked Graphics.DrawMesh.
            const Vector2 uv[] = {{0.75f, 0.25f}, {0, 1}, {1, 0}};
            mesh.set_channel(5, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 3);
            GameObject go;
            Transform tr;
            MeshFilter filter;
            MeshRenderer renderer;
            filter.shared_mesh = &mesh;
            renderer.set_shared_material(0, &mat);
            renderer.edit_property_block() = block.props;
            go.add_component(&tr);
            go.add_component(&filter);
            go.add_component(&renderer);
            Texture2D color, direction, mask;
            for (auto* t : {&color, &direction, &mask}) {
                t->width = t->height = 1;
                t->texture_format = 4;
                t->pixels.assign(4, 127);
            }
            set_lightmaps({{color.instance_id, direction.instance_id, mask.instance_id}, {mask.instance_id}, {}});
            set_lightmaps_mode(1);
            const Vector4 st{0.5f, 0.25f, -0.01f, 0.7f};
            renderer.set_lightmap({0, st});
            shader.data->keyword_names = {"UNITY_HDR_ON", "LIGHTMAP_ON", "DIRLIGHTMAP_COMBINED",
                                          "SHADOWS_SHADOWMASK", "LIGHTPROBE_SH", "DIRECTIONAL"};
            auto add_baked = [&](ShaderPass& pass, std::vector<uint16_t> keys) {
                auto& vs = pass.vs.variants.emplace_back();
                auto& ps = pass.ps.variants.emplace_back();
                vs.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
                ps.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
                vs.keywords = ps.keywords = keys;
                vs.cbs.push_back({-1, "", 7, 16, {{property_id("unity_LightmapST"), "unity_LightmapST", 0, 0, 4}}});
                ps.cbs.push_back({-1, "", 7, 16, {{property_id("unity_Lightmap_HDR"), "unity_Lightmap_HDR", 0, 0, 4}}});
                ps.textures = passes[1].ps.variants[0].textures;
                ps.textures.push_back({property_id("unity_Lightmap"), "unity_Lightmap", 2, 2});
                if (std::find(keys.begin(), keys.end(), 2) != keys.end())
                    ps.textures.push_back({property_id("unity_LightmapInd"), "unity_LightmapInd", 3, -1});
                if (std::find(keys.begin(), keys.end(), 3) != keys.end())
                    ps.textures.push_back({property_id("unity_ShadowMask"), "unity_ShadowMask", 4, 4});
            };
            add_baked(passes[1], {0, 1});
            add_baked(passes[1], {0, 1, 2, 3});
            add_baked(passes[1], {0, 1, 2, 3, 4});
            auto draw_scene = [&] {
                dev.draw_calls = 0;
                dev.maps[0] = dev.maps[1] = dev.maps[2] = nullptr;
                dev.main_texture = dev.spot_texture = nullptr;
                dev.atlas = dev.decode = {};
                dev.uv1 = {};
                render_camera_scene(&camera);
                return dev.draw_calls;
            };
            expect(draw_scene() == 2 && dev.vertices[1] == passes[1].vs.variants[2].program.get() &&
                       dev.programs[1] == variants[3].program.get() && dev.spot_texture == default_texture("black"),
                   "lightmap: directional masked HDR final without probe SH");
            expect(dev.main_texture == texture.gpu() && dev.maps[0] == color.gpu() && dev.maps[1] == direction.gpu() &&
                       dev.maps[2] == mask.gpu() && near(dev.decode.x, 5) && near(dev.decode.y, 1),
                   "lightmap: property block, color, direction, shadow mask and gamma RGBM decoder");
            expect(near(dev.uv1.x, uv[0].x) && near(dev.uv1.y, uv[0].y) && near(dev.atlas.x, st.x) &&
                       near(dev.atlas.y, st.y) && near(dev.atlas.z, st.z) && near(dev.atlas.w, st.w),
                   "lightmap: local TEXCOORD1 and authored atlas transform");
            renderer.batch_count = 1;
            renderer.set_lightmap({1, st});
            expect(draw_scene() == 2 && dev.programs[1] == variants[2].program.get() && dev.maps[0] == mask.gpu() &&
                       near(dev.atlas.x, 1) && near(dev.atlas.y, 1) && near(dev.atlas.z, 0) && near(dev.atlas.w, 0),
                   "lightmap: static UVs already in atlas space, missing direction selects color only");
            renderer.batch_count = 0;
            renderer.set_lightmap({2, st});
            expect(draw_scene() == 2 && dev.programs[1] == variants[1].program.get() && !dev.maps[0],
                   "lightmap: missing color restores unbaked final");
            add_pass("ForwardBase");
            add_baked(passes.back(), {1, 5});
            add_baked(passes.back(), {1, 2, 5});
            add_baked(passes.back(), {1, 3, 5});
            camera.rendering_path = 1;  // Forward
            renderer.set_lightmap({0, st});
            set_lightmaps_mode(0);
            expect(draw_scene() == 1 && dev.programs[0] == passes.back().ps.variants[3].program.get() &&
                       dev.maps[0] == color.gpu() && !dev.maps[1] && dev.maps[2] == mask.gpu() && near(dev.atlas.z, st.z),
                   "lightmap: non-directional forward pass with mask and no realtime lights");
            set_lightmaps_mode(1);
            set_lightmaps({{color.instance_id, direction.instance_id}});
            color.texture_format = fmt::tex::BC6H;
            expect(draw_scene() == 1 && dev.programs[0] == passes.back().ps.variants[2].program.get() &&
                       dev.maps[1] == direction.gpu() && !dev.maps[2] && near(dev.decode.x, 1) && near(dev.decode.y, 1),
                   "lightmap: forward directional without a mask, full HDR needs no RGBM multiplier");
            expect(renderer.property_block_if_any() && !renderer.property_block_if_any()->find(property_id("unity_Lightmap")) &&
                       mat.keywords.empty() &&
                       !global_properties().find(property_id("unity_Lightmap")),
                   "lightmap: per-draw bindings leave renderer, material and globals alone");
            go.set_active_self(false);
            expect(draw() == 1 && dev.programs[0] == passes.back().ps.variants[0].program.get(),
                   "prepass: forward camera uses the queued draw without a renderer lightmap");
            // A forward-only depth pass need not clip the same pixels as the
            // deferred pair. It must not seed the depth buffer on this path.
            add_pass("Always");
            passes.back().state.col_mask.value = 0;
            add_pass("ForwardAdd");
            std::rotate(passes.begin(), passes.begin() + 2, passes.end());
            std::swap(passes[0], passes[1]);
            camera.rendering_path = Camera::DeferredLighting;
            expect(draw() == 2 && dev.programs[0] == passes[3].ps.variants[0].program.get() &&
                       dev.states[0].blend.write_mask == 0 && dev.programs[1] == passes[4].ps.variants[1].program.get(),
                   "prepass: mixed shader selects only the deferred pair");
            passes[3].state.zwrite.value = 0;
            expect(draw() >= 2 && dev.programs[0] == passes[0].ps.variants[0].program.get() &&
                       dev.programs[1] == passes[1].ps.variants[0].program.get(),
                   "prepass: incomplete pair falls back to forward without writing partial depth");
            reset_lightmaps();
            dev.draw_calls = 0;
        }
        set_sprite_onepass_lights_for_test(1);
        const int32_t saved_plc = pixel_light_count();
        set_pixel_light_count(4);
        active_render_settings().spot_cookie_id = 0;
        active_render_settings().ambient_mode = 3;
        active_render_settings().ambient_sky = {0.1f, 0.1f, 0.1f, 1.0f};
        active_render_settings().changed();

        auto make_lit_shader = [&](const char* name, bool has_vertex_lights) {
            auto* sh = new Shader();
            sh->data = std::make_shared<ShaderData>();
            sh->data->name = name;
            sh->data->ok = true;
            sh->data->keyword_names = {"DIRECTIONAL", "VERTEXLIGHT_ON", "POINT", "SPOT"};
            SubShader sub;

            auto make_cb0 = [&](bool with_4light, bool with_light_col) {
                CBLayout cb0;
                cb0.name = "UnityPerDraw";
                cb0.slot = 0;
                cb0.size = 192;
                CBParam o2w;
                o2w.prop = property_id("unity_ObjectToWorld");
                o2w.name = "unity_ObjectToWorld";
                o2w.offset = 0;
                o2w.rows = 4;
                o2w.columns = 4;
                o2w.matrix = true;
                cb0.params.push_back(o2w);
                CBParam vp;
                vp.prop = property_id("unity_MatrixVP");
                vp.name = "unity_MatrixVP";
                vp.offset = 64;
                vp.rows = 4;
                vp.columns = 4;
                vp.matrix = true;
                cb0.params.push_back(vp);
                if (with_4light) {
                    CBParam px;
                    px.prop = property_id("unity_4LightPosX0");
                    px.name = "unity_4LightPosX0";
                    px.offset = 128;
                    px.rows = 4;
                    px.columns = 1;
                    cb0.params.push_back(px);
                }
                if (with_light_col) {
                    CBParam lc;
                    lc.prop = property_id("_LightColor0");
                    lc.name = "_LightColor0";
                    lc.offset = 144;
                    lc.rows = 4;
                    lc.columns = 1;
                    cb0.params.push_back(lc);
                }
                return cb0;
            };

            ShaderPass p0;
            p0.type = 0;
            p0.tags["LightMode"] = "ForwardBase";
            const CgProgram* cg0 = find_cg_program(name, 0, {});
            {
                ProgramVariant vs0;
                vs0.materialized = true;
                vs0.keywords = {0};
                vs0.key = {name, 0, gfx::Stage::Vertex, {"DIRECTIONAL"}};
                vs0.cg = cg0;
                vs0.canonical_object_transform = true;
                vs0.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                vs0.cbs.push_back(make_cb0(false, true));
                p0.vs.variants.push_back(std::move(vs0));

                ProgramVariant vs1;
                vs1.materialized = true;
                vs1.keywords = {0, 1};
                vs1.key = {name, 0, gfx::Stage::Vertex, {"DIRECTIONAL", "VERTEXLIGHT_ON"}};
                vs1.cg = cg0;
                vs1.canonical_object_transform = true;
                vs1.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                vs1.cbs.push_back(make_cb0(has_vertex_lights, true));
                p0.vs.variants.push_back(std::move(vs1));

                ProgramVariant ps0;
                ps0.materialized = true;
                ps0.keywords = {0};
                ps0.key = {name, 0, gfx::Stage::Fragment, {"DIRECTIONAL"}};
                ps0.cg = cg0;
                ps0.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                ps0.cbs.push_back(make_cb0(false, true));
                TexBinding tb;
                tb.prop = property_id("_MainTex");
                tb.name = "_MainTex";
                tb.slot = 0;
                tb.sampler_slot = 0;
                ps0.textures.push_back(tb);
                p0.ps.variants.push_back(std::move(ps0));
            }
            sub.passes.push_back(std::move(p0));

            ShaderPass p1;
            p1.type = 0;
            p1.tags["LightMode"] = "ForwardAdd";
            const CgProgram* cg1 = find_cg_program(name, 1, {});
            {
                for (uint16_t k : {uint16_t(2), uint16_t(3)}) {
                    const char* kname = k == 2 ? "POINT" : "SPOT";
                    ProgramVariant vsa;
                    vsa.materialized = true;
                    vsa.keywords = {k};
                    vsa.key = {name, 1, gfx::Stage::Vertex, {kname}};
                    vsa.cg = cg1;
                    vsa.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                    vsa.cbs.push_back(make_cb0(false, true));
                    p1.vs.variants.push_back(std::move(vsa));

                    ProgramVariant psa;
                    psa.materialized = true;
                    psa.keywords = {k};
                    psa.key = {name, 1, gfx::Stage::Fragment, {kname}};
                    psa.cg = cg1;
                    psa.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    psa.cbs.push_back(make_cb0(false, true));
                    p1.ps.variants.push_back(std::move(psa));
                }
            }
            sub.passes.push_back(std::move(p1));
            sh->data->subshaders.push_back(std::move(sub));
            return sh;
        };

        Shader* sh_diff = make_lit_shader("Sprites/Diffuse", true);
        Shader* sh_novl = make_lit_shader("Custom/NoVertexLights", false);
        auto* mat_diff = new Material();
        mat_diff->shader = sh_diff;
        auto* mat_novl = new Material();
        mat_novl->shader = sh_novl;

        auto* tex = new Texture2D();
        tex->width = 4;
        tex->height = 4;
        tex->texture_format = 4;
        tex->pixels.assign(4 * 4 * 4, 255);
        auto* sp = new Sprite();
        sp->texture = tex;
        sp->positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
        sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        sp->indices = {0, 1, 2, 0, 2, 3};
        sp->recompute_bounds();

        auto* cam_go = new GameObject();
        auto* cam_tr = new Transform();
        cam_tr->local_position = {0, 0, -10};
        cam_go->add_component(cam_tr);
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 10.0f;
        cam->near_clip = 0.1f;
        cam->far_clip = 100.0f;
        cam->culling_mask = 1u << 0;
        cam_go->add_component(cam);
        set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());

        auto* l_go = new GameObject();
        auto* l_tr = new Transform();
        l_tr->local_position = {0, 0, -2};
        l_go->add_component(l_tr);
        auto* pt = new Light();
        pt->type = Light::Point;
        pt->range = 6.0f;
        pt->intensity = 2.0f;
        l_go->add_component(pt);

        auto* g0 = new GameObject();
        auto* t0 = new Transform();
        t0->local_position = {-1, 0, 0};
        g0->add_component(t0);
        auto* sr0 = new SpriteRenderer();
        g0->add_component(sr0);
        sr0->sprite = sp;
        sr0->set_shared_material(0, mat_diff);
        sr0->sorting_order = 0;

        auto* g1 = new GameObject();
        auto* t1 = new Transform();
        t1->local_position = {1, 0, 0};
        g1->add_component(t1);
        auto* sr1 = new SpriteRenderer();
        g1->add_component(sr1);
        sr1->sprite = sp;
        sr1->set_shared_material(0, mat_diff);
        sr1->sorting_order = 1;

        note_light_changed();
        begin_camera_lighting();
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 1);
        expect(dev.draw_calls == 1, "lit sprite batch: two matching one-pass Sprites/Diffuse merge into 1 draw");

        t1->local_position = {9.0f, 0, 0};
        t1->mark_transform_changed();
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 2);
        expect(dev.draw_calls == 2, "lit sprite batch: differing LightBlocks break batch (2 draws)");

        t1->local_position = {1.0f, 0, 0};
        t1->local_rotation = {std::sin(3.14159265f / 8.0f), 0.0f, 0.0f, std::cos(3.14159265f / 8.0f)};
        t1->mark_transform_changed();
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 3);
        expect(dev.draw_calls == 2, "lit sprite batch: 3D X-tilt breaks XY-planar batch (2 draws)");

        // The planar check can cache an affine result before the batch key requests an exact one.
        t1->local_rotation = {0, 0, std::sin(3.14159265f / 8.0f), std::cos(3.14159265f / 8.0f)};
        t1->mark_transform_changed();
        set_sprite_extended_batch_for_test(0);
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 4);
        expect(dev.draw_calls == 2, "lit sprite batch: exact-only batching rejects a planar Z rotation");
        set_sprite_extended_batch_for_test(1);
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 5);
        expect(dev.draw_calls == 1, "lit sprite batch: extended batching accepts the same Z rotation");

        t1->local_rotation = {0, 0, 0, 1};
        t1->local_scale = {1, 1, -1};
        t1->mark_transform_changed();
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 6);
        expect(dev.draw_calls == 2, "lit sprite batch: an exact matrix with negative Z scale reverses the normal");
        t1->local_scale = {1, 1, 1};
        t1->mark_transform_changed();
        set_sprite_extended_batch_for_test(-1);

        auto* cookie_tex = new Texture2D();
        cookie_tex->reinitialize(2, 2, false, 0xffffffffu);
        {
            struct Reflected final : gfx::Program {
                bool reads_texture_slot(int slot) const override { return slot == 3; }
            } reflected;
            gfx::Texture fallback;
            LightBlock block{};
            block.tex0 = &fallback;
            block.pending_cookie = cookie_tex->instance_id;
            expect(block.texture0(&reflected, 2) == &fallback && !cookie_tex->tex && block.pending_cookie,
                   "an unused light slot leaves the cookie cold for later passes");
            gfx::Texture* actual = block.texture0(&reflected, 3);
            expect(actual && actual == cookie_tex->tex.get() && !block.pending_cookie,
                   "a later pass reading the light slot uploads the cookie");
            gfx::Program unknown;
            block.tex0 = &fallback;
            block.pending_cookie = cookie_tex->instance_id;
            expect(block.texture0(&unknown, 2) == actual && !block.pending_cookie,
                   "a backend without sampler reflection assumes the cookie is needed");
            block.tex0 = &fallback;
            auto* expired = new Texture2D();
            block.pending_cookie = expired->instance_id;
            delete expired;
            expect(block.texture0(&reflected, 3) == &fallback && !block.pending_cookie,
                   "a cookie destroyed before its first reader uses the fallback");
        }
        pt->type = Light::Spot;
        pt->spot_angle = 90.0f;
        pt->range = 10.0f;
        pt->cookie_id = cookie_tex->instance_id;
        note_light_changed();
        begin_camera_lighting();
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 7);
        expect(dev.draw_calls == 4, "lit sprite batch: custom spot cookie (add_count > 0) breaks batch (2 base + 2 add)");

        pt->type = Light::Point;
        pt->cookie_id = 0;
        pt->range = 6.0f;
        note_light_changed();
        begin_camera_lighting();
        g1->set_active_self(false);
        sr0->set_shared_material(0, mat_novl);
        sr0->edit_property_block().set_float(property_id("_ExtraOverride"), 1.0f);
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 8);
        expect(dev.draw_calls == 2,
               "draw_pass_lit: shader without VERTEXLIGHT_ON keeps ForwardAdd pass (1 base + 1 add)");

        // A large plain sprite under a long-range spot. The volume covers the viewport but the cone
        // intersects only a small part of its plane. Exercise the actual pass selection and blend masks.
        set_active_target(nullptr);
        set_render_matrices(camera_world_to_camera(cam), Matrix4::ortho(-10, 10, -6, 6, 0.1f, 100),
                            Matrix4::identity());
        pt->type = Light::Spot;
        pt->spot_angle = 60;
        pt->range = 80;
        note_light_changed();
        begin_camera_lighting();
        auto& passes = sh_diff->data->subshaders[0].passes;
        auto& add = passes[1];
        add.state.dst.value = add.state.dst_alpha.value = 1;
        add.state.zwrite.value = 0;
        auto& vs = add.vs.variants[1];
        auto& ps = add.ps.variants[1];
        for (auto* v : {&passes[0].vs.variants[0], &vs}) {
            v->layout.constants.push_back({"unity_ObjectToWorld"});
            v->layout.constants.push_back({"unity_MatrixVP"});
        }
        vs.layout.constants.push_back({"unity_WorldToLight"});
        auto& base_vs = passes[0].vs.variants[0];
        auto& base_ps = passes[0].ps.variants[0];
        base_ps.layout.textures.push_back({"_MainTex", 0, 0});
        // The spot pass can use a different sampler register for the same sprite texture.
        ps.textures.push_back({property_id("_MainTex"), "_MainTex", 0, 2});
        ps.textures.push_back({property_id("_LightTexture0"), "_LightTexture0", 1, 0});
        ps.layout.textures.push_back({"_MainTex", 0, 2});
        ps.layout.textures.push_back({"_LightTexture0", 1, 0});
        t0->local_scale = {8, 5, 1};
        t0->mark_transform_changed();
        LightTarget target{sr0};
        ScopedLightTarget active(&target);
        gfx::DrawCall draw;
        draw.index_count = 6;
        auto run = [&]() {
            mat_diff->pass_cache_.reset();
            dev.draw_calls = 0;
            dev.replay_requests = 0;
            submit_plain_sprite_draw(mat_diff, tex, Matrix4::trs({-1, 0, 0}, {0, 0, 0, 1}, {8, 5, 1}), draw);
        };
        auto original = [&]() {
            run();
            return dev.draw_calls == 2 && dev.programs[1] == ps.program.get() && !dev.states[1].scissor;
        };
        expect(original() && !dev.replay_requests, "sprite spot: disabled by default on PC");
        {
            struct SpotProgram final : gfx::Program {
                bool sample = false;
                bool reads_texture_slot(int slot) const override { return slot == 0 || (sample && slot == 1); }
            };
            auto saved = ps.program;
            auto reflected = std::make_shared<SpotProgram>();
            reflected->stage = gfx::Stage::Fragment;
            ps.program = reflected;
            Texture2D scene_cookie;
            scene_cookie.reinitialize(2, 2, false, 0xffffffffu);
            auto& settings = active_render_settings();
            settings.spot_cookie_id = settings.default_spot_cookie_id = scene_cookie.instance_id;
            settings.changed();
            begin_camera_lighting();
            const bool defer = env_switch("RADICAL_DEFER_SPOT_COOKIE", false);
            expect(original() && bool(scene_cookie.tex) == !defer,
                   "sprite spot: only the deferred analytic pass leaves the default cookie cold");
            reflected->sample = true;
            dev.spot_texture = nullptr;
            expect(original() && scene_cookie.tex && dev.spot_texture == scene_cookie.tex.get(),
                   "sprite spot: a subsequent sampler in the same camera binds the real default cookie");
            settings.spot_cookie_id = settings.default_spot_cookie_id = 0;
            settings.changed();
            begin_camera_lighting();
            ps.program = saved;
        }
        set_sprite_spot_scissor_for_test(1);
        run();
        expect(dev.replay_requests == 1 && dev.draw_calls == 3 && dev.programs[1] == dev.programs[0] &&
                   dev.states[1].blend.write_mask == 1 && dev.states[1].blend.dst_alpha == 1 &&
                   !dev.states[1].scissor && dev.programs[2] == ps.program.get() && dev.states[2].blend.write_mask == 14 &&
                   dev.states[2].scissor,
               "sprite spot: missing program falls back to full base replay and scissored RGB");
        auto replay = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
        dev.replay = replay.get();
        auto split = [&]() {
            run();
            return dev.replay_requests == 1 && dev.draw_calls == 3 && dev.vertices[1] == dev.vertices[0] &&
                   dev.programs[1] == replay.get() && dev.states[1].blend.write_mask == 1 && !dev.states[1].scissor &&
                   dev.vertices[2] == vs.program.get() && dev.programs[2] == ps.program.get() &&
                   dev.states[2].blend.write_mask == 14 && dev.states[2].scissor;
        };
        expect(split(), "sprite spot: dedicated fragment replaces only the alpha replay");

        // Shorten the range so the device already has a nontrivial ForwardAdd volume scissor.
        auto set_range = [&](float range) {
            pt->range = range;
            note_light_changed();
            begin_camera_lighting();
        };
        auto equal_clip = [](const gfx::Viewport& a, const gfx::Viewport& b) {
            return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
        };
        set_range(8);
        set_sprite_spot_scissor_for_test(0);
        run();
        const auto volume = dev.clips[1];
        expect(dev.draw_calls == 2 && dev.states[1].scissor && volume.x > 0 && volume.y > 0,
               "sprite volume: original ForwardAdd is clipped");
        set_sprite_spot_scissor_for_test(1);
        run();
        const auto rgb = dev.clips[2];
        expect(dev.draw_calls == 3 && dev.states[1].scissor && equal_clip(dev.clips[1], volume) &&
                   dev.states[1].blend.write_mask == 1 && dev.programs[1] == replay.get() &&
                   dev.states[2].scissor && dev.states[2].blend.write_mask == 14 &&
                   rgb.x > volume.x && rgb.y > volume.y && rgb.x + rgb.width < volume.x + volume.width &&
                   rgb.y + rgb.height < volume.y + volume.height && equal_clip(dev.current_clip, volume),
               "sprite volume: replay keeps the original clip, RGB narrows it and restores it");
        dev.opaque = true;
        run();
        expect(dev.draw_calls == 2 && !dev.replay_requests &&
                   dev.programs[1] == ps.program.get() && dev.states[1].scissor && dev.states[1].blend.write_mask == 15 &&
                   equal_clip(dev.clips[1], rgb) && equal_clip(dev.current_clip, volume),
               "opaque sprite: clipped full-mask add restores the original volume");
        expect(equal_clip(dev.queried, {0, 0, 960, 544}), "opaque sprite: check the device viewport");
        auto* offscreen = new RenderTexture();
        offscreen->width = 960;
        offscreen->height = 544;
        set_active_target(offscreen);
        dev.queried = {};
        run();
        expect(equal_clip(dev.queried, {0, 0, 960, 544}) && !dev.replay_requests && dev.draw_calls == 2 &&
                   dev.states[1].scissor && dev.states[1].front_ccw && dev.states[1].blend.write_mask == 15,
               "opaque sprite: opaque render target skips alpha replay and checks its viewport");
        dev.opaque = false;
        dev.queried = {};
        run();
        expect(equal_clip(dev.queried, {0, 0, 960, 544}) && dev.replay_requests == 1 && dev.draw_calls == 3,
               "opaque sprite: non-opaque render target keeps the alpha replay");
        set_active_target(nullptr);
        retire_object(offscreen);
        // A dimmer, broad spot follows the split in the same ForwardAdd loop.
        auto* wide_go = new GameObject();
        auto* wide_tr = new Transform();
        wide_tr->local_position = l_tr->local_position;
        wide_go->add_component(wide_tr);
        auto* wide_spot = new Light();
        wide_spot->type = Light::Spot;
        wide_spot->range = 80;
        wide_spot->spot_angle = 136;
        wide_spot->intensity = 0.1f;
        wide_go->add_component(wide_spot);
        note_light_changed();
        begin_camera_lighting();
        run();
        expect(dev.draw_calls == 4 && dev.replay_requests == 1 && equal_clip(dev.clips[1], volume) &&
                   equal_clip(dev.clips[2], rgb) && dev.states[2].scissor && !dev.states[3].scissor &&
                   dev.states[3].blend.write_mask == 15 && dev.programs[3] == ps.program.get(),
               "sprite volume: the next light draws without the prior scissor or channel mask");
        dev.opaque = true;
        run();
        expect(dev.draw_calls == 3 && !dev.replay_requests && equal_clip(dev.clips[1], rgb) &&
                   dev.states[1].scissor && dev.states[2].scissor && dev.states[2].blend.write_mask == 15 &&
                   dev.clips[2].x < rgb.x && dev.clips[2].y < rgb.y &&
                   dev.clips[2].x + dev.clips[2].width > rgb.x + rgb.width &&
                   dev.clips[2].y + dev.clips[2].height > rgb.y + rgb.height,
               "opaque sprite: the second light independently expands the clip");
        dev.split_scene = true;
        run();
        expect(dev.draw_calls == 3 && !dev.replay_requests && dev.states[1].scissor && !dev.states[2].scissor &&
                   dev.states[2].blend.write_mask == 15,
               "opaque sprite: a scene split revokes the proof before the next light");
        wide_spot->spot_angle = 60;
        wide_spot->range = 8;
        note_light_changed();
        begin_camera_lighting();
        run();
        expect(dev.draw_calls == 4 && dev.replay_requests == 1 && dev.states[1].blend.write_mask == 15 &&
                   dev.states[2].blend.write_mask == 1 && dev.states[3].blend.write_mask == 14 &&
                   equal_clip(dev.clips[2], volume) && equal_clip(dev.clips[3], rgb),
               "opaque sprite: a second narrow cone resumes alpha replay after a scene split");
        dev.split_scene = false;
        wide_spot->range = 80;
        wide_spot->spot_angle = 170;
        note_light_changed();
        begin_camera_lighting();
        run();
        expect(dev.draw_calls == 3 && !dev.replay_requests && dev.states[1].scissor && !dev.states[2].scissor &&
                   dev.states[2].blend.write_mask == 15,
               "opaque sprite: a full cone does not inherit the previous clip");
        dev.spacing = 16;
        run();
        expect(!dev.grid_requests && dev.draw_calls == 3, "sprite grid skips small light sets");
        auto* third = new Light();
        third->type = Light::Spot;
        third->range = 80;
        third->spot_angle = 136;
        wide_go->add_component(third);
        note_light_changed();
        begin_camera_lighting();
        run();
        expect(dev.grid_requests == 1 && dev.draw_calls == 4, "missing grid shader preserves all three passes");
        dev.grid_program = replay.get();
        run();
        expect(dev.grid_requests == 2 && dev.draw_calls == 4, "busy grid upload preserves all three passes");
        dev.upload = true;
        run();
        expect(dev.draw_calls == 2 && dev.programs[1] == dev.grid_program && dev.vertices[1] == dev.vertices[0] &&
                   !dev.replay_requests && !dev.states[1].scissor, "one grid replaces three additive lights");
        dev.spacing = 24;
        run();
        expect(dev.draw_calls == 2 && dev.programs[1] == dev.grid_program, "coarser grid preserves the sprite draw");
        base_ps.layout.textures.push_back({"_Other", 15, 15});
        dev.grid_requests = 0;
        run();
        expect(!dev.grid_requests && dev.draw_calls == 4, "sprite grid respects existing texture bindings");
        base_ps.layout.textures.pop_back();
        dev.opaque = false;
        dev.grid_requests = 0;
        run();
        expect(!dev.grid_requests && dev.draw_calls >= 4, "sprite grid requires an opaque destination");
        // Offscreen RenderTexture (into_texture=true): opaque RT supports both light grid and opaque spotlight scissor.
        auto* rt = new RenderTexture();
        rt->width = 960;
        rt->height = 544;
        set_active_target(rt);
        set_render_matrices(camera_world_to_camera(cam), Matrix4::ortho(-10, 10, -6, 6, 0.1f, 100),
                            Matrix4::identity());
        dev.opaque = false;
        dev.grid_requests = 0;
        run();
        expect(!dev.grid_requests && dev.draw_calls >= 4,
               "into_texture sprite grid requires an opaque destination");
        dev.opaque = true;
        dev.grid_requests = 0;
        run();
        expect(dev.draw_calls == 2 && dev.programs[1] == dev.grid_program && dev.vertices[1] == dev.vertices[0] &&
                   dev.states[1].front_ccw && !dev.replay_requests && !dev.states[1].scissor,
               "into_texture: opaque RT uses sprite light grid with front_ccw");
        // Fused single-pass sprite-grid-base collapses ForwardBase + 3 additive lights into 1 draw call.
        {
            const auto saved_base_consts = base_ps.layout.constants;
            const auto saved_base_cbs = base_ps.cbs;
            const auto saved_src = passes[0].state.src.value;
            const auto saved_dst = passes[0].state.dst.value;
            const auto saved_src_a = passes[0].state.src_alpha.value;
            const auto saved_dst_a = passes[0].state.dst_alpha.value;
            const auto saved_zw = passes[0].state.zwrite.value;
            passes[0].state.src.value = 1;
            passes[0].state.dst.value = 10;
            passes[0].state.src_alpha.value = 1;
            passes[0].state.dst_alpha.value = 10;
            passes[0].state.zwrite.value = 0;
            // Match actual CB0 layout: _LightColor0 at 144, _WorldSpaceLightPos0 at 160.
            {
                CBParam lp;
                lp.prop = property_id("_WorldSpaceLightPos0");
                lp.name = "_WorldSpaceLightPos0";
                lp.offset = 160;
                lp.rows = 4;
                lp.columns = 1;
                base_ps.cbs[0].params.push_back(lp);
                base_ps.param_meta_ready = false;
            }
            base_ps.layout.constants.push_back({"_LightColor0", 0, 144, 16});
            base_ps.layout.constants.push_back({"_WorldSpaceLightPos0", 0, 160, 16});
            auto fused_prog = std::make_unique<gfx::Program>();
            dev.grid_base_program = fused_prog.get();

            // Helper to compute fresh reference SpriteLightGrid for current state and world matrix.
            auto compute_ref = [&](const Matrix4& world, const Matrix4& proj, bool into_tex,
                                   const gfx::Viewport& vp_ref, SpriteLightGrid& ref_out) {
                const Matrix4 view = camera_world_to_camera(cam);
                const Matrix4 cam_vp = gpu_projection(proj, into_tex) * view;
                SpriteSpotPlane pl{};
                if (!sprite_spot_plane(*sr0, world, cam_vp, vp_ref, 960, 544, pl, SpritePlaneLimit::QuadGrid))
                    return false;
                const ObjectLights& ol_ref = object_lights(OnePassLightMode::Off);
                return ref_out.compute(pl, cam_vp, vp_ref, ol_ref, dev.spacing);
            };

            // Add an active directional light to verify uploaded _LightColor0 and _WorldSpaceLightPos0 in CB0.
            auto* dir_go = new GameObject();
            auto* dir_tr = new Transform();
            dir_go->add_component(dir_tr);
            auto* dir_light = new Light();
            dir_light->type = Light::Directional;
            dir_light->color = {0.8f, 0.4f, 0.2f, 1.0f};
            dir_light->intensity = 1.0f;
            dir_go->add_component(dir_light);
            note_light_changed();
            begin_camera_lighting();

            dev.grid_base_requests = 0;
            dev.grid_requests = 0;
            dev.last_frag_cb0.clear();
            dev.last_grid_bytes.clear();
            dev.decode = {};
            run();
            expect(dev.draw_calls == 1 && dev.grid_base_requests == 1 && !dev.grid_requests &&
                       dev.programs[0] == fused_prog.get() && dev.states[0].front_ccw &&
                       dev.states[0].blend.src == 1 && dev.states[0].blend.dst == 10 && !dev.states[0].scissor,
                   "fused sprite-grid-base replaces base + 3 additive lights with 1 draw on opaque RT");
            if (dev.last_frag_cb0.size() >= 176) {
                const ObjectLights& ol_base = object_lights(OnePassLightMode::Off);
                float lc[4]{}, lp[4]{};
                std::memcpy(lc, dev.last_frag_cb0.data() + 144, 16);
                std::memcpy(lp, dev.last_frag_cb0.data() + 160, 16);
                expect(ol_base.base && ol_base.base->light_color[0] > 0.5f &&
                           near(lc[0], ol_base.base->light_color[0], 1e-5f) &&
                           near(lc[1], ol_base.base->light_color[1], 1e-5f) &&
                           near(lc[2], ol_base.base->light_color[2], 1e-5f) &&
                           near(lp[0], ol_base.base->light_pos[0], 1e-5f) &&
                           near(lp[1], ol_base.base->light_pos[1], 1e-5f) &&
                           near(lp[2], ol_base.base->light_pos[2], 1e-5f) &&
                           near(lp[3], ol_base.base->light_pos[3], 1e-5f),
                       "fused sprite-grid-base uploads base _LightColor0 and _WorldSpaceLightPos0 at CB0 offsets 144/160");
            } else {
                expect(false, "fused sprite-grid-base uploaded fragment CB0");
            }
            {
                SpriteLightGrid ref;
                const Matrix4 world0 = Matrix4::trs({-1, 0, 0}, {0, 0, 0, 1}, {8, 5, 1});
                const Matrix4 proj0 = Matrix4::ortho(-10, 10, -6, 6, 0.1f, 100);
                const bool ok_ref = compute_ref(world0, proj0, true, {0, 0, 960, 544}, ref);
                expect(ok_ref && dev.last_grid_w == ref.w && dev.last_grid_h == ref.h &&
                           dev.last_grid_bytes == ref.bytes,
                       "fused sprite-grid-base uploaded grid bytes match fresh SpriteLightGrid::compute");
                float exp_clip[4]{};
                ref.clip_st({0, 0, 960, 544}, exp_clip);
                expect(near(dev.decode.x, exp_clip[0], 1e-6f) && near(dev.decode.y, exp_clip[1], 1e-6f) &&
                           near(dev.decode.z, exp_clip[2], 1e-6f) && near(dev.decode.w, exp_clip[3], 1e-6f),
                       "fused sprite-grid-base uploads exact clip-space _GridST UV transform");
                // Verify clip_st matches GXM WPOS transform across non-zero viewport origins and grid offsets.
                SpriteLightGrid g;
                g.x = 48;
                g.y = 72;
                g.w = 22;
                g.h = 15;
                g.step = 24;
                const gfx::Viewport vp_sub{16, 20, 800, 480};
                float cst[4]{};
                g.clip_st(vp_sub, cst);
                const float hw = float(vp_sub.width) * 0.5f, hh = float(vp_sub.height) * 0.5f;
                const float sx = 1.f / (g.w * g.step), sy = 1.f / (g.h * g.step);
                const float tx = (.5f - float(g.x) / g.step) / g.w, ty = (.5f - float(g.y) / g.step) / g.h;
                bool clip_ok = true;
                for (float cx : {-1.f, -0.35f, 0.f, 0.72f, 1.f}) {
                    for (float cy : {-1.f, -0.5f, 0.f, 0.4f, 1.f}) {
                        const float px = cx * hw + (float(vp_sub.x) + hw);
                        const float py = -cy * hh + (float(vp_sub.y) + hh);
                        const float ref_u = px * sx + tx, ref_v = py * sy + ty;
                        const float got_u = cx * cst[0] + cst[2], got_v = cy * cst[1] + cst[3];
                        if (!near(got_u, ref_u, 1e-6f) || !near(got_v, ref_v, 1e-6f)) clip_ok = false;
                    }
                }
                expect(clip_ok, "SpriteLightGrid::clip_st matches WPOS grid UV across clip space and sub-viewports");
            }

            // Missing fused program falls back cleanly to 2-pass sprite-grid.
            dev.grid_base_program = nullptr;
            dev.grid_base_requests = 0;
            dev.grid_requests = 0;
            run();
            expect(dev.draw_calls == 2 && dev.grid_base_requests == 1 && dev.grid_requests == 1 &&
                       dev.programs[1] == dev.grid_program,
                   "fused sprite-grid-base falls back to 2-pass grid when fused program is unavailable");
            dev.grid_base_program = fused_prog.get();

            // Failed grid texture upload falls back cleanly without drawing fused.
            dev.upload = false;
            dev.grid_base_requests = 0;
            dev.grid_requests = 0;
            run();
            expect(dev.draw_calls == 4 && dev.grid_base_requests == 1 && dev.grid_requests == 1,
                   "fused sprite-grid-base falls back cleanly when grid texture upload fails");
            dev.upload = true;

            // Overlapping 2-triangle mesh (folded quad: opposite vertices on same side of shared diagonal)
            // is rejected by fused and falls back to 2-pass sprite-grid.
            {
                Sprite* orig_sp = sr0->sprite;
                auto* folded = new Sprite();
                folded->positions = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0.8f, 0.2f, 0}};
                folded->uvs = {{0, 0}, {1, 0}, {1, 1}, {0.8f, 0.2f}};
                folded->indices = {0, 1, 2, 0, 2, 3};  // v1=(1,0) and v3=(0.8,0.2) both on right side of (0,0)->(1,1)
                folded->bounds_center = {0.5f, 0.5f, 0};
                folded->bounds_extents = {0.5f, 0.5f, 0.01f};
                sr0->sprite = folded;
                dev.grid_base_requests = 0;
                dev.grid_requests = 0;
                run();
                expect(dev.draw_calls == 2 && !dev.grid_base_requests && dev.grid_requests == 1 &&
                           dev.programs[1] == dev.grid_program,
                       "fused sprite-grid-base rejects overlapping 2-triangle quad and falls back to 2-pass grid");
                sr0->sprite = orig_sp;
                retire_object(folded);
            }

            // Pixel snapping can fold a valid unsnapped quad across its diagonal; verify fusion
            // rejects it while still accepting normal axis-aligned pixel-snapped quads.
            {
                Sprite* orig_sp = sr0->sprite;
                const auto saved_vs_kw = base_vs.key.keywords;
                const auto saved_add_kw = vs.key.keywords;
                base_vs.key.keywords.push_back("PIXELSNAP_ON");
                vs.key.keywords.push_back("PIXELSNAP_ON");

                // Normal axis-aligned quad under PIXELSNAP_ON stays fused.
                dev.grid_base_requests = 0;
                dev.grid_requests = 0;
                run();
                expect(dev.draw_calls == 1 && dev.grid_base_requests == 1 && !dev.grid_requests,
                       "fused sprite-grid-base accepts axis-aligned quad under PIXELSNAP_ON");

                // Projected vertices (100.49, 99.51), (500, 100), (500.49, 299.51), (300, 199.4)
                // pass the unsnapped opposite-side check but fold after pixel rounding.
                // Under ortho(-10, 10, -6, 6) into 960x544, ndc_x = (px - 480) / 480 -> world_x = ndc_x * 10,
                // ndc_y = (py - 272) / 272 -> world_y = -ndc_y * 6 (into_texture Y-flip).
                auto px_to_world = [](float px, float py) -> Vector3 {
                    return {((px - 480.0f) / 480.0f) * 10.0f, -((py - 272.0f) / 272.0f) * 6.0f, 0.0f};
                };
                auto* snap_fold = new Sprite();
                snap_fold->positions = {px_to_world(100.49f, 99.51f), px_to_world(500.0f, 100.0f),
                                        px_to_world(500.49f, 299.51f), px_to_world(300.0f, 199.4f)};
                snap_fold->uvs = {{0, 0}, {1, 0}, {1, 1}, {0.5f, 0.5f}};
                snap_fold->indices = {0, 1, 2, 0, 2, 3};
                snap_fold->bounds_center = {0, 0, 0};
                snap_fold->bounds_extents = {10, 6, 0.01f};
                sr0->sprite = snap_fold;
                mat_diff->pass_cache_.reset();
                dev.draw_calls = 0;
                dev.grid_base_requests = 0;
                dev.grid_requests = 0;
                submit_plain_sprite_draw(mat_diff, tex, Matrix4::identity(), draw);
                expect(dev.draw_calls == 2 && !dev.grid_base_requests && dev.grid_requests == 1 &&
                           dev.programs[1] == dev.grid_program,
                       "fused sprite-grid-base rejects quad that folds under PIXELSNAP_ON rounding");

                // Centered pixel coordinates (-200,5), (200,-195), (200,55), (-181,7.5):
                // CPU double round(7.5)->8 gives cross product +250, while GPU float32 round->7 gives -150 (folded).
                auto centered_to_world = [](float cx, float cy) -> Vector3 {
                    return {(cx / 480.0f) * 10.0f, -(cy / 272.0f) * 6.0f, 0.0f};
                };
                snap_fold->positions = {centered_to_world(-200.0f, 5.0f), centered_to_world(200.0f, -195.0f),
                                        centered_to_world(200.0f, 55.0f), centered_to_world(-181.0f, 7.5f)};
                mat_diff->pass_cache_.reset();
                dev.draw_calls = 0;
                dev.grid_base_requests = 0;
                dev.grid_requests = 0;
                submit_plain_sprite_draw(mat_diff, tex, Matrix4::identity(), draw);
                expect(dev.draw_calls == 2 && !dev.grid_base_requests && dev.grid_requests == 1 &&
                           dev.programs[1] == dev.grid_program,
                       "fused sprite-grid-base rejects quad vulnerable to +/-1 px CPU/GPU PIXELSNAP_ON disagreement");

                sr0->sprite = orig_sp;
                retire_object(snap_fold);
                base_vs.key.keywords = saved_vs_kw;
                vs.key.keywords = saved_add_kw;
            }

            // CPU SpriteLightGrid cache regressions: nested footprint reuse, light mutation,
            // camera target flip, projection/viewport change, Z plane change, and >8-slot eviction.
            {
                const Matrix4 proj0 = Matrix4::ortho(-10, 10, -6, 6, 0.1f, 100);
                // Seed cache with the full {8, 5, 1} sprite first.
                run();
                // 1) Nested smaller footprint at same Z reuses the larger cached grid (wider lattice covering sub-rect).
                const int prev_w = dev.last_grid_w, prev_h = dev.last_grid_h;
                const auto prev_bytes = dev.last_grid_bytes;
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, Matrix4::trs({-1, 0, 0}, {0, 0, 0, 1}, {4, 2.5f, 1}), draw);
                expect(dev.draw_calls == 1 && dev.last_grid_w == prev_w && dev.last_grid_h == prev_h &&
                           dev.last_grid_bytes == prev_bytes,
                       "light grid cache: nested smaller footprint reuses larger cached grid");

                // 2) Light mutation invalidates cache and matches fresh computation.
                const float saved_int = wide_spot->intensity;
                wide_spot->intensity = 0.85f;
                note_light_changed();
                begin_camera_lighting();
                run();
                SpriteLightGrid ref_mut;
                const Matrix4 world0 = Matrix4::trs({-1, 0, 0}, {0, 0, 0, 1}, {8, 5, 1});
                expect(compute_ref(world0, proj0, true, {0, 0, 960, 544}, ref_mut) &&
                           dev.last_grid_bytes == ref_mut.bytes && dev.last_grid_bytes != prev_bytes,
                       "light grid cache: light mutation recomputes grid matching fresh computation");
                wide_spot->intensity = saved_int;
                note_light_changed();
                begin_camera_lighting();

                // 3) Camera flip (offscreen RT -> backbuffer) invalidates cache and matches fresh computation.
                set_active_target(nullptr);
                set_render_matrices(camera_world_to_camera(cam), proj0, Matrix4::identity());
                run();
                SpriteLightGrid ref_bb;
                expect(compute_ref(world0, proj0, false, {0, 0, 960, 544}, ref_bb) &&
                           dev.last_grid_w == ref_bb.w && dev.last_grid_h == ref_bb.h &&
                           dev.last_grid_bytes == ref_bb.bytes,
                       "light grid cache: camera target flip recomputes grid matching fresh computation");
                set_active_target(rt);

                // 4) Projection / viewport change invalidates cache and matches fresh computation.
                const Matrix4 proj_wide = Matrix4::ortho(-14, 14, -8, 8, 0.1f, 100);
                set_render_matrices(camera_world_to_camera(cam), proj_wide, Matrix4::identity());
                run();
                SpriteLightGrid ref_proj;
                expect(compute_ref(world0, proj_wide, true, {0, 0, 960, 544}, ref_proj) &&
                           dev.last_grid_w == ref_proj.w && dev.last_grid_h == ref_proj.h &&
                           dev.last_grid_bytes == ref_proj.bytes,
                       "light grid cache: projection change recomputes grid matching fresh computation");
                set_render_matrices(camera_world_to_camera(cam), proj0, Matrix4::identity());

                // 5) Z plane change and observable 8-slot LRU eviction:
                // Seed 8 distinct Z planes (z = 1..8) with large {8, 5, 1} footprints, refresh z=1
                // so z=2 becomes the LRU entry, then insert z=9 to evict z=2 while retaining z=1.
                bool z_evict_ok = true;
                int large_w = 0, large_h = 0;
                for (int zi = 1; zi <= 8; ++zi) {
                    const float z = 0.5f * float(zi);
                    t0->local_position.z = z;
                    t0->mark_transform_changed();
                    const Matrix4 wz = Matrix4::trs({-1, 0, z}, {0, 0, 0, 1}, {8, 5, 1});
                    dev.draw_calls = 0;
                    submit_plain_sprite_draw(mat_diff, tex, wz, draw);
                    SpriteLightGrid ref_z;
                    if (!compute_ref(wz, proj0, true, {0, 0, 960, 544}, ref_z) ||
                        dev.last_grid_bytes != ref_z.bytes) {
                        z_evict_ok = false;
                        break;
                    }
                    if (zi == 1) {
                        large_w = dev.last_grid_w;
                        large_h = dev.last_grid_h;
                    }
                }
                // Refresh z=0.5 (slot 1) so z=1.0 (slot 2) is now the LRU victim.
                t0->local_position.z = 0.5f;
                t0->mark_transform_changed();
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, Matrix4::trs({-1, 0, 0.5f}, {0, 0, 0, 1}, {8, 5, 1}), draw);
                // Insert 9th distinct Z plane (z=4.5) to evict z=1.0 while keeping z=0.5.
                t0->local_position.z = 4.5f;
                t0->mark_transform_changed();
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, Matrix4::trs({-1, 0, 4.5f}, {0, 0, 0, 1}, {8, 5, 1}), draw);
                // Probe nested small footprint at retained z=0.5: must reuse the cached large dimensions.
                t0->local_position.z = 0.5f;
                t0->mark_transform_changed();
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, Matrix4::trs({-1, 0, 0.5f}, {0, 0, 0, 1}, {4, 2.5f, 1}), draw);
                const bool kept_lru_refreshed = (dev.last_grid_w == large_w && dev.last_grid_h == large_h);
                // Probe nested small footprint at evicted z=1.0: must recompute strictly smaller dimensions.
                t0->local_position.z = 1.0f;
                t0->mark_transform_changed();
                const Matrix4 w_evicted_small = Matrix4::trs({-1, 0, 1.0f}, {0, 0, 0, 1}, {4, 2.5f, 1});
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, w_evicted_small, draw);
                SpriteLightGrid ref_small;
                const bool evicted_recomputed =
                    compute_ref(w_evicted_small, proj0, true, {0, 0, 960, 544}, ref_small) &&
                    dev.last_grid_w == ref_small.w && dev.last_grid_h == ref_small.h &&
                    (dev.last_grid_w < large_w || dev.last_grid_h < large_h) &&
                    dev.last_grid_bytes == ref_small.bytes;
                t0->local_position.z = 0.0f;
                t0->mark_transform_changed();
                expect(z_evict_ok && kept_lru_refreshed && evicted_recomputed,
                       "light grid cache: Z changes and observable 8-slot LRU eviction match fresh computation");

                // 6) Disjoint sprites on the same Z plane expand the cached grid to the full viewport on the
                // second disjoint draw so a third disjoint sprite on that Z plane reuses the same full grid.
                t0->local_position.z = 2.25f;
                t0->mark_transform_changed();
                const Matrix4 w_left = Matrix4::trs({-5.0f, 0.0f, 2.25f}, {0, 0, 0, 1}, {2, 2, 1});
                const Matrix4 w_mid = Matrix4::trs({0.0f, 0.0f, 2.25f}, {0, 0, 0, 1}, {2, 2, 1});
                const Matrix4 w_right = Matrix4::trs({4.5f, 0.0f, 2.25f}, {0, 0, 0, 1}, {2, 2, 1});
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, w_left, draw);
                const int w1 = dev.last_grid_w, h1 = dev.last_grid_h;
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, w_mid, draw);
                const int w2 = dev.last_grid_w, h2 = dev.last_grid_h;
                const auto bytes2 = dev.last_grid_bytes;
                dev.draw_calls = 0;
                submit_plain_sprite_draw(mat_diff, tex, w_right, draw);
                expect(w2 > w1 && h2 > h1 && dev.last_grid_w == w2 && dev.last_grid_h == h2 &&
                           dev.last_grid_bytes == bytes2,
                       "light grid cache: disjoint sprites on same Z expand to full viewport and reuse it");
                t0->local_position.z = 0.0f;
                t0->mark_transform_changed();

                // 7) layer_shared_grid_lights shares all local lights for the layer when none were demoted,
                // and preserves the per-object list when a local light was demoted to vertex/SH.
                {
                    ObjectLights ol = object_lights();
                    ObjectLights shared;
                    const bool ok_shared = layer_shared_grid_lights(ol, shared);
                    expect(ok_shared && shared.add_count >= 1,
                           "layer_shared_grid_lights collects all local lights for layer when none demoted");
                    ol.has_demoted_local = true;
                    expect(!layer_shared_grid_lights(ol, shared),
                           "layer_shared_grid_lights declines sharing when a local light was demoted");
                }

                // 7b) Viewport- and plane-Z-culled layer_shared_grid_lights excludes offscreen and behind-plane
                // lights so moving offscreen spotlights keep shared_sig_hash and cached grids stable.
                {
                    const int32_t plc_prev = pixel_light_count();
                    set_pixel_light_count(8);
                    const Matrix4 vp0 = gpu_projection(proj0, true) * camera_world_to_camera(cam);
                    const gfx::Viewport view0{0, 0, 960, 544};
                    auto* off_go = new GameObject();
                    auto* off_tr = new Transform();
                    off_tr->local_position = {80.0f, 0.0f, -5.0f};
                    off_go->add_component(off_tr);
                    auto* off_spot = new Light();
                    off_spot->type = Light::Spot;
                    off_spot->range = 10.0f;
                    off_spot->spot_angle = 45.0f;
                    off_spot->intensity = 2.0f;
                    off_go->add_component(off_spot);

                    auto* back_go = new GameObject();
                    auto* back_tr = new Transform();
                    back_tr->local_position = {0.0f, 0.0f, 2.0f};  // behind plane z=0
                    back_go->add_component(back_tr);
                    auto* back_pt = new Light();
                    back_pt->type = Light::Point;
                    back_pt->range = 10.0f;
                    back_pt->intensity = 2.0f;
                    back_go->add_component(back_pt);

                    note_light_changed();
                    begin_camera_lighting();
                    const ObjectLights ol = object_lights();
                    ObjectLights full_shared{}, culled_a{}, culled_b{};
                    uint64_t hash_a = 0, hash_b = 0;
                    const bool ok_full = layer_shared_grid_lights(ol, full_shared);
                    const bool ok_a = layer_shared_grid_lights(ol, vp0, view0, 0.0f, 24, culled_a, &hash_a);
                    // Rotate the offscreen spotlight and advance lighting epoch: culled set and hash must match.
                    off_tr->local_rotation = {0.0f, 0.3826834f, 0.0f, 0.9238795f};
                    off_tr->mark_transform_changed();
                    note_light_changed();
                    begin_camera_lighting();
                    const ObjectLights ol_b = object_lights();
                    const bool ok_b = layer_shared_grid_lights(ol_b, vp0, view0, 0.0f, 24, culled_b, &hash_b);
                    expect(ok_full && ok_a && ok_b && culled_a.add_count < full_shared.add_count &&
                               culled_a.add_count == culled_b.add_count && hash_a != 0 && hash_a == hash_b,
                           "layer_shared_grid_lights viewport+Z culling excludes offscreen/behind-plane lights and keeps hash stable");
                    retire_object(off_spot);
                    retire_object(off_tr);
                    retire_object(off_go);
                    retire_object(back_pt);
                    retire_object(back_tr);
                    retire_object(back_go);
                    flush_graveyard();
                    set_pixel_light_count(plc_prev);
                    note_light_changed();
                    begin_camera_lighting();
                }

                // 7c) Dynamic lights on a multi-sprite Z plane keep small disjoint sprites on tight grids
                // instead of expanding to full viewport, while static lights expand and reuse across frames.
                {
                    const int saved_frame = player::state.frame_count;
                    const float saved_i = wide_spot->intensity;
                    const Matrix4 w_dyn_a = Matrix4::trs({-6.5f, 0.0f, 3.25f}, {0, 0, 0, 1}, {1.8f, 1.8f, 1});
                    const Matrix4 w_dyn_b = Matrix4::trs({6.5f, 0.0f, 3.25f}, {0, 0, 0, 1}, {1.8f, 1.8f, 1});
                    t0->local_position.z = 3.25f;
                    t0->mark_transform_changed();

                    // Frame N: seed z=3.25 with two small disjoint sprites.
                    player::state.frame_count = saved_frame + 100;
                    wide_spot->intensity = saved_i * 0.9f;
                    note_light_changed();
                    begin_camera_lighting();
                    dev.draw_calls = 0;
                    dev.grid_uploads = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_a, draw);
                    dev.draw_calls = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_b, draw);

                    // Frame N+1 (dynamic light changes again): both small sprites stay tight (< full 41x24 at step 24).
                    player::state.frame_count = saved_frame + 101;
                    wide_spot->intensity = saved_i * 0.8f;
                    note_light_changed();
                    begin_camera_lighting();
                    dev.draw_calls = 0;
                    dev.grid_uploads = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_a, draw);
                    const int dyn_w1 = dev.last_grid_w, dyn_h1 = dev.last_grid_h;
                    dev.draw_calls = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_b, draw);
                    const int dyn_w2 = dev.last_grid_w, dyn_h2 = dev.last_grid_h;
                    expect(dev.grid_uploads == 2 && dyn_w1 < 20 && dyn_h1 < 15 && dyn_w2 < 20 && dyn_h2 < 15,
                           "light grid cache: dynamic lights keep small disjoint sprites on tight grids");

                    // Frame N+2 (lights now static): existing tight rects still hit; a new disjoint sprite on z=3.25
                    // promotes to the full-viewport shared grid (41x24) and reuses it across Frame N+3.
                    const Matrix4 w_dyn_c = Matrix4::trs({0.0f, 0.0f, 3.25f}, {0, 0, 0, 1}, {1.8f, 1.8f, 1});
                    const Matrix4 w_dyn_d = Matrix4::trs({0.0f, 2.0f, 3.25f}, {0, 0, 0, 1}, {1.8f, 1.8f, 1});
                    player::state.frame_count = saved_frame + 102;
                    begin_camera_lighting();
                    dev.draw_calls = 0;
                    dev.grid_uploads = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_c, draw);
                    const int st_w1 = dev.last_grid_w, st_h1 = dev.last_grid_h;
                    const auto st_bytes1 = dev.last_grid_bytes;
                    dev.draw_calls = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_d, draw);
                    const int st_w2 = dev.last_grid_w, st_h2 = dev.last_grid_h;
                    player::state.frame_count = saved_frame + 103;
                    begin_camera_lighting();
                    dev.draw_calls = 0;
                    submit_plain_sprite_draw(mat_diff, tex, w_dyn_d, draw);
                    expect(dev.grid_uploads == 3 && st_w1 == 41 && st_h1 == 24 && st_w2 == st_w1 && st_h2 == st_h1 &&
                               dev.last_grid_w == st_w1 && dev.last_grid_h == st_h1 &&
                               dev.last_grid_bytes == st_bytes1,
                           "light grid cache: static lights promote multi-sprite Z plane to full-viewport grid and reuse across frames");

                    wide_spot->intensity = saved_i;
                    player::state.frame_count = saved_frame;
                    t0->local_position.z = 0.0f;
                    t0->mark_transform_changed();
                    note_light_changed();
                    begin_camera_lighting();
                }

                // 8) sprite_spot_plane O(1) planar_bounds_ fast path matches full vertex scan on tight meshes.
                {
                    Sprite tight;
                    tight.positions = {
                        {-1.2f, -0.7f, 0.0f}, {0.1f, -0.3f, 0.0f}, {1.5f, -0.8f, 0.0f},
                        {1.3f, 0.9f, 0.0f},   {-0.4f, 1.1f, 0.0f}, {-1.0f, 0.2f, 0.0f},
                    };
                    tight.indices = {0, 1, 2, 0, 2, 3, 0, 3, 4, 0, 4, 5};
                    tight.recompute_bounds();
                    SpriteRenderer sr_fast;
                    sr_fast.sprite = &tight;
                    SpriteSpotPlane plane_fast, plane_slow;
                    const Matrix4 w_aa = Matrix4::trs({0.5f, -0.25f, 0.0f}, {0, 0, 0, 1}, {2.0f, 1.5f, 1.0f});
                    const Matrix4 vp0 = gpu_projection(proj0, true) * camera_world_to_camera(cam);
                    const bool ok_fast = sprite_spot_plane(sr_fast, w_aa, vp0, {0, 0, 960, 544}, 960, 544, plane_fast,
                                                           SpritePlaneLimit::Grid);
                    tight.planar_bounds_.valid = false;
                    const bool ok_slow = sprite_spot_plane(sr_fast, w_aa, vp0, {0, 0, 960, 544}, 960, 544, plane_slow,
                                                           SpritePlaneLimit::Grid);
                    expect(ok_fast && ok_slow && plane_fast.visible.x == plane_slow.visible.x &&
                               plane_fast.visible.y == plane_slow.visible.y &&
                               plane_fast.visible.width == plane_slow.visible.width &&
                               plane_fast.visible.height == plane_slow.visible.height &&
                               plane_fast.lo.x == plane_slow.lo.x && plane_fast.lo.y == plane_slow.lo.y &&
                               plane_fast.lo.z == plane_slow.lo.z && plane_fast.hi.x == plane_slow.hi.x &&
                               plane_fast.hi.y == plane_slow.hi.y && plane_fast.hi.z == plane_slow.hi.z &&
                               plane_fast.magnitude[0] == plane_slow.magnitude[0] &&
                               plane_fast.magnitude[1] == plane_slow.magnitude[1],
                           "sprite_spot_plane planar_bounds_ fast path matches full vertex scan");
                    tight.positions[3].z = 0.25f;
                    tight.recompute_bounds();
                    expect(!sprite_spot_plane(sr_fast, w_aa, vp0, {0, 0, 960, 544}, 960, 544, plane_fast,
                                              SpritePlaneLimit::Grid),
                           "sprite_spot_plane planar_bounds_ rejects non-planar tight mesh");
                }

                // 9) Cross-frame FrameLights reuse preserves base and add block versions when lights are unchanged;
                // mutating a local light's intensity updates its add block immediately while keeping unaffected base/add blocks stable.
                {
                    begin_camera_lighting();
                    const ObjectLights ol_a = object_lights(OnePassLightMode::Off);
                    const uint64_t ver_a = ol_a.base ? ol_a.base->version : 0;
                    std::vector<uint64_t> add_vers_a(ol_a.add_count);
                    float sum_r_a = 0.0f;
                    for (uint32_t k = 0; k < ol_a.add_count; ++k) {
                        add_vers_a[k] = ol_a.add[k] ? ol_a.add[k]->version : 0;
                        if (ol_a.add[k]) sum_r_a += ol_a.add[k]->light_color[0];
                    }
                    begin_camera_lighting();
                    const ObjectLights ol_b = object_lights(OnePassLightMode::Off);
                    bool same_b = (ver_a != 0 && ol_b.base && ol_b.base->version == ver_a &&
                                   ol_b.add_count == ol_a.add_count);
                    for (uint32_t k = 0; k < ol_b.add_count && same_b; ++k)
                        same_b = (ol_b.add[k] && ol_b.add[k]->version == add_vers_a[k]);
                    expect(same_b,
                           "FrameLights reuse keeps LightBlock versions stable across unchanged camera renders");
                    const float saved_i = wide_spot->intensity;
                    wide_spot->intensity = saved_i * 0.5f;
                    begin_camera_lighting();
                    const ObjectLights ol_c = object_lights(OnePassLightMode::Off);
                    float sum_r_c = 0.0f;
                    uint32_t changed_adds = 0;
                    for (uint32_t k = 0; k < ol_c.add_count; ++k) {
                        if (!ol_c.add[k]) continue;
                        sum_r_c += ol_c.add[k]->light_color[0];
                        if (std::find(add_vers_a.begin(), add_vers_a.end(), ol_c.add[k]->version) == add_vers_a.end())
                            ++changed_adds;
                    }
                    expect(ol_c.base && ol_c.base->version == ver_a && changed_adds == 1 && sum_r_c < sum_r_a,
                           "FrameLights reuse updates mutated local light add block immediately while preserving base and unchanged add blocks");
                    wide_spot->intensity = saved_i;
                    begin_camera_lighting();
                }

                // 10) Matrix4::inverse() general axis-aligned and 2D planar fast paths satisfy M * inv(M) == I.
                {
                    auto check_inv = [&](const Matrix4& m) {
                        const Matrix4 inv = m.inverse();
                        const Matrix4 id = m * inv;
                        for (int r = 0; r < 4; ++r)
                            for (int c = 0; c < 4; ++c)
                                if (!near(id.at(r, c), r == c ? 1.0f : 0.0f, 1e-5f)) return false;
                        return true;
                    };
                    const Matrix4 aa = Matrix4::trs({3.5f, -2.25f, 1.25f}, {0, 0, 0, 1}, {2.5f, -0.5f, 4.0f});
                    const Quaternion qz{0, 0, 0.3826834f, 0.9238795f};  // 45 deg Z
                    const Matrix4 rot2d = Matrix4::trs({-4.0f, 7.5f, -1.5f}, qz, {1.75f, 0.8f, 2.0f});
                    expect(check_inv(aa) && check_inv(rot2d),
                           "Matrix4::inverse fast paths invert general axis-aligned and 2D rotated matrices accurately");
                }
            }

            // Missing _LightColor0 falls back cleanly to 2-pass sprite-grid.
            base_ps.layout.constants = saved_base_consts;
            dev.grid_base_requests = 0;
            dev.grid_requests = 0;
            run();
            expect(dev.draw_calls == 2 && !dev.grid_base_requests && dev.grid_requests == 1 &&
                       dev.programs[1] == dev.grid_program,
                   "fused sprite-grid-base falls back to 2-pass grid when base light uniforms are absent");
            // Non-premultiplied base blend falls back cleanly to 2-pass sprite-grid.
            base_ps.layout.constants.push_back({"_LightColor0", 0, 144, 16});
            base_ps.layout.constants.push_back({"_WorldSpaceLightPos0", 0, 160, 16});
            passes[0].state.src.value = 5;  // SrcAlpha instead of One
            dev.grid_base_requests = 0;
            dev.grid_requests = 0;
            run();
            expect(dev.draw_calls == 2 && !dev.grid_base_requests && dev.grid_requests == 1 &&
                       dev.programs[1] == dev.grid_program,
                   "fused sprite-grid-base falls back to 2-pass grid when base blend is not premultiplied");
            dir_go->set_active_self(false);
            retire_object(dir_go);
            note_light_changed();
            begin_camera_lighting();
            dev.grid_base_program = nullptr;
            base_ps.layout.constants = saved_base_consts;
            base_ps.cbs = saved_base_cbs;
            base_ps.param_meta_ready = false;
            passes[0].state.src.value = saved_src;
            passes[0].state.dst.value = saved_dst;
            passes[0].state.src_alpha.value = saved_src_a;
            passes[0].state.dst_alpha.value = saved_dst_a;
            passes[0].state.zwrite.value = saved_zw;
        }
        dev.spacing = 0;
        wide_go->set_active_self(false);
        note_light_changed();
        begin_camera_lighting();
        run();
        expect(dev.draw_calls == 2 && !dev.replay_requests && dev.states[1].scissor && dev.states[1].front_ccw &&
                   dev.states[1].blend.write_mask == 15,
               "into_texture: opaque RT skips spotlight alpha replay");
        wide_go->set_active_self(true);
        set_active_target(nullptr);
        retire_object(rt);
        set_render_matrices(camera_world_to_camera(cam), Matrix4::ortho(-10, 10, -6, 6, 0.1f, 100),
                            Matrix4::identity());
        dev.opaque = true;
        dev.spacing = 0;
        wide_go->set_active_self(false);
        note_light_changed();
        begin_camera_lighting();
        add.state.col_mask.value = 14;
        run();
        expect(dev.draw_calls == 2 && !dev.replay_requests && dev.states[1].blend.write_mask == 14 &&
                   equal_clip(dev.clips[1], rgb), "opaque sprite: preserve RGB-only mask");
        add.state.col_mask.value = 15;
        ps.program->blend_override = true;
        ps.program->blend = {1, 1, 1, 0, 0, 0, 15};
        run();
        expect(dev.draw_calls == 2 && !dev.replay_requests && equal_clip(dev.clips[1], volume),
               "opaque sprite: an override that replaces alpha keeps the original draw");
        ps.program->blend_override = false;
        dev.opaque = false;
        add.state.col_mask.value = 12;
        run();
        expect(dev.draw_calls == 2 && !dev.replay_requests && dev.states[1].scissor &&
                   dev.states[1].blend.write_mask == 12 && equal_clip(dev.clips[1], rgb) &&
                   equal_clip(dev.current_clip, volume),
               "sprite volume: RGB-only subset restores the original clip");
        add.state.col_mask.value = 15;
        dev.replay = nullptr;
        run();
        expect(dev.draw_calls == 3 && dev.programs[1] == dev.programs[0] && dev.states[1].scissor &&
                   equal_clip(dev.clips[1], volume) && equal_clip(dev.clips[2], rgb) &&
                   equal_clip(dev.current_clip, volume),
               "sprite volume: base fallback replays the same clipped alpha");
        set_range(3.2f);
        run();
        expect(dev.draw_calls == 2 && dev.replay_requests == 1 && dev.states[1].scissor &&
                   dev.programs[1] == ps.program.get() && dev.states[1].blend.write_mask == 15,
               "sprite volume: a wider clip stays unsplit after a failed patch");
        const auto wide_volume = dev.clips[1];
        dev.replay = replay.get();
        run();
        const auto wide_rgb = dev.clips[2];
        expect(dev.draw_calls == 3 && dev.programs[1] == replay.get() && dev.states[1].scissor &&
                   equal_clip(dev.clips[1], wide_volume) && dev.states[2].scissor &&
                   wide_rgb.x >= wide_volume.x && wide_rgb.y >= wide_volume.y &&
                   wide_rgb.x + wide_rgb.width <= wide_volume.x + wide_volume.width &&
                   wide_rgb.y + wide_rgb.height <= wide_volume.y + wide_volume.height &&
                   wide_rgb.width * wide_rgb.height * 2 >= wide_volume.width * wide_volume.height &&
                   !equal_clip(wide_rgb, wide_volume) &&
                   equal_clip(dev.current_clip, wide_volume),
               "sprite volume: a wider clip uses the patched replay");
        add.state.col_mask.value = 14;
        run();
        expect(dev.draw_calls == 2 && !dev.replay_requests && dev.states[1].scissor &&
                   dev.states[1].blend.write_mask == 14 && equal_clip(dev.clips[1], wide_volume),
               "sprite volume: wider RGB-only cone keeps the original volume");
        add.state.col_mask.value = 15;
        set_range(80);
        // The cone hits the sprite at x=0, outside this camera's visible portion of the sprite.
        set_render_matrices(camera_world_to_camera(cam), Matrix4::ortho(3, 23, -6, 6, 0.1f, 100),
                            Matrix4::identity());
        begin_camera_lighting();
        run();
        expect(dev.replay_requests == 1 && dev.draw_calls == 2 && dev.vertices[1] == dev.vertices[0] &&
                   dev.programs[1] == replay.get() && dev.states[1].blend.write_mask == 1 && !dev.states[1].scissor,
               "sprite spot: empty visible cone still adds alpha across the sprite");
        dev.opaque = true;
        run();
        expect(dev.draw_calls == 1 && !dev.replay_requests, "opaque sprite: empty cone needs no add");
        dev.opaque = false;
        set_range(8);
        set_sprite_spot_scissor_for_test(0);
        run();
        const auto shifted_volume = dev.clips[1];
        expect(dev.draw_calls == 2 && dev.states[1].scissor && !equal_clip(shifted_volume, volume),
               "sprite volume: the shifted camera changes the original volume");
        set_sprite_spot_scissor_for_test(1);
        run();
        expect(dev.draw_calls == 2 && dev.states[1].scissor && dev.programs[1] == replay.get() &&
                   dev.states[1].blend.write_mask == 1 && equal_clip(dev.clips[1], shifted_volume) &&
                   equal_clip(dev.current_clip, shifted_volume),
               "sprite volume: offscreen cone still replays alpha inside the volume");
        add.state.col_mask.value = 14;
        dev.current_clip = {};
        run();
        expect(dev.draw_calls == 1 && !dev.replay_requests && equal_clip(dev.current_clip, shifted_volume),
               "sprite volume: an empty RGB-only cone skips the add draw and preserves the volume");
        set_range(80);
        run();
        expect(!dev.replay_requests && dev.draw_calls == 1 && dev.programs[0] == base_ps.program.get(),
               "sprite spot: empty RGB-only cone leaves just the base draw");
        add.state.col_mask.value = 15;
        set_render_matrices(camera_world_to_camera(cam), Matrix4::ortho(-10, 10, -6, 6, 0.1f, 100),
                            Matrix4::identity());
        auto set_angle = [&](float angle) {
            pt->spot_angle = angle;
            note_light_changed();
            begin_camera_lighting();
        };
        set_angle(130);  // About 54% of the visible sprite.
        expect(split(), "sprite spot: a patched replay allows a wider clip");
        dev.replay = nullptr;
        expect(original() && dev.replay_requests == 1, "sprite spot: failed patch keeps the wider draw unsplit");
        dev.replay = replay.get();
        add.state.col_mask.value = 14;
        expect(original() && !dev.replay_requests, "sprite spot: wider clips do not apply to RGB-only draws");
        add.state.col_mask.value = 15;
        set_angle(136);
        expect(original() && !dev.replay_requests, "sprite spot: broad cone never requests a replay");
        set_angle(60);
        add.state.col_mask.value = 12;
        run();
        expect(!dev.replay_requests && dev.draw_calls == 2 && dev.states[1].scissor &&
                   dev.states[1].blend.write_mask == 12,
               "sprite spot: RGB-only subset needs no alpha replay");
        add.state.col_mask.value = 15;
        add.state.dst_alpha.value = 0;
        expect(original(), "sprite spot: incompatible alpha");
        add.state.dst_alpha.value = 1;
        add.state.dst.value = 10;
        expect(original(), "sprite spot: incompatible blend");
        add.state.dst.value = 1;
        add.state.zwrite.value = 1;
        expect(original(), "sprite spot: depth writes");
        add.state.zwrite.value = 0;
        add.state.has_stencil = true;
        add.state.stencil_op.pass.value = 2;
        expect(original(), "sprite spot: stencil");
        add.state.has_stencil = false;
        ps.program->blend_override = true;
        expect(original(), "sprite spot: program blend override");
        ps.program->blend_override = false;
        pt->cookie_id = cookie_tex->instance_id;
        note_light_changed();
        expect(original(), "sprite spot: custom cookie");
        pt->cookie_id = 0;
        note_light_changed();
        vs.key.keywords.emplace_back("PIXELSNAP_ON");
        expect(original(), "sprite spot: pixel snap");
        vs.key.keywords.pop_back();
        ps.key.keywords.emplace_back("ETC1_EXTERNAL_ALPHA");
        expect(original(), "sprite spot: external alpha");
        ps.key.keywords.pop_back();
        vs.layout.constants.push_back({"_MainTex_ST"});
        expect(original(), "sprite spot: different UV transforms");
        vs.layout.constants.pop_back();
        const auto* sd0 = base_ps.cg;
        const auto* sd1 = ps.cg;
        base_vs.cg = base_ps.cg = sd1;
        expect(original(), "sprite spot: base cannot run the add program");
        base_vs.cg = base_ps.cg = sd0;
        vs.cg = ps.cg = sd0;
        expect(original(), "sprite spot: add cannot run the base program");
        vs.cg = ps.cg = sd1;
        ps.key.pass = 0;
        expect(original(), "sprite spot: mismatched stage pass");
        ps.key.pass = 1;
        base_ps.samplers.push_back({0, 0});
        expect(original(), "sprite spot: base inline sampler overrides sprite");
        base_ps.samplers.clear();
        ps.textures[0].sampler_slot = ps.layout.textures[0].sampler_slot = -1;
        expect(original(), "sprite spot: missing explicit sampler");
        ps.textures[0].sampler_slot = ps.layout.textures[0].sampler_slot = 2;
        ps.textures[1].sampler_slot = ps.layout.textures[1].sampler_slot = 2;
        expect(original(), "sprite spot: light aliases sprite sampler");
        ps.textures[1].sampler_slot = ps.layout.textures[1].sampler_slot = 0;
        ps.textures[1].slot = ps.layout.textures[1].slot = 0;
        expect(original(), "sprite spot: light aliases sprite texture");
        ps.textures[1].slot = ps.layout.textures[1].slot = 1;
        ps.layout.textures[0].sampler_slot = 1;
        expect(original(), "sprite spot: reflection disagrees with draw plan");
        ps.layout.textures[0].sampler_slot = 2;
        run();
        expect(dev.draw_calls == 3 && dev.states[2].scissor, "sprite spot: independent sampler registers");
        CgProgram port;
        port.shader = vs.key.shader;
        port.pass = 1;
        port.game = true;
        vs.cg = ps.cg = &port;
        expect(original(), "sprite spot: same-name port override");
        set_sprite_spot_scissor_for_test(-1);

        for (Object* o : std::vector<Object*>{sr0, t0, g0, sr1, t1, g1, pt, l_tr, l_go, cam, cam_tr, cam_go, sp, tex,
                                              third, wide_spot, wide_tr, wide_go, cookie_tex, mat_diff, mat_novl, sh_diff, sh_novl})
            retire_object(o);
        flush_graveyard();
        set_pixel_light_count(saved_plc);
        set_sprite_onepass_lights_for_test(-1);
        set_device_for_test(nullptr);
    }

#ifndef __vita__
    // Forward spot shadow reception must respect Light::rendering_layer_mask (matching scene_collect.cpp),
    // even when excluded and included receivers share identical bounds and cached ObjectLights.
    {
        struct SpotShadowDev final : gfx::Device {
            struct DrawRec {
                gfx::Program* ps = nullptr;
                gfx::Texture* shadow_tex = nullptr;
                uint32_t index_count = 0;
                bool front_ccw = false;
                uint8_t cull = 0;
                bool depth_cube_face = false;
            };
            gfx::Texture* bound_shadow_tex = nullptr;
            bool in_cube_face = false;
            std::vector<DrawRec> draws;

            std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = d;
                return t;
            }
            void update_texture(gfx::Texture*, int, const void*, size_t) override {}
            void generate_mips(gfx::Texture*) override {}
            std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void*,
                                                       gfx::BufferUsage u) override {
                auto b = std::make_unique<gfx::Buffer>();
                b->kind = k;
                b->usage = u;
                b->size = sz;
                return b;
            }
            bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
            bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
            uint64_t insert_fence() override { return 1; }
            bool fence_done(uint64_t) override { return true; }
            std::unique_ptr<gfx::Program> create_program(gfx::Stage st, const void*, size_t,
                                                         const gfx::ProgramLayout*) override {
                auto p = std::make_unique<gfx::Program>();
                p->stage = st;
                return p;
            }
            void set_render_target(gfx::Texture*, gfx::Texture*) override { in_cube_face = false; }
            std::unique_ptr<gfx::Texture> create_depth_cube(int size) override {
                auto t = std::make_unique<gfx::Texture>();
                t->desc = {size, size, 1, gfx::Format::D32F, true};
                return t;
            }
            void set_depth_face(gfx::Texture*, int) override { in_cube_face = true; }
            void target_size(int& w, int& h) const override { w = 128; h = 128; }
            void set_viewport(const gfx::Viewport&) override {}
            void set_scissor(const gfx::Viewport&) override {}
            void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
            void set_constants(gfx::Stage, int, const void*, size_t) override {}
            void set_texture(gfx::Stage stage, int slot, gfx::Texture* t) override {
                if (stage == gfx::Stage::Fragment && slot == 1) bound_shadow_tex = t;
            }
            void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
            void draw(const gfx::DrawCall& c) override {
                draws.push_back({c.ps, bound_shadow_tex, c.index_count, c.state.front_ccw, c.state.cull, in_cube_face});
            }
            void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
            void resize(int, int) override {}
            void present(int) override {}
            bool pump_events() override { return true; }
            bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
            void copy_texture(gfx::Texture*, gfx::Texture*) override {}
        };

        SpotShadowDev dev;
        set_device_for_test(&dev);

        std::vector<Object*> owned;
        auto track = [&](Object* o) {
            owned.push_back(o);
            return o;
        };

        auto* cam_go = static_cast<GameObject*>(track(new GameObject()));
        auto* cam_tr = static_cast<Transform*>(track(new Transform()));
        cam_go->add_component(cam_tr);
        auto* cam = static_cast<Camera*>(track(new Camera()));
        cam->rendering_path = 1;  // RenderingPath.Forward
        cam->orthographic = true;
        cam->orthographic_size = 2.0f;
        cam->near_clip = 0.1f;
        cam->far_clip = 20.0f;
        cam->allow_hdr = false;
        cam_go->add_component(cam);

        auto* spot_go = static_cast<GameObject*>(track(new GameObject()));
        auto* spot_tr = static_cast<Transform*>(track(new Transform()));
        spot_go->add_component(spot_tr);
        auto* spot = static_cast<Light*>(track(new Light()));
        spot->type = Light::Spot;
        spot->render_mode = Light::ForcePixel;
        spot->spot_angle = 90.0f;
        spot->range = 10.0f;
        spot->intensity = 1.0f;
        spot->shadows = 1;
        spot->shadow_strength = 1.0f;
        spot->rendering_layer_mask = 1u << 1;
        spot_go->add_component(spot);

        auto* quad = static_cast<Mesh*>(track(new Mesh()));
        const Vector3 verts[] = {{-1, -1, 0}, {-1, 1, 0}, {1, 1, 0}, {1, -1, 0}};
        const Vector3 norms[] = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
        const uint32_t idx[] = {0, 1, 2, 0, 2, 3};
        quad->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
        quad->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(norms), 4);
        quad->set_indices(-1, 0, idx, 6, true, 0);
        quad->center = {0, 0, 0};
        quad->extents = {1, 1, 0.05f};

        auto* shader = static_cast<Shader*>(track(new Shader()));
        shader->data = std::make_shared<ShaderData>();
        shader->data->name = "Test/ForwardSpotShadowMask";
        shader->data->ok = true;
        shader->data->keyword_names = {"DIRECTIONAL", "SPOT", "SHADOWS_DEPTH"};
        SubShader sub;

        auto make_light_cb = [&]() {
            CBLayout cb;
            cb.name = "UnityPerDraw";
            cb.slot = 0;
            cb.size = 16;
            CBParam lc;
            lc.prop = property_id("_LightColor0");
            lc.name = "_LightColor0";
            lc.offset = 0;
            lc.rows = 4;
            lc.columns = 1;
            cb.params.push_back(lc);
            return cb;
        };

        ShaderPass base_pass;
        base_pass.type = 0;
        base_pass.tags["LightMode"] = "ForwardBase";
        gfx::Program* ps_base = nullptr;
        {
            ProgramVariant vs;
            vs.materialized = true;
            vs.keywords = {0};
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs.cbs.push_back(make_light_cb());
            base_pass.vs.variants.push_back(std::move(vs));

            ProgramVariant ps;
            ps.materialized = true;
            ps.keywords = {0};
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            ps.cbs.push_back(make_light_cb());
            ps_base = ps.program.get();
            base_pass.ps.variants.push_back(std::move(ps));
        }
        sub.passes.push_back(std::move(base_pass));

        ShaderPass add_pass;
        add_pass.type = 0;
        add_pass.tags["LightMode"] = "ForwardAdd";
        gfx::Program* ps_spot = nullptr;
        gfx::Program* ps_spot_shadow = nullptr;
        {
            ProgramVariant vs_spot;
            vs_spot.materialized = true;
            vs_spot.keywords = {1};
            vs_spot.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs_spot.cbs.push_back(make_light_cb());
            add_pass.vs.variants.push_back(std::move(vs_spot));

            ProgramVariant p_spot;
            p_spot.materialized = true;
            p_spot.keywords = {1};
            p_spot.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            p_spot.cbs.push_back(make_light_cb());
            ps_spot = p_spot.program.get();
            add_pass.ps.variants.push_back(std::move(p_spot));

            ProgramVariant vs_sh;
            vs_sh.materialized = true;
            vs_sh.keywords = {1, 2};
            vs_sh.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs_sh.cbs.push_back(make_light_cb());
            add_pass.vs.variants.push_back(std::move(vs_sh));

            ProgramVariant p_sh;
            p_sh.materialized = true;
            p_sh.keywords = {1, 2};
            p_sh.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            p_sh.cbs.push_back(make_light_cb());
            TexBinding sb;
            sb.prop = property_id("_ShadowMapTexture");
            sb.name = "_ShadowMapTexture";
            sb.slot = 1;
            sb.sampler_slot = 1;
            p_sh.textures.push_back(sb);
            ps_spot_shadow = p_sh.program.get();
            add_pass.ps.variants.push_back(std::move(p_sh));
        }
        sub.passes.push_back(std::move(add_pass));
        shader->data->subshaders.push_back(std::move(sub));

        auto* mat = static_cast<Material*>(track(new Material()));
        mat->shader = shader;

        auto make_receiver = [&](uint32_t rendering_mask, bool receive_shadows, int cast_mode, float z) {
            auto* go = static_cast<GameObject*>(track(new GameObject()));
            auto* tr = static_cast<Transform*>(track(new Transform()));
            tr->local_position = {0, 0, z};
            go->add_component(tr);
            auto* mf = static_cast<MeshFilter*>(track(new MeshFilter()));
            mf->shared_mesh = quad;
            go->add_component(mf);
            auto* mr = static_cast<MeshRenderer*>(track(new MeshRenderer()));
            mr->set_shared_material(0, mat);
            mr->rendering_layer_mask = rendering_mask;
            mr->receive_shadows = receive_shadows;
            mr->shadow_casting_mode = cast_mode;
            go->add_component(mr);
            return mr;
        };

        MeshRenderer* matched = make_receiver(1u << 1, true, 0, 2.0f);
        MeshRenderer* excluded = make_receiver(1u << 0, true, 0, 2.0f);
        MeshRenderer* no_recv = make_receiver(1u << 1, false, 0, 2.0f);

        auto draw_target = [&](const LightTarget& target) {
            dev.draws.clear();
            dev.bound_shadow_tex = nullptr;
            ScopedLightTarget slt(&target);
            Matrix4 world = Matrix4::identity();
            world.m[14] = 2.0f;
            detail::MeshCall mc;
            detail::submit_mesh_draw_cached(mc, quad, 0, world, mat, nullptr, nullptr, nullptr, nullptr, ~uint32_t(0));
        };

        auto has_ps = [&](gfx::Program* want_ps, gfx::Texture* want_shadow) {
            for (const auto& d : dev.draws) {
                if (d.ps == want_ps && (!want_shadow || d.shadow_tex == want_shadow)) return true;
            }
            return false;
        };

        // 1) Cross-platform variant selection check (shared bounds/layer, distinct rendering_layer_mask).
        note_light_changed();
        begin_camera_lighting();
        detail::g_current = cam;
        detail::g_target_w = 128;
        detail::g_target_h = 128;
        detail::g_target_is_texture = false;
        detail::g_gl.view = camera_world_to_camera(cam);
        detail::g_gl.proj = camera_projection(cam);
        ++detail::g_gl_ver;
        std::vector<ForwardShadowLight> spots;
        forward_shadow_lights(cam->culling_mask, spots);
        gfx::Texture fake_shadow;
        expect(spots.size() == 1 && spots[0].block->spot_shadow_mask == (1u << 1),
               "forward spot shadow mask: forward_shadow_lights records Light::rendering_layer_mask");
        if (spots.size() == 1) {
            spots[0].block->shadow_depth = &fake_shadow;
            LightTarget t_match;
            t_match.renderer = matched;
            draw_target(t_match);
            expect(has_ps(ps_base, nullptr) && has_ps(ps_spot_shadow, &fake_shadow) && !has_ps(ps_spot, nullptr),
                   "forward spot shadow mask: matching rendering_layer_mask selects SpotShadow and binds shadow map");

            LightTarget t_excl;
            t_excl.renderer = excluded;
            draw_target(t_excl);
            expect(has_ps(ps_base, nullptr) && has_ps(ps_spot, nullptr) && !has_ps(ps_spot_shadow, nullptr),
                   "forward spot shadow mask: excluded rendering_layer_mask does not select SpotShadow");

            LightTarget t_norecv;
            t_norecv.renderer = no_recv;
            draw_target(t_norecv);
            expect(has_ps(ps_base, nullptr) && has_ps(ps_spot, nullptr) && !has_ps(ps_spot_shadow, nullptr),
                   "forward spot shadow mask: receive_shadows=false does not select SpotShadow");

            // DrawMesh-style target without a Renderer uses Unity's default rendering layer mask (1u).
            auto box_bounds = [](const void*, Vector3& c, Vector3& e) {
                c = {0, 0, 2.0f};
                e = {1, 1, 0.05f};
            };
            LightTarget t_drawmesh;
            t_drawmesh.renderer = nullptr;
            t_drawmesh.bounds = box_bounds;
            t_drawmesh.receive_shadows = true;
            draw_target(t_drawmesh);
            expect(has_ps(ps_spot, nullptr) && !has_ps(ps_spot_shadow, nullptr),
                   "forward spot shadow mask: DrawMesh target (default mask 1) excluded from layer-1-only spot");

            spots[0].block->spot_shadow_mask = 1u | (1u << 1);
            draw_target(t_drawmesh);
            expect(has_ps(ps_spot_shadow, &fake_shadow) && !has_ps(ps_spot, nullptr),
                   "forward spot shadow mask: DrawMesh target (default mask 1) receives shadow when bit 0 matches");
        }
        detail::g_current = nullptr;
        ++detail::g_gl_ver;

#ifdef _WIN32
        // 2) Full render_camera_scene end-to-end check on PC (render_forward_spot_shadows + draw submission).
        //    Four visible meshes are drawn (caster + matched + excluded + no_recv); only `matched`
        //    (matching Light::rendering_layer_mask with receive_shadows=true) selects SPOT+SHADOWS_DEPTH.
        const float saved_shadow_dist = assets::settings().shadow_distance;
        assets::set_shadow_distance(50.0f);
        MeshRenderer* caster = make_receiver(1u << 1, false, 1, 1.0f);
        (void)caster;
        dev.draws.clear();
        dev.bound_shadow_tex = nullptr;
        render_camera_scene(cam);
        uint32_t base_indices = 0, spot_shadow_indices = 0, spot_plain_indices = 0;
        int spot_shadow_draws = 0;
        for (const auto& d : dev.draws) {
            if (d.ps == ps_base) base_indices += d.index_count;
            if (d.ps == ps_spot_shadow && d.shadow_tex != nullptr) {
                ++spot_shadow_draws;
                spot_shadow_indices += d.index_count;
            }
            if (d.ps == ps_spot) spot_plain_indices += d.index_count;
        }
        // Each quad has 6 indices; DynamicBatching3D may merge identical unshadowed receivers (caster + no_recv),
        // so check total drawn indices per variant and that only `matched` (1 quad) takes SpotShadow.
        expect(base_indices == 24 && spot_shadow_draws == 1 && spot_shadow_indices == 6 && spot_plain_indices == 18,
               "forward spot shadow mask: render_camera_scene shadows only the matching rendering_layer_mask receiver");

        // 3) Point-cube shadow Y-reversed projection must flip front_ccw relative to 2D spot shadows
        //    for single-sided casters (both positive and negative world determinant), and reset afterwards.
        {
            spot->type = Light::Point;
            MeshRenderer* neg_caster = make_receiver(1u << 1, false, 1, 1.5f);
            neg_caster->game_object->transform()->local_scale = {-1.0f, 1.0f, 1.0f};
            auto count_cube_winding = [&](int& ccw_false, int& ccw_true) {
                ccw_false = 0;
                ccw_true = 0;
                dev.draws.clear();
                render_camera_scene(cam);
                for (const auto& d : dev.draws) {
                    if (d.depth_cube_face && d.cull == 2) {
                        if (d.front_ccw) ++ccw_true;
                        else ++ccw_false;
                    }
                }
            };
            // Positive-determinant single-sided caster alone: must flip to front_ccw=false on cube faces.
            caster->enabled = true;
            neg_caster->enabled = false;
            note_light_changed();
            int pos_false = 0, pos_true = 0;
            count_cube_winding(pos_false, pos_true);
            expect(pos_false > 0 && pos_true == 0,
                   "forward point-cube shadow: positive-det single-sided caster uses front_ccw=false");

            // Negative-determinant single-sided caster alone: must flip to front_ccw=true on cube faces.
            caster->enabled = false;
            neg_caster->enabled = true;
            int neg_false = 0, neg_true = 0;
            count_cube_winding(neg_false, neg_true);
            expect(neg_true > 0 && neg_false == 0,
                   "forward point-cube shadow: negative-det single-sided caster uses front_ccw=true");

            // Restore to Spot + positive-det caster and verify 2D spot shadow winding is not left inverted.
            caster->enabled = true;
            neg_caster->enabled = false;
            spot->type = Light::Spot;
            note_light_changed();
            dev.draws.clear();
            render_camera_scene(cam);
            int spot_caster_ccw_true = 0, spot_caster_ccw_false = 0;
            for (const auto& d : dev.draws) {
                if (!d.depth_cube_face && d.ps == nullptr && d.cull == 2) {
                    if (d.front_ccw) ++spot_caster_ccw_true;
                    else ++spot_caster_ccw_false;
                }
            }
            expect(spot_caster_ccw_true > 0 && spot_caster_ccw_false == 0,
                   "forward point-cube shadow: subsequent 2D spot shadow preserves normal front_ccw=true");
        }
        assets::set_shadow_distance(saved_shadow_dist);
#endif

        for (auto it = owned.rbegin(); it != owned.rend(); ++it) retire_object(*it);
        flush_graveyard();
        set_device_for_test(nullptr);
        begin_camera_lighting();
        note_light_changed();
    }
#endif

    // Light shadow resolution defaults, TypeTree deserialization, clone_light, and bindings.
    {
        auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x >> 24));
            v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 8));
            v.push_back(uint8_t(x));
        };
        auto push_be64 = [&](std::vector<uint8_t>& v, uint64_t x) {
            push_be32(v, uint32_t(x >> 32));
            push_be32(v, uint32_t(x));
        };
        auto push_le16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(uint8_t(x));
            v.push_back(uint8_t(x >> 8));
        };
        auto push_le32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x));
            v.push_back(uint8_t(x >> 8));
            v.push_back(uint8_t(x >> 16));
            v.push_back(uint8_t(x >> 24));
        };
        auto push_le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
            push_le32(v, uint32_t(x));
            push_le32(v, uint32_t(x >> 32));
        };
        auto align4 = [](std::vector<uint8_t>& v) {
            while (v.size() & 3u) v.push_back(0);
        };
        struct NodeSpec {
            uint8_t level;
            const char* type;
            const char* name;
            int32_t byte_size;
        };
        auto serialize_tt = [&](const std::vector<NodeSpec>& nodes) {
            std::vector<uint8_t> strtab, node_bytes, blob;
            std::unordered_map<std::string, uint32_t> str_off;
            auto intern = [&](const std::string& s) -> uint32_t {
                auto it = str_off.find(s);
                if (it != str_off.end()) return it->second;
                uint32_t off = uint32_t(strtab.size());
                strtab.insert(strtab.end(), s.begin(), s.end());
                strtab.push_back(0);
                str_off[s] = off;
                return off;
            };
            for (size_t i = 0; i < nodes.size(); ++i) {
                push_le16(node_bytes, 1);
                node_bytes.push_back(nodes[i].level);
                node_bytes.push_back(0);
                push_le32(node_bytes, intern(nodes[i].type));
                push_le32(node_bytes, intern(nodes[i].name));
                push_le32(node_bytes, uint32_t(nodes[i].byte_size));
                push_le32(node_bytes, uint32_t(i));
                push_le32(node_bytes, 0);
                push_le64(node_bytes, 0);
            }
            push_le32(blob, uint32_t(nodes.size()));
            push_le32(blob, uint32_t(strtab.size()));
            blob.insert(blob.end(), node_bytes.begin(), node_bytes.end());
            blob.insert(blob.end(), strtab.begin(), strtab.end());
            return blob;
        };

        auto push_f32 = [&](std::vector<uint8_t>& b, float v) {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            push_le32(b, bits);
        };

        // Type 0: Light with m_Shadows.m_Resolution, m_Shadows.m_CustomResolution, and m_CookieSize (Unity 2020 style).
        // Type 1: Light without resolution or cookie size fields (verifies default -1 / 10.0 retention).
        // Type 2: Light with m_CookieSize2D (Unity 6 style).
        const std::vector<uint8_t> tt_full = serialize_tt({
            {0, "Light", "Base", -1},
            {1, "int", "m_Type", 4},
            {1, "float", "m_CookieSize", 4},
            {1, "ShadowSettings", "m_Shadows", -1},
            {2, "int", "m_Type", 4},
            {2, "int", "m_Resolution", 4},
            {2, "int", "m_CustomResolution", 4},
        });
        const std::vector<uint8_t> tt_min = serialize_tt({
            {0, "Light", "Base", -1},
            {1, "int", "m_Type", 4},
            {1, "ShadowSettings", "m_Shadows", -1},
            {2, "int", "m_Type", 4},
        });
        const std::vector<uint8_t> tt_cookie2d = serialize_tt({
            {0, "Light", "Base", -1},
            {1, "int", "m_Type", 4},
            {1, "Vector2f", "m_CookieSize2D", 8},
            {2, "float", "x", 4},
            {2, "float", "y", 4},
        });

        std::vector<uint8_t> payload_full, payload_min, payload_cookie2d;
        push_le32(payload_full, uint32_t(Light::Directional));
        push_f32(payload_full, 25.0f);  // m_CookieSize = 25.0 (no m_CookieSize2D)
        push_le32(payload_full, 2);    // m_Shadows.m_Type = Soft
        push_le32(payload_full, 3);    // m_Shadows.m_Resolution = VeryHigh
        push_le32(payload_full, 512);  // m_Shadows.m_CustomResolution = 512
        push_le32(payload_min, uint32_t(Light::Spot));
        push_le32(payload_min, 1);  // m_Shadows.m_Type = Hard
        push_le32(payload_cookie2d, uint32_t(Light::Directional));
        push_f32(payload_cookie2d, 18.0f);  // m_CookieSize2D.x = 18.0
        push_f32(payload_cookie2d, 9.0f);   // m_CookieSize2D.y = 9.0 (non-square)

        std::vector<uint8_t> meta;
        const char* ver = "6000.0.60f1";
        meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
        push_le32(meta, 19);
        meta.push_back(1);  // enable_type_tree
        push_le32(meta, 3);
        auto append_type = [&](const std::vector<uint8_t>& tt) {
            push_le32(meta, uint32_t(ClassID::Light));
            meta.push_back(0);
            push_le16(meta, 0xFFFF);
            for (int i = 0; i < 16; ++i) meta.push_back(0);
            meta.insert(meta.end(), tt.begin(), tt.end());
            push_le32(meta, 0);
        };
        append_type(tt_full);
        append_type(tt_min);
        append_type(tt_cookie2d);

        push_le32(meta, 3);  // object_count
        align4(meta);
        push_le64(meta, 101);
        push_le64(meta, 0);
        push_le32(meta, uint32_t(payload_full.size()));
        push_le32(meta, 0);
        push_le64(meta, 102);
        push_le64(meta, uint64_t(payload_full.size()));
        push_le32(meta, uint32_t(payload_min.size()));
        push_le32(meta, 1);
        push_le64(meta, 103);
        push_le64(meta, uint64_t(payload_full.size() + payload_min.size()));
        push_le32(meta, uint32_t(payload_cookie2d.size()));
        push_le32(meta, 2);
        push_le32(meta, 0);  // scripts
        push_le32(meta, 0);  // externals
        push_le32(meta, 0);  // ref_types
        meta.push_back(0);   // user_info

        const uint64_t data_offset = ((48 + meta.size()) + 15ull) & ~15ull;
        const uint64_t file_size = data_offset + payload_full.size() + payload_min.size() + payload_cookie2d.size();
        std::vector<uint8_t> ggm;
        push_be32(ggm, 0);
        push_be32(ggm, 0);
        push_be32(ggm, 22);
        push_be32(ggm, 0);
        for (int i = 0; i < 4; ++i) ggm.push_back(0);
        push_be32(ggm, uint32_t(meta.size()));
        push_be64(ggm, file_size);
        push_be64(ggm, data_offset);
        push_be64(ggm, 0);
        ggm.insert(ggm.end(), meta.begin(), meta.end());
        while (ggm.size() < data_offset) ggm.push_back(0);
        ggm.insert(ggm.end(), payload_full.begin(), payload_full.end());
        ggm.insert(ggm.end(), payload_min.begin(), payload_min.end());
        ggm.insert(ggm.end(), payload_cookie2d.begin(), payload_cookie2d.end());

        const std::filesystem::path tmp_dir =
            std::filesystem::temp_directory_path() / "radical_light_shadow_res_test";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        {
            std::ofstream f(tmp_dir / "globalgamemanagers", std::ios::binary);
            f.write(reinterpret_cast<const char*>(ggm.data()), std::streamsize(ggm.size()));
        }

        Light def_light;
        expect(def_light.shadow_resolution == -1 && def_light.shadow_custom_resolution == -1 &&
                   near(def_light.cookie_size, 10.0f),
               "Light defaults shadow_resolution/-1, shadow_custom_resolution/-1, cookie_size/10.0");

        const bool opened = assets::open(tmp_dir.string(), "");
        expect(opened, "synthetic Light globalgamemanagers opens");
        if (opened) {
            auto* sf = assets::db().file("globalgamemanagers");
            auto* full = dynamic_cast<Light*>(assets::load(assets::db().find(sf, 101)));
            auto* minimal = dynamic_cast<Light*>(assets::load(assets::db().find(sf, 102)));
            auto* cookie2d = dynamic_cast<Light*>(assets::load(assets::db().find(sf, 103)));
            expect(full && full->shadows == 2 && full->shadow_resolution == 3 &&
                       full->shadow_custom_resolution == 512 && near(full->cookie_size, 25.0f),
                   "load_light deserializes m_Shadows resolution fields and m_CookieSize without m_CookieSize2D clobber");
            expect(minimal && minimal->shadows == 1 && minimal->shadow_resolution == -1 &&
                       minimal->shadow_custom_resolution == -1 && near(minimal->cookie_size, 10.0f),
                   "load_light keeps -1 shadow and 10.0 cookie_size defaults when fields are absent");
            expect(cookie2d && near(cookie2d->cookie_size, 18.0f) && near(cookie2d->cookie_size_y, 9.0f) &&
                       near(cookie2d->effective_cookie_size_y(), 9.0f),
                   "load_light deserializes non-square m_CookieSize2D (18, 9) when present");
            if (cookie2d) {
                auto* cloned2d = static_cast<Light*>(clone_light(cookie2d));
                expect(cloned2d && near(cloned2d->cookie_size, 18.0f) && near(cloned2d->cookie_size_y, 9.0f),
                       "clone_light preserves non-square cookie_size_y");
                retire_object(cloned2d);
                flush_graveyard();
            }
            if (full) {
                auto* cloned = static_cast<Light*>(clone_light(full));
                expect(cloned && cloned->shadow_resolution == 3 && cloned->shadow_custom_resolution == 512 &&
                           near(cloned->cookie_size, 25.0f),
                       "clone_light preserves shadow_resolution, shadow_custom_resolution, and cookie_size");
                retire_object(cloned);
                flush_graveyard();
            }
        }
        std::filesystem::remove_all(tmp_dir, ec);

        // Bindings: Unity 6 _Injected and Unity 2020 direct icalls (including cookieSize).
        auto get_cs_inj = reinterpret_cast<float (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.Light::get_cookieSize_Injected(System.IntPtr)"));
        auto set_cs_inj = reinterpret_cast<void (*)(intptr_t, float)>(
            icalls::registered_for_test("UnityEngine.Light::set_cookieSize_Injected(System.IntPtr,System.Single)"));
        auto get_cs_dir = reinterpret_cast<float (*)(Il2CppObject*)>(
            icalls::registered_for_test("UnityEngine.Light::get_cookieSize()"));
        auto set_cs_dir = reinterpret_cast<void (*)(Il2CppObject*, float)>(
            icalls::registered_for_test("UnityEngine.Light::set_cookieSize(System.Single)"));
        auto get_cs2d_inj = reinterpret_cast<void (*)(intptr_t, Vector2*)>(
            icalls::registered_for_test("UnityEngine.Light::get_cookieSize2D_Injected(System.IntPtr,UnityEngine.Vector2&)"));
        auto set_cs2d_inj = reinterpret_cast<void (*)(intptr_t, const Vector2*)>(
            icalls::registered_for_test("UnityEngine.Light::set_cookieSize2D_Injected(System.IntPtr,UnityEngine.Vector2&)"));
        auto set_ck_dir = reinterpret_cast<void (*)(Il2CppObject*, Il2CppObject*)>(
            icalls::registered_for_test("UnityEngine.Light::set_cookie(UnityEngine.Texture)"));
        expect(get_cs_inj && set_cs_inj && get_cs_dir && set_cs_dir && get_cs2d_inj && set_cs2d_inj && set_ck_dir,
               "Unity Light cookieSize/cookieSize2D/set_cookie icalls registered");
        if (get_cs_inj && set_cs_inj && get_cs_dir && set_cs_dir && get_cs2d_inj && set_cs2d_inj && set_ck_dir) {
            Light cl;
            const auto ptr = reinterpret_cast<intptr_t>(&cl);
            expect(near(get_cs_inj(0), 10.0f) && near(get_cs_inj(ptr), 10.0f),
                   "Light cookieSize getter returns 10.0 for null and default Light");
            set_cs_inj(ptr, 32.0f);
            expect(near(get_cs_inj(ptr), 32.0f) && near(cl.cookie_size, 32.0f),
                   "Light set_cookieSize_Injected updates native cookie_size");
            const Vector2 rect_sz{24.0f, 6.0f};
            set_cs2d_inj(ptr, &rect_sz);
            Vector2 got_sz{0.0f, 0.0f};
            get_cs2d_inj(ptr, &got_sz);
            expect(near(got_sz.x, 24.0f) && near(got_sz.y, 6.0f) && near(cl.cookie_size, 24.0f) &&
                       near(cl.cookie_size_y, 6.0f),
                   "Light set/get_cookieSize2D_Injected round-trips non-square (24, 6)");
            intptr_t cl_ptr = 0;
            auto* cl_obj = reinterpret_cast<Il2CppObject*>(&cl_ptr);
            managed::set_cached_ptr(cl_obj, &cl);
            set_cs_dir(cl_obj, 14.5f);
            get_cs2d_inj(ptr, &got_sz);
            expect(near(get_cs_dir(cl_obj), 14.5f) && near(cl.cookie_size, 14.5f) && near(got_sz.y, 14.5f),
                   "Light direct set_cookieSize / get_cookieSize round-trip and reset square Y");

            Texture2D ck_tex;
            intptr_t ck_ptr = 0;
            auto* ck_obj = reinterpret_cast<Il2CppObject*>(&ck_ptr);
            managed::set_cached_ptr(ck_obj, &ck_tex);
            set_ck_dir(cl_obj, ck_obj);
            expect(cl.cookie_id == ck_tex.instance_id && cl.cookie() == &ck_tex,
                   "Light direct set_cookie(UnityEngine.Texture) assigns cookie texture");
            set_ck_dir(cl_obj, nullptr);
            expect(cl.cookie_id == 0 && cl.cookie() == nullptr,
                   "Light direct set_cookie(null) clears cookie texture");
        }
        auto get_res_inj = reinterpret_cast<int32_t (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.Light::get_shadowResolution_Injected(System.IntPtr)"));
        auto set_res_inj = reinterpret_cast<void (*)(intptr_t, int32_t)>(icalls::registered_for_test(
            "UnityEngine.Light::set_shadowResolution_Injected(System.IntPtr,UnityEngine.Rendering.LightShadowResolution)"));
        auto get_cust_inj = reinterpret_cast<int32_t (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.Light::get_shadowCustomResolution_Injected(System.IntPtr)"));
        auto set_cust_inj = reinterpret_cast<void (*)(intptr_t, int32_t)>(icalls::registered_for_test(
            "UnityEngine.Light::set_shadowCustomResolution_Injected(System.IntPtr,System.Int32)"));
        expect(get_res_inj && set_res_inj && get_cust_inj && set_cust_inj,
               "Unity 6 Light shadowResolution/shadowCustomResolution icalls registered");
        if (get_res_inj && set_res_inj && get_cust_inj && set_cust_inj) {
            Light l;
            const auto ptr = reinterpret_cast<intptr_t>(&l);
            expect(get_res_inj(0) == -1 && get_cust_inj(0) == -1, "null Light handle returns -1 shadow resolution");
            set_res_inj(ptr, 3);
            set_cust_inj(ptr, 1024);
            expect(get_res_inj(ptr) == 3 && l.shadow_resolution == 3 &&
                       get_cust_inj(ptr) == 1024 && l.shadow_custom_resolution == 1024,
                   "Unity 6 Light shadowResolution/shadowCustomResolution icalls round-trip");
        }
#ifndef __vita__
        auto get_res_dir = reinterpret_cast<int32_t (*)(Il2CppObject*)>(
            icalls::registered_for_test("UnityEngine.Light::get_shadowResolution()"));
        auto set_res_dir = reinterpret_cast<void (*)(Il2CppObject*, int32_t)>(icalls::registered_for_test(
            "UnityEngine.Light::set_shadowResolution(UnityEngine.Rendering.LightShadowResolution)"));
        auto get_cust_dir = reinterpret_cast<int32_t (*)(Il2CppObject*)>(
            icalls::registered_for_test("UnityEngine.Light::get_shadowCustomResolution()"));
        auto set_cust_dir = reinterpret_cast<void (*)(Il2CppObject*, int32_t)>(
            icalls::registered_for_test("UnityEngine.Light::set_shadowCustomResolution(System.Int32)"));
        expect(get_res_dir && set_res_dir && get_cust_dir && set_cust_dir,
               "Unity 2020 direct Light shadowResolution/shadowCustomResolution icalls registered");
        if (get_res_dir && set_res_dir && get_cust_dir && set_cust_dir) {
            Light l;
            intptr_t slot = 0;
            auto* self = reinterpret_cast<Il2CppObject*>(&slot);
            managed::set_cached_ptr(self, &l);
            set_res_dir(self, 2);
            set_cust_dir(self, 256);
            expect(get_res_dir(self) == 2 && l.shadow_resolution == 2 &&
                       get_cust_dir(self) == 256 && l.shadow_custom_resolution == 256,
                   "Unity 2020 direct Light shadowResolution/shadowCustomResolution icalls round-trip");
        }
#endif
    }

    // ActiveLightTable + decoupled per-light dirty tracking + 512-entry 2-way ol_cache tests.
    {
        const int32_t saved_plc = pixel_light_count();
        set_pixel_light_count(4);
        const size_t base_active = active_light_count_for_test();
        std::vector<Object*> owned;
        auto track = [&](Object* o) {
            owned.push_back(o);
            return o;
        };
        auto cleanup = [&]() {
            for (auto it = owned.rbegin(); it != owned.rend(); ++it) retire_object(*it);
            owned.clear();
            flush_graveyard();
        };

        auto make_node = [&](Vector3 pos, Transform* parent = nullptr, bool active = true, int layer = 0) {
            auto* go = static_cast<GameObject*>(track(new GameObject()));
            go->layer = layer;
            go->set_active_self(active);
            auto* tr = static_cast<Transform*>(track(new Transform()));
            go->add_component(tr);
            if (parent) tr->set_parent(parent, false);
            tr->set_local_position(pos);
            return std::pair<GameObject*, Transform*>{go, tr};
        };

        auto make_mesh_box = [&](Vector3 pos, Vector3 ext, int layer = 0, bool custom_bounds = false) {
            auto [go, tr] = make_node(pos, nullptr, true, layer);
            auto* mr = static_cast<MeshRenderer*>(track(new MeshRenderer()));
            if (custom_bounds) {
                go->add_component(mr);
                mr->set_custom_bounds({0, 0, 0}, ext);
            } else {
                auto* mesh = static_cast<Mesh*>(track(new Mesh()));
                mesh->center = {0, 0, 0};
                mesh->extents = ext;
                auto* mf = static_cast<MeshFilter*>(track(new MeshFilter()));
                mf->shared_mesh = mesh;
                go->add_component(mf);
                go->add_component(mr);
            }
            return std::tuple<GameObject*, Transform*, MeshRenderer*>{go, tr, mr};
        };

        struct CapturedLights {
            uint64_t base_ver = 0;
            bool vertex_lights = false;
            uint32_t add_count = 0;
            uint64_t add0_ver = 0;
            float add0_pos_x = 0.0f;
            float add0_color[3] = {};
            AddKind add0_kind = AddKind::Point;
            gfx::Texture* add0_tex0 = nullptr;
            uint64_t add0_tex0_alloc_id = 0;
        };
        auto eval_mesh = [](const MeshRenderer* mr) {
            LightTarget lt{};
            lt.renderer = mr;
            ScopedLightTarget scope(&lt);
            const ObjectLights& ol = object_lights(OnePassLightMode::Off);
            CapturedLights c{};
            c.base_ver = ol.base ? ol.base->version : 0;
            c.vertex_lights = ol.vertex_lights;
            c.add_count = ol.add_count;
            if (ol.add_count > 0 && ol.add && ol.add[0]) {
                c.add0_ver = ol.add[0]->version;
                c.add0_pos_x = ol.add[0]->light_pos[0];
                c.add0_color[0] = ol.add[0]->light_color[0];
                c.add0_color[1] = ol.add[0]->light_color[1];
                c.add0_color[2] = ol.add[0]->light_color[2];
                c.add0_kind = ol.add_kind[0];
                c.add0_tex0 = ol.add[0]->texture0(nullptr, 0);
                c.add0_tex0_alloc_id = ol.add[0]->tex0_alloc_id;
            }
            return c;
        };

        // 1) ActiveLightTable tracks hierarchy activation/deactivation, reparenting, Light::enabled,
        //    persistent_asset prefabs, retirement, and direct delete in O(1) while matching full-scan lighting.
        {
            auto [root_go, root_tr] = make_node({0, 0, 0}, nullptr, true);
            auto [mid_go, mid_tr] = make_node({0, 0, 0}, root_tr, true);
            auto [leaf_go, leaf_tr] = make_node({0, 0, 0}, mid_tr, true);
            auto* l1 = static_cast<Light*>(track(new Light()));
            l1->type = Light::Point;
            l1->range = 10.0f;
            l1->intensity = 2.0f;
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: detached Light is not indexed");
            leaf_go->add_component(l1);
            expect(active_light_count_for_test() == base_active + 1,
                   "ActiveLightTable: attached active Light is indexed");

            // Deactivating an ancestor removes descendant lights immediately.
            root_go->set_active_self(false);
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: deactivating ancestor removes nested Light");
            root_go->set_active_self(true);
            expect(active_light_count_for_test() == base_active + 1,
                   "ActiveLightTable: reactivating ancestor restores nested Light");

            // Reparenting under an inactive parent removes Light; reparenting back restores it.
            auto [inactive_go, inactive_tr] = make_node({0, 0, 0}, nullptr, false);
            leaf_tr->set_parent(inactive_tr, false);
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: reparenting under inactive parent removes Light");
            leaf_tr->set_parent(mid_tr, false);
            expect(active_light_count_for_test() == base_active + 1,
                   "ActiveLightTable: reparenting back under active parent restores Light");

            // Toggling Light::enabled via player::set_behaviour_enabled updates ActiveLightTable in O(1).
            player::set_behaviour_enabled(l1, false);
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: disabling Light removes it immediately");
            root_go->set_active_self(false);
            root_go->set_active_self(true);
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: disabled Light stays out across ancestor active toggles");
            player::set_behaviour_enabled(l1, true);
            expect(active_light_count_for_test() == base_active + 1,
                   "ActiveLightTable: re-enabling Light restores it immediately");

            // Prefab persistent_asset lights are excluded immediately.
            l1->persistent_asset = true;
            notify_persistent_asset_changed(l1);
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: persistent_asset Light is removed");
            l1->persistent_asset = false;
            notify_persistent_asset_changed(l1);
            expect(active_light_count_for_test() == base_active + 1,
                   "ActiveLightTable: clearing persistent_asset restores Light");

            // Large inactive pool (300 inactive lights under inactive parent) + 1 active light.
            auto [pool_go, pool_tr] = make_node({0, 0, 0}, nullptr, false);
            for (int i = 0; i < 300; ++i) {
                auto [cg, ct] = make_node({float(i), 0, 0}, pool_tr, true);
                auto* cl = static_cast<Light*>(track(new Light()));
                cl->type = Light::Point;
                cl->range = 20.0f;
                cg->add_component(cl);
            }
            expect(active_light_count_for_test() == base_active + 1,
                   "ActiveLightTable: 300 inactive descendant lights stay excluded");

            // Direct delete of an attached active Light unlinks while Light is still alive (no UB downcast).
            auto* direct_light = new Light();
            direct_light->type = Light::Point;
            direct_light->range = 8.0f;
            direct_light->intensity = 1.5f;
            leaf_go->add_component(direct_light);
            expect(active_light_count_for_test() == base_active + 2,
                   "ActiveLightTable: attached Light for direct delete is indexed");
            delete direct_light;
            const bool detached_from_go =
                std::find(leaf_go->components.begin(), leaf_go->components.end(),
                          static_cast<Component*>(direct_light)) == leaf_go->components.end();
            expect(active_light_count_for_test() == base_active + 1 && detached_from_go,
                   "ActiveLightTable: direct delete of attached Light unlinks and removes cleanly");

            // Retiring an active Light removes it before graveyard flush.
            retire_object(l1);
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: retiring Light removes it immediately before graveyard flush");
            cleanup();
            expect(active_light_count_for_test() == base_active,
                   "ActiveLightTable: cleanup restores baseline active count");
        }

        // 2) Decoupled per-light dirty tracking: moving/rotating/mutating a bounded local light
        //    updates entering, leaving, and staying objects while preserving global epoch,
        //    unaffected objects' ol_cache hits, base block version, and static light add block version.
        {
            auto [dir_go, dir_tr] = make_node({0, 0, 0});
            dir_tr->set_local_rotation({0, 0, 0, 1});
            auto* sun = static_cast<Light*>(track(new Light()));
            sun->type = Light::Directional;
            sun->color = {1.0f, 0.95f, 0.9f, 1.0f};
            sun->intensity = 0.8f;
            dir_go->add_component(sun);

            auto [st_go, st_tr] = make_node({100.0f, 0.0f, 0.0f});
            auto* static_pt = static_cast<Light*>(track(new Light()));
            static_pt->type = Light::Point;
            static_pt->range = 10.0f;
            static_pt->color = {0.2f, 0.6f, 1.0f, 1.0f};
            static_pt->intensity = 1.5f;
            st_go->add_component(static_pt);

            auto [dyn_go, dyn_tr] = make_node({0.0f, 0.0f, 0.0f});
            auto* dyn_pt = static_cast<Light*>(track(new Light()));
            dyn_pt->type = Light::Point;
            dyn_pt->range = 5.0f;
            dyn_pt->color = {1.0f, 0.3f, 0.1f, 1.0f};
            dyn_pt->intensity = 2.0f;
            dyn_go->add_component(dyn_pt);

            auto [spot_go, spot_tr] = make_node({30.0f, 0.0f, 0.0f});
            // Point spot along +X: rotate +90 deg around Y (0, sin(45), 0, cos(45)).
            const float s45 = 0.70710678f;
            spot_tr->set_local_rotation({0.0f, s45, 0.0f, s45});
            auto* dyn_spot = static_cast<Light*>(track(new Light()));
            dyn_spot->type = Light::Spot;
            dyn_spot->range = 10.0f;
            dyn_spot->spot_angle = 40.0f;
            dyn_spot->color = {0.3f, 1.0f, 0.3f, 1.0f};
            dyn_spot->intensity = 2.5f;
            spot_go->add_component(dyn_spot);

            // Mix ordinary (has_custom_bounds == false) and custom-bounds meshes.
            auto [leave_go, leave_tr, mesh_leave] = make_mesh_box({-4.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
            auto [stay_go, stay_tr, mesh_stay] = make_mesh_box({2.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
            auto [enter_go, enter_tr, mesh_enter] = make_mesh_box({8.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, true);
            auto [sleave_go, sleave_tr, mesh_spot_leave] = make_mesh_box({35.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
            auto [senter_go, senter_tr, mesh_spot_enter] = make_mesh_box({25.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, true);
            auto [far_go, far_tr, far_mesh] = make_mesh_box({100.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
            auto [dormant_go, dormant_tr, dormant_mesh] = make_mesh_box({60.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
            (void)leave_go; (void)leave_tr; (void)stay_go; (void)stay_tr; (void)enter_go; (void)enter_tr;
            (void)sleave_go; (void)sleave_tr; (void)senter_go; (void)senter_tr; (void)far_go; (void)far_tr;
            (void)dormant_go; (void)dormant_tr;

            // Frame 1: prime all caches (CapturedLights copies scalars immediately before the next call).
            begin_camera_lighting();
            const CapturedLights ol_leave_1 = eval_mesh(mesh_leave);
            const CapturedLights ol_stay_1 = eval_mesh(mesh_stay);
            const CapturedLights ol_enter_1 = eval_mesh(mesh_enter);
            const CapturedLights ol_sleave_1 = eval_mesh(mesh_spot_leave);
            const CapturedLights ol_senter_1 = eval_mesh(mesh_spot_enter);
            const CapturedLights ol_far_1 = eval_mesh(far_mesh);
            const CapturedLights ol_dormant_1 = eval_mesh(dormant_mesh);

            const uint64_t epoch_1 = lighting_global_epoch_for_test();
            const uint64_t stay_add_ver_1 = ol_stay_1.add0_ver;
            const uint64_t far_base_ver_1 = ol_far_1.base_ver;
            const uint64_t far_add_ver_1 = ol_far_1.add0_ver;
            expect(ol_leave_1.add_count == 1 && ol_stay_1.add_count == 1 && ol_enter_1.add_count == 0 &&
                       ol_sleave_1.add_count == 1 && ol_senter_1.add_count == 0 &&
                       ol_far_1.add_count == 1 && ol_dormant_1.add_count == 0 &&
                       stay_add_ver_1 != 0 && far_add_ver_1 != 0 && stay_add_ver_1 != far_add_ver_1,
                   "decoupled lighting: initial local light ranges match geometry with distinct add versions");

            // Frame 2: move dyn_pt from x=0 to x=+4 (mesh_leave exits old AABB, mesh_enter enters new AABB).
            dyn_tr->set_local_position({4.0f, 0.0f, 0.0f});
            begin_camera_lighting();
            const uint64_t hits_before_far = object_lights_cache_hits_for_test();
            const CapturedLights ol_far_2 = eval_mesh(far_mesh);
            const uint64_t hits_after_far = object_lights_cache_hits_for_test();
            const CapturedLights ol_leave_2 = eval_mesh(mesh_leave);
            const CapturedLights ol_stay_2 = eval_mesh(mesh_stay);
            const CapturedLights ol_enter_2 = eval_mesh(mesh_enter);

            expect(lighting_global_epoch_for_test() == epoch_1,
                   "decoupled lighting: moving point light does NOT bump global epoch");
            expect(hits_after_far == hits_before_far + 1 &&
                       ol_far_2.base_ver == far_base_ver_1 &&
                       ol_far_2.add_count == 1 && ol_far_2.add0_ver == far_add_ver_1,
                   "decoupled lighting: unaffected distant mesh hits ol_cache and keeps base/static add versions");
            expect(ol_leave_2.add_count == 0 && ol_enter_2.add_count == 1 &&
                       ol_stay_2.add_count == 1 && near(ol_stay_2.add0_pos_x, 4.0f) &&
                       ol_stay_2.add0_ver != stay_add_ver_1,
                   "decoupled lighting: objects leaving, entering, and staying in moved point light update immediately");

            // Frame 3: rotate dyn_spot 180 deg to point -X instead of +X.
            spot_tr->set_local_rotation({0.0f, -s45, 0.0f, s45});
            begin_camera_lighting();
            const uint64_t hits_before_far3 = object_lights_cache_hits_for_test();
            const CapturedLights ol_far_3 = eval_mesh(far_mesh);
            const uint64_t hits_after_far3 = object_lights_cache_hits_for_test();
            const CapturedLights ol_sleave_3 = eval_mesh(mesh_spot_leave);
            const CapturedLights ol_senter_3 = eval_mesh(mesh_spot_enter);
            expect(lighting_global_epoch_for_test() == epoch_1 &&
                       hits_after_far3 == hits_before_far3 + 1 &&
                       ol_far_3.add_count == 1 && ol_far_3.add0_ver == far_add_ver_1 &&
                       ol_sleave_3.add_count == 0 && ol_senter_3.add_count == 1,
                   "decoupled lighting: rotating spot light updates old/new cone objects while preserving distant ol_cache");

            // Regression for LastObjectLights: mixed custom-bounds B (outside light) and ordinary A (inside light).
            // Sequence B -> A -> B (ol_cache hit overwrites shared `out`) -> A must return add_count == 1 for BOTH A draws.
            {
                auto [ord_go, ord_tr, mesh_a] = make_mesh_box({100.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
                auto [cb_go, cb_tr, mesh_b] = make_mesh_box({-80.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, true);
                (void)ord_go; (void)ord_tr; (void)cb_go; (void)cb_tr;
                expect(!mesh_a->has_custom_bounds && mesh_b->has_custom_bounds,
                       "LastObjectLights regression: A is ordinary and B has custom bounds");
                begin_camera_lighting();
                const CapturedLights b1 = eval_mesh(mesh_b);
                const CapturedLights a1 = eval_mesh(mesh_a);
                const uint64_t hits_before_b2 = object_lights_cache_hits_for_test();
                const CapturedLights b2 = eval_mesh(mesh_b);
                const uint64_t hits_after_b2 = object_lights_cache_hits_for_test();
                const CapturedLights a2 = eval_mesh(mesh_a);
                expect(b1.add_count == 0 && a1.add_count == 1 &&
                           b2.add_count == 0 && hits_after_b2 == hits_before_b2 + 1 &&
                           a2.add_count == 1 && a2.add0_ver == a1.add0_ver,
                       "LastObjectLights regression: B -> A -> B (ol_cache hit) -> A returns A's lights on both draws");

                // Also verify dir_only_cache hit invalidates LastObjectLights when a non-cacheable renderer hits it.
                auto [d_ord_go, d_ord_tr, d_mesh_a] = make_mesh_box({0.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 4, false);
                auto [d_cb_go, d_cb_tr, d_mesh_b] = make_mesh_box({0.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 5, true);
                (void)d_ord_go; (void)d_ord_tr; (void)d_cb_go; (void)d_cb_tr;
                auto [l4_go, l4_tr] = make_node({0, 0, 0});
                auto* dir_l4 = static_cast<Light*>(track(new Light()));
                dir_l4->type = Light::Directional;
                dir_l4->intensity = 0.7f;
                dir_l4->culling_mask = (1u << 4);
                l4_go->add_component(dir_l4);
                // Exclude layers 4 and 5 from local lights so both layers use dir_only_cache.
                const uint32_t saved_st_mask = static_pt->culling_mask;
                const uint32_t saved_dyn_mask = dyn_pt->culling_mask;
                const uint32_t saved_sp_mask = dyn_spot->culling_mask;
                static_pt->culling_mask = (1u << 0);
                dyn_pt->culling_mask = (1u << 0);
                dyn_spot->culling_mask = (1u << 0);
                note_light_changed();
                begin_camera_lighting();
                const CapturedLights db1 = eval_mesh(d_mesh_b);
                const CapturedLights da1 = eval_mesh(d_mesh_a);
                const CapturedLights db2 = eval_mesh(d_mesh_b);
                const CapturedLights da2 = eval_mesh(d_mesh_a);
                expect(db1.add_count == 0 && da1.add_count == 1 && db2.add_count == 0 && da2.add_count == 1,
                       "LastObjectLights regression: dir_only_cache hit by custom-bounds B invalidates last_ol for A");
                retire_object(dir_l4);
                static_pt->culling_mask = saved_st_mask;
                dyn_pt->culling_mask = saved_dyn_mask;
                dyn_spot->culling_mask = saved_sp_mask;
                note_light_changed();
            }

            // Re-establish epoch_after_last_ol and prime both far_mesh and dormant_mesh after the dir_only_cache subtest.
            begin_camera_lighting();
            const CapturedLights ol_dormant_reprime = eval_mesh(dormant_mesh);
            const CapturedLights ol_far_reprime = eval_mesh(far_mesh);
            const uint64_t epoch_after_last_ol = lighting_global_epoch_for_test();
            const uint64_t far_add_ver_reprime = ol_far_reprime.add0_ver;
            expect(ol_dormant_reprime.add_count == 0 && ol_far_reprime.add_count == 1,
                   "decoupled lighting: re-primed dormant_mesh and far_mesh before 262-frame ring-wrap test");

            // Frame 4..265: move dyn_pt 262 times (> kDirtyLocalCap=256) while querying far_mesh each frame
            // (far_mesh cursor advances every frame -> 100% hits), while dormant_mesh is not queried until the end
            // (ring wrapped past dormant_mesh cursor -> cleanly misses and recomputes without staleness).
            uint64_t far_loop_hits = 0;
            for (int step = 0; step < 262; ++step) {
                dyn_tr->set_local_position({4.0f + 0.01f * float((step & 7) + 1), 0.0f, 0.0f});
                begin_camera_lighting();
                const uint64_t hb = object_lights_cache_hits_for_test();
                const CapturedLights olf = eval_mesh(far_mesh);
                if (object_lights_cache_hits_for_test() == hb + 1 && olf.add_count == 1 &&
                    olf.add0_ver == far_add_ver_reprime) {
                    ++far_loop_hits;
                }
            }
            expect(far_loop_hits == 262 && lighting_global_epoch_for_test() == epoch_after_last_ol,
                   "decoupled lighting: cursor advancement sustains 100% ol_cache hits past 256 dirty frames");
            // Move dyn_pt right onto dormant_mesh (x=60) so if ring wrap had failed it would return stale add_count==0.
            dyn_tr->set_local_position({60.0f, 0.0f, 0.0f});
            begin_camera_lighting();
            const CapturedLights ol_dormant_2 = eval_mesh(dormant_mesh);
            expect(ol_dormant_2.add_count == 1 && near(ol_dormant_2.add0_pos_x, 60.0f),
                   "decoupled lighting: ring-buffer wrap forces safe recompute on dormant renderer");

            // 3) Property changes on local light: color, intensity, range, spotAngle, renderMode, cullingMask, type.
            dyn_pt->color = {0.1f, 0.9f, 0.2f, 1.0f};
            dyn_pt->intensity = 3.0f;
            note_light_changed(dyn_pt);
            const CapturedLights ol_col = eval_mesh(dormant_mesh);
            expect(ol_col.add_count == 1 && ol_col.add0_color[1] > ol_col.add0_color[0] &&
                       lighting_global_epoch_for_test() == epoch_after_last_ol,
                   "decoupled lighting: local light color/intensity change updates affected object in-place");

            dyn_pt->render_mode = Light::ForceVertex;
            note_light_changed(dyn_pt);
            const CapturedLights ol_vtx = eval_mesh(dormant_mesh);
            expect(ol_vtx.add_count == 0 && ol_vtx.vertex_lights &&
                       lighting_global_epoch_for_test() == epoch_after_last_ol,
                   "decoupled lighting: local light renderMode change to ForceVertex updates immediately");
            dyn_pt->render_mode = Light::Auto;
            note_light_changed(dyn_pt);

            dyn_pt->range = 0.1f;
            note_light_changed(dyn_pt);
            const CapturedLights ol_shrunk = eval_mesh(dormant_mesh);
            // dormant_mesh center is (60,0,0) with extents 0.5, so dist2=0 still hits; move dyn_pt to 61.5 first.
            dyn_tr->set_local_position({61.5f, 0.0f, 0.0f});
            begin_camera_lighting();
            const CapturedLights ol_out_range = eval_mesh(dormant_mesh);
            dyn_pt->range = 5.0f;
            note_light_changed(dyn_pt);
            const CapturedLights ol_in_range = eval_mesh(dormant_mesh);
            expect(ol_shrunk.add_count == 1 && ol_out_range.add_count == 0 && ol_in_range.add_count == 1,
                   "decoupled lighting: local light range shrink/grow updates immediately");

            // Culling mask switch: exclude layer 0 -> dormant_mesh (layer 0) drops dyn_pt; re-include -> restored.
            dyn_pt->culling_mask = (1u << 2);
            note_light_changed(dyn_pt);
            const CapturedLights ol_masked = eval_mesh(dormant_mesh);
            dyn_pt->culling_mask = 0xffffffffu;
            note_light_changed(dyn_pt);
            const CapturedLights ol_unmasked = eval_mesh(dormant_mesh);
            expect(ol_masked.add_count == 0 && ol_unmasked.add_count == 1 &&
                       lighting_global_epoch_for_test() == epoch_after_last_ol,
                   "decoupled lighting: local light cullingMask change updates immediately in-place");

            // Switching Point <-> Spot stays in-place and updates AddKind; switching to Directional bumps global epoch.
            dyn_pt->type = Light::Spot;
            dyn_pt->spot_angle = 90.0f;
            dyn_tr->set_local_position({58.0f, 0.0f, 0.0f});
            dyn_tr->set_local_rotation({0.0f, s45, 0.0f, s45});  // +X towards dormant_mesh at x=60
            note_light_changed(dyn_pt);
            begin_camera_lighting();
            const CapturedLights ol_as_spot = eval_mesh(dormant_mesh);
            expect(ol_as_spot.add_count == 1 && ol_as_spot.add0_kind == AddKind::Spot &&
                       lighting_global_epoch_for_test() == epoch_after_last_ol,
                   "decoupled lighting: Point->Spot type switch updates AddKind in-place");

            // QualitySettings.pixelLightCount change immediately updates cached object without staleness.
            set_pixel_light_count(0);
            const CapturedLights ol_plc0 = eval_mesh(dormant_mesh);
            set_pixel_light_count(4);
            const CapturedLights ol_plc4 = eval_mesh(dormant_mesh);
            expect(ol_plc0.add_count == 0 && ol_plc4.add_count == 1,
                   "decoupled lighting: pixelLightCount change bypasses stale cache immediately");

            // Directional light change bumps global epoch and updates far_mesh base block.
            const uint64_t far_base_before_sun = ol_far_reprime.base_ver;
            sun->intensity = 1.6f;
            note_light_changed(sun);
            const CapturedLights ol_sun_mut = eval_mesh(far_mesh);
            const uint64_t epoch_after_sun = lighting_global_epoch_for_test();
            expect(epoch_after_sun > epoch_after_last_ol && ol_sun_mut.base_ver != 0 &&
                       ol_sun_mut.base_ver != far_base_before_sun,
                   "decoupled lighting: directional light mutation bumps global epoch and updates base block");

            // Ambient / RenderSettings change bumps global epoch and updates base block.
            RenderSettings& rs = active_render_settings();
            const int32_t saved_amode = rs.ambient_mode;
            const Color saved_asky = rs.ambient_sky;
            rs.ambient_mode = 3;  // Flat
            rs.ambient_sky = {0.4f, 0.5f, 0.6f, 1.0f};
            rs.changed();
            const CapturedLights ol_amb = eval_mesh(far_mesh);
            const uint64_t epoch_after_amb = lighting_global_epoch_for_test();
            expect(epoch_after_amb > epoch_after_sun && ol_amb.base_ver != 0 &&
                       ol_amb.base_ver != ol_sun_mut.base_ver,
                   "decoupled lighting: RenderSettings ambient change bumps global epoch and updates base block");
            rs.ambient_mode = saved_amode;
            rs.ambient_sky = saved_asky;
            rs.changed();

            // Switching cameras with distinct cullingMasks in the same frame picks exact per-camera shadow lights.
            sun->shadows = 1;
            sun->culling_mask = (1u << 0);
            auto [dir2_go, dir2_tr] = make_node({0, 0, 0});
            auto* sun2 = static_cast<Light*>(track(new Light()));
            sun2->type = Light::Directional;
            sun2->intensity = 1.2f;
            sun2->shadows = 1;
            sun2->culling_mask = (1u << 3);
            dir2_go->add_component(sun2);
            begin_camera_lighting();
            Matrix4 w2l_a, w2l_b;
            const Light* sh_a = prepass_shadow_light(1u << 0, Light::Directional, w2l_a);
            begin_camera_lighting();
            const Light* sh_b = prepass_shadow_light(1u << 3, Light::Directional, w2l_b);
            expect(sh_a == sun && sh_b == sun2,
                   "decoupled lighting: per-camera cullingMask selects exact shadow light across same-frame camera switches");

            // 4) 512-entry 2-way ol_cache sustains high hit rate for 200 visible static meshes (mixed ordinary + custom)
            //    when 1 local light moves.
            std::vector<MeshRenderer*> static_meshes;
            static_meshes.reserve(200);
            for (int i = 0; i < 200; ++i) {
                auto [mg, mt, mr] =
                    make_mesh_box({200.0f + float(i) * 3.0f, 0.0f, 0.0f}, {0.4f, 0.4f, 0.4f}, 0, (i & 3) == 0);
                (void)mg; (void)mt;
                static_meshes.push_back(mr);
            }
            begin_camera_lighting();
            for (MeshRenderer* mr : static_meshes) eval_mesh(mr);
            dyn_tr->set_local_position({-50.0f, 0.0f, 0.0f});
            begin_camera_lighting();
            const uint64_t hits_200_before = object_lights_cache_hits_for_test();
            for (MeshRenderer* mr : static_meshes) eval_mesh(mr);
            const uint64_t hits_200 = object_lights_cache_hits_for_test() - hits_200_before;
            expect(hits_200 >= 170,
                   "ol_cache 512-entry 2-way: 200 static meshes sustain >=85% cross-frame hit rate while local light moves");

            // 5) Regression for stale GPU texture pointer in cached spotlight passes (both explicit Light::cookie
            //    and RenderSettings default spot cookie across reinitialize/resize and eviction/recreation).
            {
                struct TrackedTex final : gfx::Texture {
                    std::unordered_map<const gfx::Texture*, uint64_t>* live = nullptr;
                    explicit TrackedTex(std::unordered_map<const gfx::Texture*, uint64_t>* l) : live(l) {
                        (*live)[this] = alloc_id;
                    }
                    ~TrackedTex() override {
                        if (live) live->erase(this);
                    }
                };
                struct CookieTestDev final : gfx::Device {
                    std::unordered_map<const gfx::Texture*, uint64_t> live_textures;
                    bool is_live(const gfx::Texture* t, uint64_t expected_id) const {
                        auto it = live_textures.find(t);
                        return it != live_textures.end() && it->second == expected_id;
                    }
                    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
                        auto t = std::make_unique<TrackedTex>(&live_textures);
                        t->desc = d;
                        return t;
                    }
                    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
                    void generate_mips(gfx::Texture*) override {}
                    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind, size_t, const void*,
                                                               gfx::BufferUsage) override {
                        return nullptr;
                    }
                    bool update_buffer(gfx::Buffer*, const void*, size_t) override { return true; }
                    bool write_buffer(gfx::Buffer*, size_t, const void*, size_t) override { return true; }
                    uint64_t insert_fence() override { return 1; }
                    bool fence_done(uint64_t) override { return true; }
                    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                                 const gfx::ProgramLayout*) override {
                        return nullptr;
                    }
                    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
                    void target_size(int& w, int& h) const override { w = 960; h = 544; }
                    void set_viewport(const gfx::Viewport&) override {}
                    void set_scissor(const gfx::Viewport&) override {}
                    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
                    void set_constants(gfx::Stage, int, const void*, size_t) override {}
                    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
                    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
                    void draw(const gfx::DrawCall&) override {}
                    void backbuffer_size(int& w, int& h) const override { w = 960; h = 544; }
                    void resize(int, int) override {}
                    void present(int) override {}
                    bool pump_events() override { return true; }
                    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override {
                        return false;
                    }
                    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
                };

                CookieTestDev dev;
                set_device_for_test(&dev);

                auto [sp_go, sp_tr] = make_node({-200.0f, 0.0f, 0.0f});
                sp_tr->set_local_rotation({0.0f, s45, 0.0f, s45});  // +X
                auto* cookie_spot = static_cast<Light*>(track(new Light()));
                cookie_spot->type = Light::Spot;
                cookie_spot->range = 12.0f;
                cookie_spot->spot_angle = 60.0f;
                cookie_spot->intensity = 2.0f;
                sp_go->add_component(cookie_spot);

                auto [sm_go, sm_tr, spot_mesh] = make_mesh_box({-195.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, 0, false);
                (void)sm_go; (void)sm_tr;

                auto* explicit_cookie = static_cast<Texture2D*>(track(new Texture2D()));
                explicit_cookie->reinitialize(8, 8, false, 0xffffffffu);
                cookie_spot->cookie_id = explicit_cookie->instance_id;
                note_light_changed(cookie_spot);

                // (a) Explicit Light::cookie: prime, reinitialize (without apply), reinitialize+apply, and evict.
                begin_camera_lighting();
                const CapturedLights sp1 = eval_mesh(spot_mesh);
                gfx::Texture* gpu1 = explicit_cookie->resident_gpu();
                expect(sp1.add_count == 1 && sp1.add0_kind == AddKind::SpotCookie && gpu1 != nullptr &&
                           sp1.add0_tex0 == gpu1 && dev.is_live(sp1.add0_tex0, sp1.add0_tex0_alloc_id),
                       "spotlight cookie GPU regression: initial explicit cookie uploads and binds live GPU texture");

                // Reinitialize/resize cookie (releases GPU texture without calling apply) + move unrelated point light.
                explicit_cookie->reinitialize(16, 16, false, 0xff00ffffu);
                expect(explicit_cookie->resident_gpu() == nullptr,
                       "spotlight cookie GPU regression: reinitialize releases GPU backing");
                dyn_tr->set_local_position({-51.0f, 0.0f, 0.0f});
                begin_camera_lighting();
                const CapturedLights sp2 = eval_mesh(spot_mesh);
                gfx::Texture* gpu2 = explicit_cookie->resident_gpu();
                expect(sp2.add_count == 1 && gpu2 != nullptr && sp2.add0_tex0 == gpu2 &&
                           dev.is_live(sp2.add0_tex0, sp2.add0_tex0_alloc_id) &&
                           sp2.add0_tex0_alloc_id != sp1.add0_tex0_alloc_id && sp2.add0_ver != sp1.add0_ver,
                       "spotlight cookie GPU regression: reinitialize restores GPU texture and refreshes add.version");

                // Reinitialize + apply (recreates GPU allocation before next camera render) + move unrelated light.
                explicit_cookie->reinitialize(32, 32, false, 0xffff00ffu);
                explicit_cookie->apply(false, false);
                dyn_tr->set_local_position({-52.0f, 0.0f, 0.0f});
                begin_camera_lighting();
                const CapturedLights sp3 = eval_mesh(spot_mesh);
                gfx::Texture* gpu3 = explicit_cookie->resident_gpu();
                expect(sp3.add_count == 1 && gpu3 != nullptr && sp3.add0_tex0 == gpu3 &&
                           dev.is_live(sp3.add0_tex0, sp3.add0_tex0_alloc_id) &&
                           sp3.add0_tex0_alloc_id != sp2.add0_tex0_alloc_id && sp3.add0_ver != sp2.add0_ver,
                       "spotlight cookie GPU regression: reinitialize+apply refreshes add texture and add.version");

                // Simulate cold-LRU eviction (releases GPU texture and marks cold_evicted + dirty) + move unrelated light.
                explicit_cookie->tex.reset();
                explicit_cookie->dirty = true;
                explicit_cookie->cold_evicted = true;
                bump_texture_state_generation();
                dyn_tr->set_local_position({-53.0f, 0.0f, 0.0f});
                begin_camera_lighting();
                const CapturedLights sp4 = eval_mesh(spot_mesh);
                gfx::Texture* gpu4 = explicit_cookie->resident_gpu();
                expect(sp4.add_count == 1 && gpu4 != nullptr && sp4.add0_tex0 == gpu4 &&
                           dev.is_live(sp4.add0_tex0, sp4.add0_tex0_alloc_id) &&
                           sp4.add0_tex0_alloc_id != sp3.add0_tex0_alloc_id && sp4.add0_ver != sp3.add0_ver,
                       "spotlight cookie GPU regression: eviction restores GPU texture and refreshes add.version");

                // Simulate post-gather cold-LRU eviction in the SAME camera frame (before bind-time texture0()):
                // texture0() must re-resolve through cookie->gpu() and never return the freed GPU pointer!
                LightTarget post_lt;
                post_lt.renderer = spot_mesh;
                ScopedLightTarget post_slt(&post_lt);
                const ObjectLights ol_live = object_lights();
                expect(ol_live.add_count == 1, "post-gather eviction: spotlight add light present");
                if (ol_live.add_count == 1) {
                    const LightBlock* lb = ol_live.add[0];
                    const uint64_t before_alloc = lb->tex0_alloc_id;
                    explicit_cookie->tex.reset();
                    explicit_cookie->dirty = true;
                    explicit_cookie->cold_evicted = true;
                    bump_texture_state_generation();
                    gfx::Texture* bound = lb->texture0(nullptr, 0);
                    gfx::Texture* live_gpu = explicit_cookie->resident_gpu();
                    expect(bound != nullptr && bound == live_gpu && dev.is_live(bound, bound->alloc_id) &&
                               bound->alloc_id != before_alloc,
                           "post-gather eviction: LightBlock::texture0() restores live GPU cookie at bind time");

                    // Resident bind-time sampling must also refresh last_used_frame so cold-LRU
                    // eviction cannot reclaim the cookie between binding and draw submission.
                    explicit_cookie->last_used_frame = 0;
                    gfx::Texture* resident_bound = lb->texture0(nullptr, 0);
                    expect(resident_bound == live_gpu && explicit_cookie->last_used_frame != 0,
                           "resident spot cookie: LightBlock::texture0() refreshes last_used_frame");

                    // Mutating filterMode on a spot cookie without reallocating GPU storage must update
                    // sampler0 immediately (same-frame resolve_cookie) and across frames (gather validation),
                    // while keeping Wrap::Clamp for spotlights.
                    const uint64_t spot_ver_before_smp = lb->version;
                    const uint64_t spot_alloc_before_smp = lb->tex0_alloc_id;
                    explicit_cookie->filter = 0;  // Point
                    explicit_cookie->wrap_u = 0;  // Repeat (ignored for spot: stays Clamp)
                    lb->texture0(nullptr, 0);
                    expect(lb->sampler0.filter == gfx::Filter::Point && lb->sampler0.wrap_u == gfx::Wrap::Clamp &&
                               lb->tex0_alloc_id == spot_alloc_before_smp,
                           "spot cookie sampler mutation: resolve_cookie updates filter without GPU realloc");
                    explicit_cookie->filter = 1;  // Bilinear (change again before next camera gather)
                    begin_camera_lighting();
                    const CapturedLights sp_smp = eval_mesh(spot_mesh);
                    expect(sp_smp.add_count == 1 && sp_smp.add0_ver != spot_ver_before_smp &&
                               sp_smp.add0_tex0_alloc_id == spot_alloc_before_smp,
                           "spot cookie sampler mutation: gather invalidates cached add block when sampler changes");
                }

                // (b) RenderSettings default spot cookie (Light::cookie == nullptr): reinitialize & evict.
                cookie_spot->cookie_id = 0;
                auto* rs_cookie = static_cast<Texture2D*>(track(new Texture2D()));
                rs_cookie->reinitialize(8, 8, false, 0xffffffffu);
                const int32_t saved_sc = rs.spot_cookie_id;
                const int32_t saved_def_sc = rs.default_spot_cookie_id;
                rs.spot_cookie_id = rs_cookie->instance_id;
                rs.default_spot_cookie_id = rs_cookie->instance_id;
                rs.changed();
                note_light_changed(cookie_spot);

                begin_camera_lighting();
                const CapturedLights rs1 = eval_mesh(spot_mesh);
                gfx::Texture* rs_gpu1 = rs_cookie->resident_gpu();
                expect(rs1.add_count == 1 && rs_gpu1 != nullptr && rs1.add0_tex0 == rs_gpu1 &&
                           dev.is_live(rs1.add0_tex0, rs1.add0_tex0_alloc_id),
                       "spotlight RenderSettings cookie GPU regression: initial default spot cookie binds live GPU texture");

                rs_cookie->reinitialize(16, 16, false, 0x80ffffffu);
                dyn_tr->set_local_position({-54.0f, 0.0f, 0.0f});
                begin_camera_lighting();
                const CapturedLights rs2 = eval_mesh(spot_mesh);
                gfx::Texture* rs_gpu2 = rs_cookie->resident_gpu();
                expect(rs2.add_count == 1 && rs_gpu2 != nullptr && rs2.add0_tex0 == rs_gpu2 &&
                           dev.is_live(rs2.add0_tex0, rs2.add0_tex0_alloc_id) &&
                           rs2.add0_tex0_alloc_id != rs1.add0_tex0_alloc_id && rs2.add0_ver != rs1.add0_ver,
                       "spotlight RenderSettings cookie GPU regression: reinitialize restores GPU backing and refreshes add.version");

                rs_cookie->tex.reset();
                rs_cookie->dirty = true;
                rs_cookie->cold_evicted = true;
                bump_texture_state_generation();
                dyn_tr->set_local_position({-55.0f, 0.0f, 0.0f});
                begin_camera_lighting();
                const CapturedLights rs3 = eval_mesh(spot_mesh);
                gfx::Texture* rs_gpu3 = rs_cookie->resident_gpu();
                expect(rs3.add_count == 1 && rs_gpu3 != nullptr && rs3.add0_tex0 == rs_gpu3 &&
                           dev.is_live(rs3.add0_tex0, rs3.add0_tex0_alloc_id) &&
                           rs3.add0_tex0_alloc_id != rs2.add0_tex0_alloc_id && rs3.add0_ver != rs2.add0_ver,
                       "spotlight RenderSettings cookie GPU regression: eviction restores GPU backing and refreshes add.version");

                rs.spot_cookie_id = saved_sc;
                rs.default_spot_cookie_id = saved_def_sc;
                rs.changed();

                // (c) Directional light with cookie: ForwardBase exclusion, ForwardAdd DIRECTIONAL_COOKIE,
                //     _LightTexture0 binding/sampler, unity_WorldToLight (ignoring transform scale), cookieSize
                //     updates, texture reinitialize/eviction, shadows interaction, and mixed non-cookie + cookie.
                {
                    constexpr int kDirLayer = 7;
                    constexpr uint32_t kDirLayerMask = 1u << kDirLayer;
                    auto [dm_go, dm_tr, dir_mesh] =
                        make_mesh_box({-300.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, kDirLayer, false);
                    (void)dm_go; (void)dm_tr;

                    auto [dc_go, dc_tr] = make_node({10.0f, 4.0f, -6.0f});
                    dc_tr->set_local_rotation({0.0f, s45, 0.0f, s45});
                    dc_tr->local_scale = {3.0f, 5.0f, 7.0f};  // non-unit scale must be ignored
                    dc_tr->mark_transform_changed();
                    auto* dir_cookie_light = static_cast<Light*>(track(new Light()));
                    dir_cookie_light->type = Light::Directional;
                    dir_cookie_light->color = {0.8f, 0.6f, 0.4f, 1.0f};
                    dir_cookie_light->intensity = 2.0f;
                    dir_cookie_light->cookie_size = 16.0f;
                    dir_cookie_light->culling_mask = kDirLayerMask;
                    dir_cookie_light->shadows = 2;  // Soft shadows + cookie must not crash or corrupt AddKind
                    dc_go->add_component(dir_cookie_light);

                    auto* dir_cookie_tex = static_cast<Texture2D*>(track(new Texture2D()));
                    dir_cookie_tex->wrap_u = 0;  // Repeat
                    dir_cookie_tex->wrap_v = 0;  // Repeat
                    dir_cookie_tex->reinitialize(8, 8, false, 0xffffffffu);
                    dir_cookie_light->cookie_id = dir_cookie_tex->instance_id;
                    note_light_changed(dir_cookie_light);

                    begin_camera_lighting();
#ifndef __vita__
                    std::vector<ForwardShadowLight> fsl;
                    forward_shadow_lights(kDirLayerMask, fsl);
                    expect(fsl.empty(),
                           "directional cookie + shadows: forward_shadow_lights ignores directional light cleanly");
#endif
                    Matrix4 prepass_w2l;
                    expect(prepass_shadow_light(kDirLayerMask, Light::Directional, prepass_w2l) == dir_cookie_light,
                           "directional cookie + shadows: prepass_shadow_light remains functional");

                    LightTarget dir_lt;
                    dir_lt.renderer = dir_mesh;
                    ScopedLightTarget dir_slt(&dir_lt);
                    const ObjectLights ol_dc = object_lights();
                    gfx::Texture* dc_gpu1 = dir_cookie_tex->resident_gpu();
                    expect(ol_dc.base != nullptr && ol_dc.base->light_color[0] == 0.0f &&
                               ol_dc.base->light_color[1] == 0.0f && ol_dc.base->light_color[2] == 0.0f,
                           "directional cookie only: ForwardBase has no main directional light");
                    expect(ol_dc.add_count == 1 && ol_dc.add_kind[0] == AddKind::DirectionalCookie &&
                               ol_dc.add[0] != nullptr && ol_dc.add[0]->directional_cookie &&
                               ol_dc.add[0]->tex0 == dc_gpu1 && ol_dc.add[0]->tex_b0 == nullptr &&
                               dev.is_live(ol_dc.add[0]->tex0, ol_dc.add[0]->tex0_alloc_id) &&
                               ol_dc.add[0]->sampler0.wrap_u == gfx::Wrap::Repeat &&
                               ol_dc.add[0]->sampler0.wrap_v == gfx::Wrap::Repeat,
                           "directional cookie only: ForwardAdd emits DIRECTIONAL_COOKIE with _LightTexture0 and cookie sampler");
                    if (ol_dc.add_count == 1 && ol_dc.add[0]) {
                        const Matrix4 expected_m = directional_world_to_light(
                            Matrix4::trs({10.0f, 4.0f, -6.0f}, {0.0f, s45, 0.0f, s45}, {1, 1, 1}).inverse(), 16.0f);
                        bool mat_ok = true;
                        for (int i = 0; i < 16; ++i)
                            mat_ok = mat_ok && near(ol_dc.add[0]->world_to_light[i], expected_m.m[i]);
                        expect(mat_ok && ol_dc.add[0]->light_pos[3] == 0.0f,
                               "directional cookie: unity_WorldToLight matches orthographic matrix ignoring transform scale");
                    }

                    // Updating cookie_size recomputes unity_WorldToLight and bumps add.version.
                    const uint64_t dc_ver1 = ol_dc.add_count == 1 ? ol_dc.add[0]->version : 0;
                    dir_cookie_light->cookie_size = 32.0f;
                    note_light_changed(dir_cookie_light);
                    begin_camera_lighting();
                    const ObjectLights ol_dc_sz = object_lights();
                    if (ol_dc_sz.add_count == 1 && ol_dc_sz.add[0]) {
                        const Matrix4 expected_m2 = directional_world_to_light(
                            Matrix4::trs({10.0f, 4.0f, -6.0f}, {0.0f, s45, 0.0f, s45}, {1, 1, 1}).inverse(), 32.0f);
                        bool mat_ok = true;
                        for (int i = 0; i < 16; ++i)
                            mat_ok = mat_ok && near(ol_dc_sz.add[0]->world_to_light[i], expected_m2.m[i]);
                        expect(mat_ok && ol_dc_sz.add[0]->version != dc_ver1,
                               "directional cookie: cookieSize change updates unity_WorldToLight and bumps add.version");
                    } else {
                        expect(false, "directional cookie: cookieSize change retains ForwardAdd pass");
                    }

                    // Reinitialize + post-gather eviction restore live GPU texture cleanly.
                    const uint64_t alloc_before_reinit = ol_dc_sz.add_count == 1 ? ol_dc_sz.add[0]->tex0_alloc_id : 0;
                    dir_cookie_tex->reinitialize(16, 16, false, 0xff80ffffu);
                    begin_camera_lighting();
                    const ObjectLights ol_dc_reinit = object_lights();
                    gfx::Texture* dc_gpu2 = dir_cookie_tex->resident_gpu();
                    expect(ol_dc_reinit.add_count == 1 && dc_gpu2 != nullptr &&
                               ol_dc_reinit.add[0]->tex0 == dc_gpu2 &&
                               ol_dc_reinit.add[0]->tex0_alloc_id != alloc_before_reinit &&
                               dev.is_live(ol_dc_reinit.add[0]->tex0, ol_dc_reinit.add[0]->tex0_alloc_id),
                           "directional cookie GPU regression: reinitialize refreshes _LightTexture0");
                    if (ol_dc_reinit.add_count == 1 && ol_dc_reinit.add[0]) {
                        const LightBlock* dlb = ol_dc_reinit.add[0];
                        const uint64_t alloc_pre_evict = dlb->tex0_alloc_id;
                        dir_cookie_tex->tex.reset();
                        dir_cookie_tex->dirty = true;
                        dir_cookie_tex->cold_evicted = true;
                        bump_texture_state_generation();
                        gfx::Texture* rebound = dlb->texture0(nullptr, 0);
                        gfx::Texture* live_dc = dir_cookie_tex->resident_gpu();
                        expect(rebound != nullptr && rebound == live_dc &&
                                   dev.is_live(rebound, rebound->alloc_id) && rebound->alloc_id != alloc_pre_evict,
                               "directional cookie post-gather eviction: texture0() restores live GPU cookie");
                    }

                    // Mutating wrapMode / filterMode on a directional cookie without reallocating GPU storage
                    // must update sampler0 both immediately at bind time (resolve_cookie) and on subsequent
                    // camera renders (cookie_add_valid invalidation).
                    if (ol_dc_reinit.add_count == 1 && ol_dc_reinit.add[0]) {
                        const LightBlock* dlb = ol_dc_reinit.add[0];
                        const uint64_t alloc_before_smp = dlb->tex0_alloc_id;
                        const uint64_t ver_before_smp = dlb->version;
                        dir_cookie_tex->wrap_u = 1;  // Clamp
                        dir_cookie_tex->wrap_v = 1;  // Clamp
                        dir_cookie_tex->filter = 0;  // Point
                        dlb->texture0(nullptr, 0);
                        expect(dlb->tex0_alloc_id == alloc_before_smp &&
                                   dlb->sampler0.wrap_u == gfx::Wrap::Clamp &&
                                   dlb->sampler0.wrap_v == gfx::Wrap::Clamp &&
                                   dlb->sampler0.filter == gfx::Filter::Point,
                               "directional cookie sampler mutation: resolve_cookie updates wrap/filter immediately without GPU realloc");
                        // Now mutate again without calling texture0() and verify next gather() refreshes add block.
                        dir_cookie_tex->wrap_u = 0;  // Repeat
                        dir_cookie_tex->wrap_v = 1;  // Clamp
                        dir_cookie_tex->filter = 1;  // Bilinear
                        begin_camera_lighting();
                        const ObjectLights ol_dc_smp = object_lights();
                        expect(ol_dc_smp.add_count == 1 && ol_dc_smp.add[0] != nullptr &&
                                   ol_dc_smp.add[0]->tex0_alloc_id == alloc_before_smp &&
                                   ol_dc_smp.add[0]->version != ver_before_smp &&
                                   ol_dc_smp.add[0]->sampler0.wrap_u == gfx::Wrap::Repeat &&
                                   ol_dc_smp.add[0]->sampler0.wrap_v == gfx::Wrap::Clamp &&
                                   ol_dc_smp.add[0]->sampler0.filter == gfx::Filter::Bilinear,
                               "directional cookie sampler mutation: gather detects sampler change and refreshes LightBlock");
                    }

                    // OnePass SH-folding exclusion: small mesh with directional cookie keeps ForwardAdd pass.
                    {
                        const ObjectLights ol_op = object_lights(OnePassLightMode::Enabled);
                        expect(ol_op.add_count == 1 && ol_op.add_kind[0] == AddKind::DirectionalCookie &&
                                   ol_op.base != nullptr && ol_op.base->light_color[0] == 0.0f,
                               "directional cookie OnePass: never folded into SH, stays in ForwardAdd");
                    }

                    // ForceVertex fallback: excluded from ForwardBase and ForwardAdd, folded into ambient SH.
                    {
                        const int32_t saved_rm = dir_cookie_light->render_mode;
                        dir_cookie_light->render_mode = Light::ForceVertex;
                        note_light_changed(dir_cookie_light);
                        begin_camera_lighting();
                        const ObjectLights ol_fv = object_lights();
                        const bool sh_nonzero = ol_fv.base &&
                                                (ol_fv.base->sh[0][3] != 0.0f || ol_fv.base->sh[1][3] != 0.0f ||
                                                 ol_fv.base->sh[2][3] != 0.0f);
                        expect(ol_fv.base != nullptr && ol_fv.base->light_color[0] == 0.0f &&
                                   ol_fv.add_count == 0 && sh_nonzero,
                               "directional cookie ForceVertex: excluded from ForwardBase/ForwardAdd and folded into SH");
                        dir_cookie_light->render_mode = saved_rm;
                        note_light_changed(dir_cookie_light);
                        begin_camera_lighting();
                    }

                    // Destroyed directional cookie texture: resolve_cookie() clears tex0 cleanly to nullptr
                    // instead of falling back to the spotlight disc texture.
                    {
                        auto* temp_dc = new Texture2D();
                        temp_dc->reinitialize(4, 4, false, 0xffffffffu);
                        dir_cookie_light->cookie_id = temp_dc->instance_id;
                        note_light_changed(dir_cookie_light);
                        begin_camera_lighting();
                        const ObjectLights ol_tmp = object_lights();
                        expect(ol_tmp.add_count == 1 && ol_tmp.add[0] != nullptr && ol_tmp.add[0]->tex0 != nullptr,
                               "directional cookie destroy test: temporary cookie binds live GPU texture");
                        if (ol_tmp.add_count == 1 && ol_tmp.add[0]) {
                            const LightBlock* tmp_lb = ol_tmp.add[0];
                            temp_dc->tex.reset();
                            retire_object(temp_dc);
                            flush_graveyard();
                            gfx::Texture* resolved = tmp_lb->texture0(nullptr, 0);
                            expect(resolved == nullptr && tmp_lb->tex0 == nullptr &&
                                       tmp_lb->tex0_alloc_id == 0 && tmp_lb->cookie_id == 0,
                                   "destroyed directional cookie: resolve_cookie clears tex0 to nullptr (no spot fallback)");
                        } else {
                            temp_dc->tex.reset();
                            retire_object(temp_dc);
                            flush_graveyard();
                        }
                        dir_cookie_light->cookie_id = dir_cookie_tex->instance_id;
                        note_light_changed(dir_cookie_light);
                        begin_camera_lighting();
                    }

                    // Mixed scene: dimmer non-cookie directional light + brighter cookie directional light.
                    auto [dn_go, dn_tr] = make_node({0, 0, 0});
                    (void)dn_tr;
                    auto* dir_plain = static_cast<Light*>(track(new Light()));
                    dir_plain->type = Light::Directional;
                    dir_plain->color = {0.2f, 0.3f, 0.5f, 1.0f};
                    dir_plain->intensity = 1.0f;
                    dir_plain->culling_mask = kDirLayerMask;
                    dn_go->add_component(dir_plain);
                    note_light_changed(dir_plain);
                    begin_camera_lighting();
                    const ObjectLights ol_mixed = object_lights();
                    expect(ol_mixed.base != nullptr && near(ol_mixed.base->light_color[0], 0.2f) &&
                               near(ol_mixed.base->light_color[1], 0.3f) && near(ol_mixed.base->light_color[2], 0.5f),
                           "mixed directional lights: non-cookie directional becomes ForwardBase main light");
                    expect(ol_mixed.add_count == 1 && ol_mixed.add_kind[0] == AddKind::DirectionalCookie &&
                               ol_mixed.add[0]->directional_cookie &&
                               near(ol_mixed.add[0]->light_color[0], 1.6f),
                           "mixed directional lights: cookie directional stays in ForwardAdd as DIRECTIONAL_COOKIE");

                    // Clearing the cookie moves the brighter directional light back into ForwardBase.
                    dir_cookie_light->cookie_id = 0;
                    note_light_changed(dir_cookie_light);
                    begin_camera_lighting();
                    const ObjectLights ol_cleared = object_lights();
                    expect(ol_cleared.base != nullptr && near(ol_cleared.base->light_color[0], 1.6f) &&
                               ol_cleared.add_count == 1 && ol_cleared.add_kind[0] == AddKind::Directional,
                           "directional cookie cleared: brighter directional returns to ForwardBase");

                    // Cubemap texture (dimension 4) on a directional light is not a 2D directional cookie.
                    auto* fake_cube = static_cast<Cubemap*>(track(new Cubemap()));
                    dir_cookie_light->cookie_id = fake_cube->instance_id;
                    note_light_changed(dir_cookie_light);
                    begin_camera_lighting();
                    const ObjectLights ol_cube = object_lights();
                    expect(ol_cube.base != nullptr && near(ol_cube.base->light_color[0], 1.6f) &&
                               ol_cube.add_count == 1 && ol_cube.add_kind[0] == AddKind::Directional,
                           "directional light with cubemap cookie ignores non-2D texture");

                    // Mutating a RenderTexture's dimension in-place (Cube <-> 2D) on the same texture object
                    // must invalidate gather(), dir_cookie_layer_mask, and ForwardBase/ForwardAdd assignment
                    // in both directions, even when the directional light was previously in ForwardBase (add_ready=false).
                    {
                        constexpr int kRtDirLayer = 8;
                        constexpr uint32_t kRtDirMask = 1u << kRtDirLayer;
                        auto [rm_go, rm_tr, rt_mesh] =
                            make_mesh_box({-320.0f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}, kRtDirLayer, false);
                        (void)rm_go; (void)rm_tr;
                        auto [rd_go, rd_tr] = make_node({0, 0, 0});
                        (void)rd_tr;
                        auto* rt_dir = static_cast<Light*>(track(new Light()));
                        rt_dir->type = Light::Directional;
                        rt_dir->color = {0.5f, 0.7f, 0.9f, 1.0f};
                        rt_dir->intensity = 1.0f;
                        rt_dir->culling_mask = kRtDirMask;
                        rd_go->add_component(rt_dir);

                        auto* rt_cookie = static_cast<RenderTexture*>(track(new RenderTexture()));
                        rt_cookie->width = 8;
                        rt_cookie->height = 8;
                        rt_cookie->dimension = 4;  // Start as non-2D Cube
                        rt_dir->cookie_id = rt_cookie->instance_id;
                        note_light_changed(rt_dir);

                        LightTarget rt_lt;
                        rt_lt.renderer = rt_mesh;
                        ScopedLightTarget rt_slt(&rt_lt);

                        // Step 1: non-2D RenderTexture -> ForwardBase main light, add_ready=false, no directional add.
                        begin_camera_lighting();
                        const uint64_t ep_cube1 = lighting_global_epoch_for_test();
                        const ObjectLights ol_rt_cube1 = object_lights();
                        expect(!layer_has_directional_add_lights(kRtDirLayer) && ol_rt_cube1.base != nullptr &&
                                   near(ol_rt_cube1.base->light_color[0], 0.5f) && ol_rt_cube1.add_count == 0,
                               "RenderTexture cookie dimension=4: treated as non-cookie ForwardBase light");

                        // Step 2: mutate same RenderTexture to dimension=2 (without changing cookie_id or note_light_changed).
                        rt_cookie->dimension = 2;
                        begin_camera_lighting();
                        const ObjectLights ol_rt_2d = object_lights();
                        const uint64_t ep_2d = lighting_global_epoch_for_test();
                        expect(ep_2d > ep_cube1 && layer_has_directional_add_lights(kRtDirLayer) &&
                                   ol_rt_2d.base != nullptr && ol_rt_2d.base->light_color[0] == 0.0f &&
                                   ol_rt_2d.add_count == 1 && ol_rt_2d.add_kind[0] == AddKind::DirectionalCookie,
                               "RenderTexture cookie dimension 4->2: immediately activates DIRECTIONAL_COOKIE and dir_cookie_layer_mask");

                        // Step 3: mutate same RenderTexture back to dimension=3 (3D, non-2D).
                        rt_cookie->dimension = 3;
                        begin_camera_lighting();
                        const ObjectLights ol_rt_3d = object_lights();
                        const uint64_t ep_3d = lighting_global_epoch_for_test();
                        expect(ep_3d > ep_2d && !layer_has_directional_add_lights(kRtDirLayer) &&
                                   ol_rt_3d.base != nullptr && near(ol_rt_3d.base->light_color[0], 0.5f) &&
                                   ol_rt_3d.add_count == 0,
                               "RenderTexture cookie dimension 2->3: immediately reverts to ForwardBase and clears dir_cookie_layer_mask");

                        rt_dir->cookie_id = 0;
                        rt_cookie->color.reset();
                        rt_cookie->depth.reset();
                    }

                    dir_cookie_light->cookie_id = 0;
                    dir_cookie_tex->tex.reset();
                }

                // Release GPU textures while `dev` is still alive before tearing down `CookieTestDev`.
                explicit_cookie->tex.reset();
                rs_cookie->tex.reset();
                set_device_for_test(nullptr);
                begin_camera_lighting();
            }

            cleanup();
        }
        set_pixel_light_count(saved_plc);
    }

    std::printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
    return g_failures ? 1 : 0;
}
