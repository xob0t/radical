// Headless tests of what Canvas.renderMode and Canvas.worldCamera return (render/ui.h): a nested canvas answers with
// its root canvas's mode and camera, whatever it has serialized, so a GraphicRaycaster on it raycasts through the
// root's camera; a root canvas, or one taken out of its parent, answers with its own.
#include <cstdio>

#include "core/object.h"
#include "render/camera.h"
#include "render/ui.h"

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

int main() {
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

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
