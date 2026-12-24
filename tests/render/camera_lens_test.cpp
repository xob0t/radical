// Camera lens icalls (bindings/camera.cpp), which Cinemachine sets every frame: the clip planes, physical properties
// and lens shift, by their icalls; and what they do to the projection (render::camera_projection). Headless.
#include <cmath>
#include <cstdio>

#include "core/object.h"
#include "render/camera.h"
#include "render/renderer.h"
#include "scripting/icalls.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    return reinterpret_cast<F>(icalls::registered_for_test(name));
}

bool near_eq(float a, float b) { return std::fabs(a - b) < 1e-4f; }

}  // namespace

int main() {
    using SetF = void (*)(intptr_t, float);
    using GetF = float (*)(intptr_t);
    using SetB = void (*)(intptr_t, bool);
    using GetB = bool (*)(intptr_t);
    using SetV = void (*)(intptr_t, const Vector2*);
    using GetV = void (*)(intptr_t, Vector2*);
    auto set_near = icall<SetF>("UnityEngine.Camera::set_nearClipPlane_Injected(System.IntPtr,System.Single)");
    auto get_near = icall<GetF>("UnityEngine.Camera::get_nearClipPlane_Injected(System.IntPtr)");
    auto set_far = icall<SetF>("UnityEngine.Camera::set_farClipPlane_Injected(System.IntPtr,System.Single)");
    auto get_far = icall<GetF>("UnityEngine.Camera::get_farClipPlane_Injected(System.IntPtr)");
    auto set_phys = icall<SetB>("UnityEngine.Camera::set_usePhysicalProperties_Injected(System.IntPtr,System.Boolean)");
    auto get_phys = icall<GetB>("UnityEngine.Camera::get_usePhysicalProperties_Injected(System.IntPtr)");
    auto set_shift = icall<SetV>("UnityEngine.Camera::set_lensShift_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto get_shift = icall<GetV>("UnityEngine.Camera::get_lensShift_Injected(System.IntPtr,UnityEngine.Vector2&)");
    if (!set_near || !get_near || !set_far || !get_far || !set_phys || !get_phys || !set_shift || !get_shift) {
        expect(false, "the lens icalls are registered");
        return 1;
    }
    auto* cam = new Camera();
    const auto self = reinterpret_cast<intptr_t>(cam);
    expect(!cam->orthographic, "a new camera defaults to perspective, as Unity's does");

    set_near(self, 0.1f);
    set_far(self, 5000.0f);
    expect(near_eq(get_near(self), 0.1f) && near_eq(get_far(self), 5000.0f), "near and far clip planes: set and read back");
    // A perspective projection's depth row: z' = -(far + near) / (far - near) z - 2 * far * near / (far - near).
    render::Matrix4 pp = render::camera_projection(cam);
    expect(near_eq(pp.at(2, 2), -5000.1f / 4999.9f) && near_eq(pp.at(2, 3), -2.0f * 5000.0f * 0.1f / 4999.9f),
           "the perspective projection uses the new clip planes");
    // An orthographic projection's depth row: z' = -2 / (far - near) z - (far + near) / (far - near).
    cam->orthographic = true;
    render::Matrix4 p = render::camera_projection(cam);
    expect(near_eq(p.at(2, 2), -2.0f / 4999.9f) && near_eq(p.at(2, 3), -5000.1f / 4999.9f),
           "the orthographic projection uses the new clip planes");

    const Vector2 shift{0.25f, -0.5f};
    set_shift(self, &shift);
    Vector2 got{0, 0};
    get_shift(self, &got);
    expect(near_eq(got.x, 0.25f) && near_eq(got.y, -0.5f) && !get_phys(self), "lens shift: kept; physical off by default");
    cam->orthographic = false;
    render::Matrix4 plain = render::camera_projection(cam);
    expect(near_eq(plain.at(0, 2), 0.0f) && near_eq(plain.at(1, 2), 0.0f),
           "a perspective camera without physical properties: no shift");
    set_phys(self, true);
    render::Matrix4 shifted = render::camera_projection(cam);
    expect(get_phys(self) && near_eq(shifted.at(0, 2), 0.5f) && near_eq(shifted.at(1, 2), -1.0f) &&
               near_eq(shifted.at(0, 0), plain.at(0, 0)),
           "a physical perspective camera: the view moves by twice the lens shift in clip space");
    cam->orthographic = true;
    render::Matrix4 ortho = render::camera_projection(cam);
    expect(near_eq(ortho.at(0, 2), 0.0f) && near_eq(ortho.at(1, 2), 0.0f), "an orthographic camera ignores the lens shift");

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
