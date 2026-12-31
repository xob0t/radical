// Headless tests of what Canvas.renderMode and Canvas.worldCamera return (render/ui.h): a nested canvas answers with
// its root canvas's mode and camera, whatever it has serialized, so a GraphicRaycaster on it raycasts through the
// root's camera; a root canvas, or one taken out of its parent, answers with its own.
#include <cmath>
#include <cstdio>

#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

struct Node {
    GameObject* go;
    RectTransform* rt;
    render::Canvas* canvas;
};

Node canvas_node(RectTransform* parent, int32_t mode, Camera* cam) {
    Node n;
    n.go = new GameObject();
    n.rt = new RectTransform();
    n.go->add_component(n.rt);
    n.canvas = new render::Canvas();
    n.canvas->render_mode = mode;
    n.canvas->world_camera = cam;
    n.go->add_component(n.canvas);
    if (parent) n.rt->set_parent(parent, false);
    return n;
}

}  // namespace

RADICAL_TEST_MAIN() {
    auto* cam = new Camera();
    auto* other = new Camera();
    auto* cam_go = new GameObject();
    cam_go->add_component(cam);
    auto* other_go = new GameObject();
    other_go->add_component(other);

    // A Screen Space - Camera root, a nested canvas serialized as World Space without a camera under it, and one
    // more nested canvas with a camera of its own under a plain child.
    Node root = canvas_node(nullptr, 1, cam);
    Node nested = canvas_node(root.rt, 2, nullptr);
    auto* plain_go = new GameObject();
    auto* plain = new RectTransform();
    plain_go->add_component(plain);
    plain->set_parent(nested.rt, false);
    Node deep = canvas_node(plain, 0, other);

    expect(root.canvas->effective_render_mode() == 1 && root.canvas->effective_world_camera() == cam,
           "a root canvas answers with its own mode and camera");
    expect(nested.canvas->effective_render_mode() == 1, "a nested canvas answers with the root's mode");
    expect(nested.canvas->effective_world_camera() == cam, "a nested canvas answers with the root's camera");
    expect(deep.canvas->effective_render_mode() == 1 && deep.canvas->effective_world_camera() == cam,
           "a canvas nested deeper, with a camera of its own, answers with the root's");

    // Out of its parent it is a root again, with its own values.
    nested.rt->set_parent(nullptr, false);
    expect(nested.canvas->effective_render_mode() == 2 && nested.canvas->effective_world_camera() == nullptr,
           "a canvas taken out of its parent answers with its own mode and camera");
    expect(deep.canvas->effective_render_mode() == 2,
           "a canvas under it follows its new root");

    // Reparenting under a new root canvas invalidates cached root_canvas().
    Node root2 = canvas_node(nullptr, 1, other);
    nested.rt->set_parent(root2.rt, false);
    expect(nested.canvas->effective_render_mode() == 1 && nested.canvas->effective_world_camera() == other,
           "reparenting a nested canvas under another root updates cached root_canvas()");
    expect(deep.canvas->effective_render_mode() == 1 && deep.canvas->effective_world_camera() == other,
           "a deeper nested canvas follows the reparented ancestor's new root");

    // Disabled root Canvas remains rootCanvas for active nested descendants; disabled mid Canvas detaches
    // from its own parent (isRootCanvas=true, rootCanvas=self) while descendants below stop at it.
    player::set_behaviour_enabled(root2.canvas, false);
    expect(!nested.canvas->is_root_canvas() && nested.canvas->root_canvas() == root2.canvas &&
               !deep.canvas->is_root_canvas() && deep.canvas->root_canvas() == root2.canvas,
           "disabled root Canvas remains rootCanvas for active nested descendants");
    player::set_behaviour_enabled(root2.canvas, true);
    player::set_behaviour_enabled(nested.canvas, false);
    expect(nested.canvas->is_root_canvas() && nested.canvas->root_canvas() == nested.canvas &&
               !deep.canvas->is_root_canvas() && deep.canvas->root_canvas() == nested.canvas,
           "disabled nested Canvas reports itself as rootCanvas and children below stop at it");
    player::set_behaviour_enabled(nested.canvas, true);

    // Regression test (PR #992 B1): an active overrideSorting=true leaf Canvas under a disabled nested
    // Canvas (serialized with renderMode=0 / worldCamera=null) must NOT be drawn as either a camera canvas
    // or a spurious overlay canvas while its ancestor Canvas is disabled.
    {
        Node b1_root = canvas_node(nullptr, 1, cam);
        Node b1_mid = canvas_node(b1_root.rt, 0, nullptr);
        Node b1_leaf = canvas_node(b1_mid.rt, 0, nullptr);
        b1_leaf.canvas->override_sorting = true;
        auto has_canvas = [](const std::vector<render::Canvas*>& list, render::Canvas* target) {
            for (render::Canvas* item : list)
                if (item == target) return true;
            return false;
        };
        expect(has_canvas(render::canvases_for_camera(cam), b1_leaf.canvas) &&
                   !has_canvas(render::sorted_overlay_canvases(), b1_leaf.canvas),
               "active overrideSorting leaf under enabled camera hierarchy is drawn by root camera only");
        player::set_behaviour_enabled(b1_mid.canvas, false);
        expect(!has_canvas(render::canvases_for_camera(cam), b1_leaf.canvas) &&
                   !has_canvas(render::sorted_overlay_canvases(), b1_leaf.canvas),
               "active overrideSorting leaf under disabled nested Canvas appears in neither camera nor overlay lists");
        player::set_behaviour_enabled(b1_mid.canvas, true);
        expect(has_canvas(render::canvases_for_camera(cam), b1_leaf.canvas) &&
                   !has_canvas(render::sorted_overlay_canvases(), b1_leaf.canvas),
               "re-enabling nested Canvas restores overrideSorting leaf to camera list");
    }
    root2.go->set_active_self(false);
    expect(nested.canvas->is_root_canvas() && nested.canvas->root_canvas() == nested.canvas &&
               deep.canvas->is_root_canvas() && deep.canvas->root_canvas() == deep.canvas,
           "inactive root GameObject makes inactive nested canvases report themselves as rootCanvas");
    root2.go->set_active_self(true);
    expect(!nested.canvas->is_root_canvas() && nested.canvas->root_canvas() == root2.canvas,
           "reactivating root GameObject restores nested rootCanvas");

    // ScreenSpaceCamera with null worldCamera reports ScreenSpaceOverlay (0), restoring 1 once assigned.
    Node cam_null = canvas_node(nullptr, 1, nullptr);
    expect(cam_null.canvas->effective_render_mode() == 0,
           "ScreenSpaceCamera with null worldCamera reports ScreenSpaceOverlay (0)");
    cam_null.canvas->world_camera = cam;
    expect(cam_null.canvas->effective_render_mode() == 1,
           "assigning worldCamera restores ScreenSpaceCamera (1)");

    // WorldSpace Canvas.renderingDisplaySize returns the canvas's own RectTransform size (root and nested).
    Node world_root = canvas_node(nullptr, 2, cam);
    world_root.rt->size_delta = {200.0f, 100.0f};
    Node world_child = canvas_node(world_root.rt, 0, nullptr);
    world_child.rt->size_delta = {80.0f, 40.0f};
    const Vector2 wr_rds = world_root.canvas->rendering_display_size();
    const Vector2 wc_rds = world_child.canvas->rendering_display_size();
    expect(wr_rds.x == 200.0f && wr_rds.y == 100.0f && wc_rds.x == 80.0f && wc_rds.y == 40.0f,
           "WorldSpace renderingDisplaySize returns each canvas's own RectTransform rect size");

    // Canvas icall conformance: defaults, clamping, int16 sortingOrder, overrideSorting lifecycle, setter forwarding.
    auto icall = [](const char* name) { return icalls::registered_for_test(name); };
    auto ptr = [](Object* o) { return reinterpret_cast<intptr_t>(o); };
    auto set_os = reinterpret_cast<void (*)(intptr_t, bool)>(
        icall("UnityEngine.Canvas::set_overrideSorting_Injected(System.IntPtr,System.Boolean)"));
    auto get_os = reinterpret_cast<bool (*)(intptr_t)>(
        icall("UnityEngine.Canvas::get_overrideSorting_Injected(System.IntPtr)"));
    auto set_so = reinterpret_cast<void (*)(intptr_t, int32_t)>(
        icall("UnityEngine.Canvas::set_sortingOrder_Injected(System.IntPtr,System.Int32)"));
    auto get_so = reinterpret_cast<int32_t (*)(intptr_t)>(
        icall("UnityEngine.Canvas::get_sortingOrder_Injected(System.IntPtr)"));
    auto set_sf = reinterpret_cast<void (*)(intptr_t, float)>(
        icall("UnityEngine.Canvas::set_scaleFactor_Injected(System.IntPtr,System.Single)"));
    auto get_sf = reinterpret_cast<float (*)(intptr_t)>(
        icall("UnityEngine.Canvas::get_scaleFactor_Injected(System.IntPtr)"));
    auto set_rppu = reinterpret_cast<void (*)(intptr_t, float)>(
        icall("UnityEngine.Canvas::set_referencePixelsPerUnit_Injected(System.IntPtr,System.Single)"));
    auto get_rppu = reinterpret_cast<float (*)(intptr_t)>(
        icall("UnityEngine.Canvas::get_referencePixelsPerUnit_Injected(System.IntPtr)"));
    auto set_pd = reinterpret_cast<void (*)(intptr_t, float)>(
        icall("UnityEngine.Canvas::set_planeDistance_Injected(System.IntPtr,System.Single)"));
    auto get_pd = reinterpret_cast<float (*)(intptr_t)>(
        icall("UnityEngine.Canvas::get_planeDistance_Injected(System.IntPtr)"));
    auto set_mode = reinterpret_cast<void (*)(intptr_t, int32_t)>(
        icall("UnityEngine.Canvas::set_renderMode_Injected(System.IntPtr,UnityEngine.RenderMode)"));
    auto set_cam = reinterpret_cast<void (*)(intptr_t, intptr_t)>(
        icall("UnityEngine.Canvas::set_worldCamera_Injected(System.IntPtr,System.IntPtr)"));
    auto set_nsgs = reinterpret_cast<void (*)(intptr_t, float)>(
        icall("UnityEngine.Canvas::set_normalizedSortingGridSize_Injected(System.IntPtr,System.Single)"));
    auto get_nsgs = reinterpret_cast<float (*)(intptr_t)>(
        icall("UnityEngine.Canvas::get_normalizedSortingGridSize_Injected(System.IntPtr)"));

    expect(set_os && get_os && set_so && get_so && set_sf && get_sf && set_rppu && get_rppu && set_pd && get_pd &&
               set_mode && set_cam && set_nsgs && get_nsgs,
           "Canvas icalls registered");
    if (set_os && get_os && set_so && get_so && set_sf && get_sf && set_rppu && get_rppu && set_pd && get_pd &&
        set_mode && set_cam && set_nsgs && get_nsgs) {
        Node c_root = canvas_node(nullptr, 1, cam);
        Node c_sub = canvas_node(c_root.rt, 0, nullptr);

        // overrideSorting ignored on root, stored on nested, retained on unnest.
        set_os(ptr(c_root.canvas), true);
        expect(!get_os(ptr(c_root.canvas)), "set_overrideSorting is ignored on a root Canvas");
        set_os(ptr(c_sub.canvas), true);
        expect(get_os(ptr(c_sub.canvas)), "set_overrideSorting works on a nested Canvas");
        set_os(ptr(c_sub.canvas), false);

        // sortingOrder int16 wrap & inheritance.
        set_so(ptr(c_root.canvas), 40000);
        expect(get_so(ptr(c_root.canvas)) == -25536 && get_so(ptr(c_sub.canvas)) == -25536,
               "sortingOrder wraps as int16 and nested inherits root sortingOrder");
        set_so(ptr(c_root.canvas), -40000);
        expect(get_so(ptr(c_root.canvas)) == 25536, "negative sortingOrder overflow wraps as int16");
        set_so(ptr(c_root.canvas), 10);
        set_so(ptr(c_sub.canvas), 40);
        expect(get_so(ptr(c_sub.canvas)) == 10, "nested without overrideSorting returns root sortingOrder");
        set_os(ptr(c_sub.canvas), true);
        expect(get_so(ptr(c_sub.canvas)) == 40, "nested with overrideSorting returns its own sortingOrder");

        // scaleFactor clamping (min 1e-4) and nested inheritance without setter forwarding.
        set_sf(ptr(c_root.canvas), 0.0f);
        expect(std::fabs(get_sf(ptr(c_root.canvas)) - 1e-4f) < 1e-7f, "scaleFactor 0 clamps to 1e-4");
        set_sf(ptr(c_root.canvas), -2.0f);
        expect(std::fabs(get_sf(ptr(c_root.canvas)) - 1e-4f) < 1e-7f, "negative scaleFactor clamps to 1e-4");
        set_sf(ptr(c_root.canvas), 2.0f);
        set_sf(ptr(c_sub.canvas), 5.0f);
        expect(get_sf(ptr(c_root.canvas)) == 2.0f && get_sf(ptr(c_sub.canvas)) == 2.0f,
               "nested scaleFactor getter returns root's and setter does not overwrite root");

        // planeDistance getter inherits root without setter forwarding.
        set_pd(ptr(c_root.canvas), 25.0f);
        set_pd(ptr(c_sub.canvas), 42.0f);
        expect(get_pd(ptr(c_root.canvas)) == 25.0f && get_pd(ptr(c_sub.canvas)) == 25.0f,
               "nested planeDistance getter returns root's and setter does not overwrite root");

        // renderMode, worldCamera, referencePixelsPerUnit forward writes to rootCanvas.
        set_rppu(ptr(c_sub.canvas), 75.0f);
        set_cam(ptr(c_sub.canvas), ptr(other));
        set_mode(ptr(c_sub.canvas), 0);
        expect(get_rppu(ptr(c_root.canvas)) == 75.0f && get_rppu(ptr(c_sub.canvas)) == 75.0f &&
                   c_root.canvas->world_camera == other && c_root.canvas->render_mode == 0,
               "nested referencePixelsPerUnit, worldCamera, and renderMode forward writes to rootCanvas");

        // normalizedSortingGridSize default 0.1f and clamping.
        expect(std::fabs(get_nsgs(ptr(c_root.canvas)) - 0.1f) < 1e-6f, "normalizedSortingGridSize defaults to 0.1");
        set_nsgs(ptr(c_root.canvas), 0.01f);
        expect(std::fabs(get_nsgs(ptr(c_root.canvas)) - 0.01f) < 1e-6f, "normalizedSortingGridSize accepts 0.01");
        set_nsgs(ptr(c_root.canvas), 0.0f);
        expect(std::fabs(get_nsgs(ptr(c_root.canvas)) - 0.1f) < 1e-6f, "normalizedSortingGridSize 0 resets to 0.1");
        set_nsgs(ptr(c_root.canvas), -1.0f);
        expect(std::fabs(get_nsgs(ptr(c_root.canvas)) - 0.1f) < 1e-6f, "normalizedSortingGridSize <0 resets to 0.1");
        set_nsgs(ptr(c_root.canvas), 2.0f);
        expect(get_nsgs(ptr(c_root.canvas)) == 1.0f, "normalizedSortingGridSize >1 clamps to 1.0");

        // Regression test (PR #992 review): setting scaleFactor on an inactive nested canvas (render_mode=0)
        // must NOT overwrite its RectTransform anchors, pivot, sizeDelta, position, or localScale even though
        // managed isRootCanvas returns true while inactive. Also verify overrideSorting is ignored while inactive.
        auto update_rt = reinterpret_cast<void (*)(intptr_t, bool)>(
            icall("UnityEngine.Canvas::UpdateCanvasRectTransform_Injected(System.IntPtr,System.Boolean)"));
        expect(update_rt != nullptr, "UpdateCanvasRectTransform icall registered");
        if (update_rt) {
            player::state.screen_width = 1280;
            player::state.screen_height = 720;
            Node ov_root = canvas_node(nullptr, 0, nullptr);
            Node popup = canvas_node(ov_root.rt, 0, nullptr);
            popup.rt->anchor_min = {0.2f, 0.3f};
            popup.rt->anchor_max = {0.8f, 0.9f};
            popup.rt->pivot = {0.25f, 0.75f};
            popup.rt->size_delta = {120.0f, 64.0f};
            popup.rt->anchored_position = {14.0f, -18.0f};
            popup.rt->local_position = {14.0f, -18.0f, 5.0f};
            popup.rt->local_scale = {1.5f, 0.75f, 1.0f};
            popup.go->set_active_self(false);
            expect(popup.canvas->is_root_canvas() && popup.canvas->has_ancestor_canvas(),
                   "inactive nested canvas reports isRootCanvas=true but has_ancestor_canvas=true");
            set_sf(ptr(popup.canvas), 0.5f);
            update_rt(ptr(popup.canvas), true);
            expect(popup.rt->anchor_min.x == 0.2f && popup.rt->anchor_min.y == 0.3f &&
                       popup.rt->anchor_max.x == 0.8f && popup.rt->anchor_max.y == 0.9f &&
                       popup.rt->pivot.x == 0.25f && popup.rt->pivot.y == 0.75f &&
                       popup.rt->size_delta.x == 120.0f && popup.rt->size_delta.y == 64.0f &&
                       popup.rt->anchored_position.x == 14.0f && popup.rt->anchored_position.y == -18.0f &&
                       popup.rt->local_position.x == 14.0f && popup.rt->local_position.y == -18.0f &&
                       popup.rt->local_position.z == 5.0f &&
                       popup.rt->local_scale.x == 1.5f && popup.rt->local_scale.y == 0.75f &&
                       popup.rt->local_scale.z == 1.0f,
                   "set_scaleFactor and UpdateCanvasRectTransform on inactive nested canvas preserve RectTransform");
            set_os(ptr(popup.canvas), true);
            set_so(ptr(popup.canvas), 7);
            expect(!get_os(ptr(popup.canvas)) && get_so(ptr(popup.canvas)) == 7,
                   "inactive nested canvas ignores overrideSorting=true while storing sortingOrder");
            popup.go->set_active_self(true);
            expect(!popup.canvas->is_root_canvas() && !get_os(ptr(popup.canvas)) &&
                       get_so(ptr(popup.canvas)) == ov_root.canvas->sorting_order,
                   "activating nested canvas keeps overrideSorting=false and inherits root sortingOrder");
        }
    }

    // RectTransformUtility.RectangleContainsScreenPoint edge cases (inclusive max edge, overlay negative Z,
    // zero X/Z scale, and negative rect size).
    {
        auto* go = new GameObject();
        auto* rt = new RectTransform();
        go->add_component(rt);
        rt->pivot = {0.5f, 0.5f};
        rt->size_delta = {100.0f, 60.0f};
        rt->anchored_position = {160.0f, 90.0f};
        const Vector4 zero{0, 0, 0, 0};
        expect(render::rect_contains_screen_point(rt, {110.0f, 60.0f}, nullptr, zero) &&
                   render::rect_contains_screen_point(rt, {210.0f, 120.0f}, nullptr, zero),
               "RectangleContainsScreenPoint includes both min and max edges");
        rt->local_position.z = -200.0f;
        expect(render::rect_contains_screen_point(rt, {160.0f, 90.0f}, nullptr, zero),
               "Overlay RectangleContainsScreenPoint hits rects at z < -100");
        rt->local_position.z = 0.0f;
        rt->local_scale = {0.0f, 1.0f, 1.0f};
        expect(render::rect_contains_screen_point(rt, {160.0f, 90.0f}, nullptr, zero),
               "RectangleContainsScreenPoint handles zero X scale via world-plane fallback");
        rt->local_scale = {1.0f, 1.0f, 0.0f};
        expect(render::rect_contains_screen_point(rt, {160.0f, 90.0f}, nullptr, zero),
               "RectangleContainsScreenPoint handles zero Z scale via world-plane fallback");
        rt->local_scale = {1.0f, 1.0f, 1.0f};
        rt->size_delta = {-100.0f, -60.0f};
        expect(render::rect_contains_screen_point(rt, {160.0f, 90.0f}, nullptr, zero),
               "RectangleContainsScreenPoint hits inside inverted/negative-size rects");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
