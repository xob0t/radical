// Headless tests of OnRectTransformDimensionsChange (render/ui.h), linked against the whole runtime with no managed
// runtime loaded; a test observer sees which behaviours the message goes to:
// - a resized RectTransform's behaviours get it, and so do all its child RectTransforms' (a fixed-anchor child whose
//   own size stays too), and on down only through children whose size changed;
// - nothing goes out when the size didn't change; a behaviour before Awake gets it, a disabled one doesn't;
// - Animator writes are kept and flushed once per RectTransform;
// - reparenting a stretched RectTransform under a parent of another size sends it;
// - a root canvas's scaleFactor change reaches its subtree.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/ui.h"

namespace {

using namespace radical;

int g_failures = 0;
std::vector<int32_t> g_got;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void observe(int32_t id) { g_got.push_back(id); }

bool got(const MonoBehaviour* mb) { return std::count(g_got.begin(), g_got.end(), mb->instance_id) == 1; }

// A GameObject with a RectTransform (anchors min..max, size) and a script, under `parent`.
struct Node {
    GameObject* go;
    RectTransform* rt;
    MonoBehaviour* mb;
};

Node node(RectTransform* parent, Vector2 amin, Vector2 amax, Vector2 size) {
    Node n;
    n.go = new GameObject();
    n.rt = new RectTransform();
    n.go->add_component(n.rt);
    n.rt->anchor_min = amin;
    n.rt->anchor_max = amax;
    n.rt->size_delta = size;
    n.mb = new MonoBehaviour();
    n.mb->did_awake = true;
    n.go->add_component(n.mb);
    if (parent) n.rt->set_parent(parent, false);
    return n;
}

void resize(RectTransform* rt, Vector2 size) {
    const Rect before = rt->rect();
    rt->size_delta = size;
    render::rect_transform_resized(rt, before);
}

}  // namespace

int main() {
    render::set_dimensions_change_observer_for_test(observe);
    const Vector2 mid{0.5f, 0.5f}, lo{0, 0}, hi{1, 1};

    // 1. A resize, its children and grandchildren.
    {
        Node root = node(nullptr, mid, mid, {200, 100});
        Node fixed = node(root.rt, mid, mid, {50, 50});           // fixed anchors: its size stays
        Node stretched = node(root.rt, lo, hi, {0, 0});           // stretched: follows the parent
        Node under_fixed = node(fixed.rt, lo, hi, {0, 0});        // its parent didn't change size
        Node under_stretched = node(stretched.rt, lo, hi, {0, 0});
        Node fixed_under_stretched = node(stretched.rt, mid, mid, {10, 10});
        Node under_that = node(fixed_under_stretched.rt, lo, hi, {0, 0});
        g_got.clear();
        resize(root.rt, {300, 100});
        expect(got(root.mb), "the resized RectTransform's behaviour gets it");
        expect(got(fixed.mb), "a fixed-anchor child gets it though its own size stays");
        expect(got(stretched.mb) && got(under_stretched.mb), "stretched children get it, on down");
        expect(got(fixed_under_stretched.mb), "a fixed child of a resized child gets it");
        expect(!got(under_fixed.mb) && !got(under_that.mb), "below a child whose size stayed, nothing more");
        expect(g_got.front() == root.mb->instance_id, "parents first");
        g_got.clear();
        resize(root.rt, {300, 100});
        expect(g_got.empty(), "no size change, no message");

        g_got.clear();
        root.mb->did_awake = false;
        stretched.mb->enabled = false;
        resize(root.rt, {320, 100});
        expect(got(root.mb), "a behaviour before Awake gets it, as in Unity");
        expect(!got(stretched.mb) && got(under_stretched.mb), "a disabled behaviour doesn't; its subtree still does");
        root.mb->did_awake = true;
        stretched.mb->enabled = true;
    }

    // 2. Animator writes: kept, flushed once per RectTransform, nothing when the size came back.
    {
        Node a = node(nullptr, mid, mid, {100, 100});
        g_got.clear();
        render::rect_transform_animated(a.rt);
        a.rt->size_delta.x = 150;
        render::rect_transform_animated(a.rt);
        a.rt->size_delta.y = 120;
        expect(g_got.empty(), "nothing during the animation pass");
        render::flush_animated_rect_transforms();
        expect(got(a.mb), "once after the pass for an animated size (x and y written)");
        g_got.clear();
        render::rect_transform_animated(a.rt);
        a.rt->size_delta.x = 150;  // the same value again
        render::flush_animated_rect_transforms();
        expect(g_got.empty(), "an animated write that keeps the size sends nothing");
    }

    // 3. Reparenting a stretched RectTransform under a parent of another size.
    {
        Node small = node(nullptr, mid, mid, {100, 100});
        Node big = node(nullptr, mid, mid, {400, 300});
        Node child = node(small.rt, lo, hi, {0, 0});
        Node pinned = node(small.rt, mid, mid, {20, 20});
        g_got.clear();
        player::set_parent(child.rt, big.rt, false);
        expect(got(child.mb), "a stretched RectTransform moved under a bigger parent gets it");
        g_got.clear();
        player::set_parent(pinned.rt, big.rt, false);
        expect(g_got.empty(), "a fixed-size one keeps its size: nothing");
    }

    // 4. A root canvas's scaleFactor change reaches its subtree.
    {
        auto* go = new GameObject();
        auto* rt = new RectTransform();
        go->add_component(rt);
        auto* canvas = new render::Canvas();
        go->add_component(canvas);
        auto* mb = new MonoBehaviour();
        go->add_component(mb);
        Node inside = node(rt, lo, hi, {0, 0});
        canvas->update_rect_transform(true);
        g_got.clear();
        canvas->scale_factor = 2.0f;
        canvas->update_rect_transform(true);
        expect(got(mb) && got(inside.mb), "a scaleFactor change notifies the canvas's subtree");
    }

    render::set_dimensions_change_observer_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
