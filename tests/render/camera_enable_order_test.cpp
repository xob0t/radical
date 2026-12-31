// Headless tests of equal-depth Camera ordering (Unity's RenderManager::AddCamera semantics):
// equal-depth cameras render and appear in player::cameras() in enable order (stamped on
// activation/enable and re-inserted on Camera.depth assignment), rather than creation order.
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/renderer.h"
#include "scripting/icalls.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

struct CamObj {
    GameObject* go;
    Transform* tr;
    Camera* cam;
};

CamObj make_cam(bool active, float depth = -1.0f, bool enabled = true) {
    CamObj o;
    o.go = new GameObject();
    o.go->set_active_self(active);
    o.tr = new Transform();
    o.go->add_component(o.tr);
    o.cam = new Camera();
    o.cam->depth = depth;
    o.cam->enabled = enabled;
    o.go->add_component(o.cam);
    return o;
}

std::vector<Camera*> active_order_from_player() {
    std::vector<Camera*> out;
    for (Camera* c : player::cameras()) {
        if (camera_is_active_and_enabled(c)) out.push_back(c);
    }
    return out;
}

std::vector<Camera*> g_seen_cameras;

void capture_before_cameras(const std::vector<Camera*>& sorted) { g_seen_cameras = sorted; }

std::vector<Camera*> render_sort_order(const std::vector<Camera*>& input) {
    g_seen_cameras.clear();
    render::RenderProbeHooks probe;
    probe.before_cameras = &capture_before_cameras;
    render::set_render_probe_hooks(probe);
    render::set_device_for_test(nullptr);
    render::CameraHooks hooks;
    render::render_frame_cameras(input, hooks, "camera_enable_order_test");
    render::set_render_probe_hooks({});
    return g_seen_cameras;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. CamA created first (inactive) vs CamB created second (active), equal depth -1:
    //    activating CamA later places CamA after CamB in both player::cameras() and render_frame_cameras().
    CamObj a = make_cam(false, -1.0f);
    CamObj b = make_cam(true, -1.0f);
    expect(a.cam->enable_order == 0 && b.cam->enable_order > 0,
           "inactive camera starts with enable_order 0 while active camera is stamped");

    player::set_active(a.go, true);
    expect(a.cam->enable_order > b.cam->enable_order,
           "activating earlier-created inactive camera stamps higher enable_order than already-active camera");

    std::vector<Camera*> order = active_order_from_player();
    expect(order.size() == 2 && order[0] == b.cam && order[1] == a.cam,
           "player::cameras() orders equal-depth cameras by enable_order (B before A)");

    // Pass cameras in creation order {a, b} to render_frame_cameras() and verify it sorts by enable_order.
    std::vector<Camera*> rendered = render_sort_order({a.cam, b.cam});
    expect(rendered.size() == 2 && rendered[0] == b.cam && rendered[1] == a.cam,
           "render_frame_cameras() orders equal-depth cameras by enable_order (B before A)");

    // 2. Disabling and re-enabling B via Behaviour.enabled moves B after A.
    player::set_behaviour_enabled(b.cam, false);
    expect(b.cam->enable_order == 0, "disabling camera clears enable_order to 0");
    player::set_behaviour_enabled(b.cam, true);
    order = active_order_from_player();
    expect(order.size() == 2 && order[0] == a.cam && order[1] == b.cam,
           "re-enabled camera moves after previously enabled equal-depth camera (A before B)");

    // 3. Deactivating and reactivating A via GameObject.SetActive moves A after B.
    player::set_active(a.go, false);
    expect(a.cam->enable_order == 0, "deactivating camera GameObject clears enable_order to 0");
    player::set_active(a.go, true);
    order = active_order_from_player();
    expect(order.size() == 2 && order[0] == b.cam && order[1] == a.cam,
           "reactivated camera GameObject moves after already-active camera (B before A)");

    // 4. Reparenting B under an inactive parent and back moves B after A.
    auto* holder = new GameObject();
    holder->add_component(new Transform());
    holder->set_active_self(false);
    player::set_parent(b.tr, holder->transform(), false);
    expect(b.cam->enable_order == 0, "reparenting under inactive parent clears enable_order");
    player::set_parent(b.tr, nullptr, false);
    order = active_order_from_player();
    expect(order.size() == 2 && order[0] == a.cam && order[1] == b.cam,
           "reparenting back to active root moves B after A");

    // 5. Setting Camera.depth (even to the same value) re-inserts at the end of its depth bucket.
    auto set_depth = reinterpret_cast<void (*)(intptr_t, float)>(
        icalls::registered_for_test("UnityEngine.Camera::set_depth_Injected(System.IntPtr,System.Single)"));
    expect(set_depth != nullptr, "Camera::set_depth_Injected icall is registered");
    if (set_depth) {
        set_depth(intptr_t(a.cam), -1.0f);
        order = active_order_from_player();
        expect(order.size() == 2 && order[0] == b.cam && order[1] == a.cam,
               "setting Camera.depth to same value moves camera to end of its depth bucket");

        set_depth(intptr_t(a.cam), -2.0f);
        order = active_order_from_player();
        expect(order.size() == 2 && order[0] == a.cam && order[1] == b.cam,
               "explicit lower depth still sorts ahead of higher depth");

        set_depth(intptr_t(a.cam), -1.0f);
        order = active_order_from_player();
        expect(order.size() == 2 && order[0] == b.cam && order[1] == a.cam,
               "restoring equal depth places camera after existing equal-depth cameras");
    }

    // 6. Activating an inactive parent containing two sibling cameras stamps them in forward hierarchy order.
    auto* group = new GameObject();
    group->add_component(new Transform());
    group->set_active_self(false);
    CamObj c0 = make_cam(true, -1.0f);
    CamObj c1 = make_cam(true, -1.0f);
    player::set_parent(c0.tr, group->transform(), false);
    player::set_parent(c1.tr, group->transform(), false);
    expect(c0.cam->enable_order == 0 && c1.cam->enable_order == 0,
           "cameras under inactive group have enable_order 0");
    player::set_active(group, true);
    order = active_order_from_player();
    expect(order.size() == 4 && order[0] == b.cam && order[1] == a.cam && order[2] == c0.cam && order[3] == c1.cam,
           "activating parent stamps sibling cameras in forward hierarchy order (Child0 before Child1)");

    // 7. Scene-load pass 2 simulation: reset + sync in serialized file order overrides creation order.
    player::set_active(c0.go, false);
    for (Camera* c : {c1.cam, c0.cam, a.cam, b.cam}) {
        reset_camera_enable_order(c);
        sync_camera_enable_order(c);
    }
    expect(c0.cam->enable_order == 0, "scene-load sync leaves inactive camera at enable_order 0");
    order = active_order_from_player();
    expect(order.size() == 3 && order[0] == c1.cam && order[1] == a.cam && order[2] == b.cam,
           "scene-load file-order sync orders initially-active equal-depth cameras by file order");

    // 8. Retiring an active camera clears enable_order to 0.
    retire_object(c1.cam);
    expect(c1.cam->enable_order == 0, "retiring camera clears enable_order to 0");
    flush_graveyard();

    return g_failures ? 1 : 0;
}
