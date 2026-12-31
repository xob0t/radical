// Headless tests of Screen Space - Overlay canvas draw order (render/ui.h):
// equal-sortingOrder overlay canvases draw in serialized file order at scene load and
// activation/enable order at runtime (matching the shipped game's observed startup; Unity
// documents equal-sortingOrder tie-breaking as undefined), rather than recursive
// Transform-load Object::creation order.
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/ui.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

struct Overlay {
    GameObject* go;
    RectTransform* rt;
    render::Canvas* canvas;
};

Overlay make_overlay(bool active, int32_t sorting_order = 0) {
    Overlay o;
    o.go = new GameObject();
    o.go->set_active_self(active);
    o.rt = new RectTransform();
    o.go->add_component(o.rt);
    o.canvas = new render::Canvas();
    o.canvas->render_mode = 0;
    o.canvas->sorting_order = sorting_order;
    o.go->add_component(o.canvas);
    return o;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. Out-of-order creation vs scene-load file order:
    //    Suppose recursive Transform loading instantiates inactive cutscene3 and active cutscene1
    //    before an active background canvas, even though the scene file lists bg before cutscene1.
    Overlay cutscene3 = make_overlay(false, 0);
    Overlay cutscene1 = make_overlay(true, 0);
    Overlay bg = make_overlay(true, 0);

    // Simulate load_scene() pass 2 registering canvases in file order: bg, cutscene1, cutscene3.
    for (render::Canvas* cv : {bg.canvas, cutscene1.canvas, cutscene3.canvas}) {
        render::reset_canvas_enable_order(cv);
        render::sync_canvas_enable_order(cv);
    }

    std::vector<render::Canvas*> order = render::sorted_overlay_canvases();
    expect(order.size() == 2 && order[0] == bg.canvas && order[1] == cutscene1.canvas,
           "file-order registration draws bg before cutscene1 despite reverse creation order");

    // 2. Activating cutscene3 later (and deactivating cutscene1) registers cutscene3 after bg.
    cutscene1.go->set_active_self(false);
    cutscene3.go->set_active_self(true);
    order = render::sorted_overlay_canvases();
    expect(order.size() == 2 && order[0] == bg.canvas && order[1] == cutscene3.canvas,
           "later-activated canvas draws after earlier-active equal-sortingOrder canvas");

    // 3. Disabling and re-enabling bg via Behaviour.enabled moves it to the end of its bucket.
    player::set_behaviour_enabled(bg.canvas, false);
    player::set_behaviour_enabled(bg.canvas, true);
    order = render::sorted_overlay_canvases();
    expect(order.size() == 2 && order[0] == cutscene3.canvas && order[1] == bg.canvas,
           "re-enabled canvas moves after previously enabled equal-sortingOrder canvas");

    // 4. Explicit sortingOrder still dominates enable order.
    Overlay front = make_overlay(true, 10);
    Overlay back = make_overlay(true, -5);
    order = render::sorted_overlay_canvases();
    expect(order.size() == 4 && order[0] == back.canvas && order[1] == cutscene3.canvas &&
               order[2] == bg.canvas && order[3] == front.canvas,
           "explicit sortingOrder dominates enable order");

    // 5. Retiring an active overlay removes it cleanly from the active canvas table, and
    //    inactive world-space canvases stay out of canvases_for_camera until activated.
    retire_object(back.canvas);
    flush_graveyard();
    order = render::sorted_overlay_canvases();
    expect(order.size() == 3 && order[0] == cutscene3.canvas && order[1] == bg.canvas && order[2] == front.canvas,
           "retiring an overlay removes it from sorted_overlay_canvases");

    auto* cam_go = new GameObject();
    cam_go->add_component(new Transform());
    auto* cam = new Camera();
    cam_go->add_component(cam);
    Overlay world_cv = make_overlay(false, 0);
    world_cv.canvas->render_mode = 2;
    expect(render::canvases_for_camera(cam).empty(), "inactive world canvas is excluded from canvases_for_camera");
    world_cv.go->set_active_self(true);
    std::vector<render::Canvas*> cam_canvases = render::canvases_for_camera(cam);
    expect(cam_canvases.size() == 1 && cam_canvases[0] == world_cv.canvas,
           "activated world canvas appears in canvases_for_camera");
    player::set_behaviour_enabled(world_cv.canvas, false);
    expect(render::canvases_for_camera(cam).empty(), "disabled world canvas leaves canvases_for_camera");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
