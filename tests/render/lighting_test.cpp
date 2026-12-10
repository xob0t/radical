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

    std::printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
    return g_failures ? 1 : 0;
}
