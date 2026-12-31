// Headless tests of the dimension messages (render/ui.h), linked against the whole runtime with no managed runtime
// loaded; a test observer sees which behaviours each message goes to, in order (Unity's, the conformance probe
// childdims):
// - a resized RectTransform's behaviours get OnRectTransformDimensionsChange after those of its child RectTransforms
//   whose size changed with it (a fixed-size child gets nothing, nor does anything below it);
// - with the parent's sendChildDimensionsChange on, its behaviours get OnChildRectTransformDimensionsChange after each
//   child's own message;
// - nothing goes out when the size didn't change; behaviours before Awake, disabled behaviours, and RectTransforms on
//   inactive GameObjects all still get it (matching Unity's childdims-inactive conformance probe);
// - Animator writes are kept and flushed once per RectTransform;
// - reparenting a stretched RectTransform under a parent of another size sends it;
// - a root canvas's scaleFactor change reaches its subtree.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/ui.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;
std::vector<int32_t> g_got;
std::vector<int32_t> g_child;  // OnChildRectTransformDimensionsChange recipients

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void observe(int32_t id, render::DimensionMessage message) {
    g_got.push_back(message == render::DimensionMessage::Child ? -id : id);
    if (message == render::DimensionMessage::Child) g_child.push_back(id);
}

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

RADICAL_TEST_MAIN() {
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
        expect(!got(fixed.mb), "a fixed-anchor child whose size stays gets nothing");
        expect(got(stretched.mb) && got(under_stretched.mb), "stretched children get it, on down");
        expect(!got(fixed_under_stretched.mb), "a fixed child of a resized child gets nothing");
        expect(!got(under_fixed.mb) && !got(under_that.mb), "below a child whose size stayed, nothing more");
        expect(g_got.size() == 3 && g_got[0] == under_stretched.mb->instance_id &&
                   g_got[1] == stretched.mb->instance_id && g_got[2] == root.mb->instance_id,
               "children first, the resized RectTransform last");
        expect(g_child.empty(), "no parent with sendChildDimensionsChange: no child message");
        g_got.clear();
        resize(root.rt, {300, 100});
        expect(g_got.empty(), "no size change, no message");

        g_got.clear();
        g_child.clear();
        root.mb->did_awake = false;
        stretched.mb->enabled = false;
        resize(root.rt, {320, 100});
        expect(got(root.mb), "a behaviour before Awake gets it, as in Unity");
        expect(got(stretched.mb) && got(under_stretched.mb),
               "a disabled behaviour and its subtree both get it, as in Unity");
        root.mb->did_awake = true;
        stretched.mb->enabled = true;

        // Inactive child GameObject and disabled parent behaviour with sendChildDimensionsChange (childdims-inactive).
        g_got.clear();
        g_child.clear();
        root.rt->send_child_dimensions_change = true;
        root.mb->enabled = false;
        fixed.go->set_active_self(false);
        resize(fixed.rt, {65, 50});
        expect(g_got.size() == 3 && g_got[0] == under_fixed.mb->instance_id && g_got[1] == fixed.mb->instance_id &&
                   g_got[2] == -root.mb->instance_id,
               "an inactive child's resize notifies its stretched child, itself, and its disabled parent (childdims-inactive)");
        root.mb->enabled = true;
        root.rt->send_child_dimensions_change = false;
        fixed.go->set_active_self(true);
    }

    // 1b. OnChildRectTransformDimensionsChange: a parent with sendChildDimensionsChange on hears of its direct
    //     children's size changes, after each child's own message; a grandchild's change doesn't reach it.
    {
        Node parent = node(nullptr, mid, mid, {200, 100});
        Node child = node(parent.rt, mid, mid, {50, 50});
        Node stretched = node(parent.rt, lo, hi, {0, 0});
        Node grandchild = node(child.rt, mid, mid, {10, 10});
        parent.rt->send_child_dimensions_change = true;
        g_got.clear();
        g_child.clear();
        resize(child.rt, {60, 50});
        expect(g_got.size() == 2 && g_got[0] == child.mb->instance_id && g_got[1] == -parent.mb->instance_id,
               "a child resized: its own message, then the parent's child message");
        g_got.clear();
        g_child.clear();
        resize(child.rt, {60, 50});
        expect(g_got.empty(), "the same size again: nothing");
        resize(grandchild.rt, {20, 10});
        expect(g_got.size() == 1 && g_got[0] == grandchild.mb->instance_id && g_child.empty(),
               "a grandchild resized: the child (no flag) hears nothing");
        g_got.clear();
        resize(parent.rt, {300, 100});
        expect(g_got.size() == 3 && g_got[0] == stretched.mb->instance_id && g_got[1] == -parent.mb->instance_id &&
                   g_got[2] == parent.mb->instance_id,
               "the parent resized: the stretched child, the parent's child message, then the parent's own");
        g_got.clear();
        g_child.clear();
        parent.rt->send_child_dimensions_change = false;
        resize(child.rt, {70, 50});
        expect(g_child.empty(), "the flag off: no child message");
        parent.rt->send_child_dimensions_change = true;
        g_got.clear();
        g_child.clear();
        Node small = node(nullptr, mid, mid, {100, 100});
        Node moved = node(small.rt, lo, hi, {0, 0});
        g_got.clear();
        player::set_parent(moved.rt, parent.rt, false);
        expect(g_got.size() == 2 && g_got[0] == moved.mb->instance_id && g_got[1] == -parent.mb->instance_id,
               "a stretched RectTransform moved in: its message, then the new parent's child message");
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

    // 4. A root canvas's scaleFactor change notifies resized children (including disabled & inactive) bottom-up
    //    and skips fixed-size children, matching Unity's RectTransform resize rules.
    {
        auto* go = new GameObject();
        auto* rt = new RectTransform();
        go->add_component(rt);
        auto* canvas = new render::Canvas();
        go->add_component(canvas);
        auto* mb = new MonoBehaviour();
        go->add_component(mb);
        Node inside = node(rt, lo, hi, {0, 0});
        Node inside_dis = node(rt, lo, hi, {0, 0});
        inside_dis.mb->enabled = false;
        Node inside_inact = node(rt, lo, hi, {0, 0});
        inside_inact.go->set_active_self(false);
        Node fixed_ch = node(rt, mid, mid, {40, 40});
        canvas->update_rect_transform(true);
        g_got.clear();
        canvas->scale_factor = 2.0f;
        canvas->update_rect_transform(true);
        expect(got(mb) && got(inside.mb) && got(inside_dis.mb) && got(inside_inact.mb) && !got(fixed_ch.mb),
               "a scaleFactor change notifies stretched children (including disabled/inactive) and skips fixed ones");
    }

    render::set_dimensions_change_observer_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
