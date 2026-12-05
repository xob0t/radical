// Contract tests of the hierarchy messages uGUI depends on (player/player.cpp's send_hierarchy_message, set_parent and
// set_behaviour_enabled; bindings/ui.cpp's CanvasGroup setters; render/ui.cpp's OnRectTransformDimensionsChange),
// headless with no managed runtime: test observers see which behaviours each message goes to.
// - OnTransformParentChanged: Transform.SetParent sends it to the moved object's scripts and its active descendants'
//   (parents first), not to the old or new parent's; a SetParent to the parent it already has sends nothing;
// - OnCanvasGroupChanged: a CanvasGroup property that changes (alpha, interactable, blocksRaycasts,
//   ignoreParentGroups) tells the group's hierarchy; setting the value it has doesn't; alpha is stored clamped to
//   [0, 1] but compared raw (a tween overshooting to 1.1 every frame notifies every frame, as in Unity); a disabled
//   group doesn't notify, and enabling or disabling the group does;
// - who gets a hierarchy message: awakened scripts on active objects, enabled or not; not a script before Awake, not
//   one on an inactive child; nothing at all when the root is inactive;
// - OnRectTransformDimensionsChange on a reparent that changes a stretched RectTransform's size, alongside
//   OnTransformParentChanged (rect_dimensions_test.cpp covers the resize rules themselves).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/ui.h"
#include "scripting/icalls.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::vector<std::pair<int32_t, std::string>> g_messages;
std::vector<int32_t> g_dimensions;

void on_message(int32_t id, const char* message) { g_messages.push_back({id, message}); }
void on_dimensions(int32_t id) { g_dimensions.push_back(id); }

int count(const MonoBehaviour* mb, const char* message) {
    int n = 0;
    for (const auto& m : g_messages) n += m.first == mb->instance_id && m.second == message;
    return n;
}
int count_all(const char* message) {
    int n = 0;
    for (const auto& m : g_messages) n += m.second == message;
    return n;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

struct Node {
    GameObject* go;
    Transform* t;
    MonoBehaviour* mb;
};

// A GameObject (RectTransform when `rect`) with an awakened script, under `parent`.
Node node(const char* name, Transform* parent, bool rect = false) {
    Node n;
    n.go = new GameObject();
    n.go->name = name;
    n.t = rect ? new RectTransform() : new Transform();
    n.go->add_component(n.t);
    n.mb = new MonoBehaviour();
    n.mb->did_awake = true;
    n.go->add_component(n.mb);
    if (parent) n.t->set_parent(parent, false);
    return n;
}

}  // namespace

int main() {
    player::set_hierarchy_message_observer_for_test(on_message);
    render::set_dimensions_change_observer_for_test(on_dimensions);
    using SetParent = void (*)(intptr_t, intptr_t, bool);
    using SetFloat = void (*)(intptr_t, float);
    using GetFloat = float (*)(intptr_t);
    using SetBool = void (*)(intptr_t, bool);
    auto set_parent = icall<SetParent>("UnityEngine.Transform::SetParent_Injected(System.IntPtr,System.IntPtr,System.Boolean)");
    auto set_alpha = icall<SetFloat>("UnityEngine.CanvasGroup::set_alpha_Injected(System.IntPtr,System.Single)");
    auto get_alpha = icall<GetFloat>("UnityEngine.CanvasGroup::get_alpha_Injected(System.IntPtr)");
    auto set_interactable = icall<SetBool>("UnityEngine.CanvasGroup::set_interactable_Injected(System.IntPtr,System.Boolean)");
    auto set_blocks = icall<SetBool>("UnityEngine.CanvasGroup::set_blocksRaycasts_Injected(System.IntPtr,System.Boolean)");
    auto set_ignore = icall<SetBool>("UnityEngine.CanvasGroup::set_ignoreParentGroups_Injected(System.IntPtr,System.Boolean)");
    auto set_enabled = icall<SetBool>("UnityEngine.Behaviour::set_enabled_Injected(System.IntPtr,System.Boolean)");
    if (g_failures) return 1;
    auto ptr = [](Object* o) { return reinterpret_cast<intptr_t>(o); };

    // 1. OnTransformParentChanged on SetParent.
    {
        Node old_parent = node("old", nullptr);
        Node new_parent = node("new", nullptr);
        Node moved = node("moved", old_parent.t);
        Node child = node("child", moved.t);
        Node grandchild = node("grandchild", child.t);
        g_messages.clear();
        set_parent(ptr(moved.t), ptr(new_parent.t), true);
        expect(count(moved.mb, "OnTransformParentChanged") == 1 && count(child.mb, "OnTransformParentChanged") == 1 &&
                   count(grandchild.mb, "OnTransformParentChanged") == 1,
               "SetParent: the moved object and its descendants get OnTransformParentChanged once each");
        expect(count(old_parent.mb, "OnTransformParentChanged") == 0 &&
                   count(new_parent.mb, "OnTransformParentChanged") == 0,
               "SetParent: neither the old nor the new parent gets it");
        expect(g_messages.size() == 3 && g_messages[0].first == moved.mb->instance_id &&
                   g_messages[1].first == child.mb->instance_id && g_messages[2].first == grandchild.mb->instance_id,
               "SetParent: parents first");
        g_messages.clear();
        set_parent(ptr(moved.t), ptr(new_parent.t), true);
        expect(g_messages.empty(), "SetParent to the parent it already has sends nothing");
        set_parent(ptr(moved.t), 0, true);
        expect(count(moved.mb, "OnTransformParentChanged") == 1, "SetParent(null) sends it too");
    }

    // 2. Who gets a hierarchy message.
    {
        Node root = node("root", nullptr);
        Node disabled = node("disabled", root.t);
        disabled.mb->enabled = false;
        Node sleeping = node("sleeping", root.t);
        sleeping.mb->did_awake = false;
        Node inactive = node("inactive", root.t);
        inactive.go->active = false;
        Node under_inactive = node("under-inactive", inactive.t);
        Node target = node("target", nullptr);
        g_messages.clear();
        set_parent(ptr(root.t), ptr(target.t), true);
        expect(count(root.mb, "OnTransformParentChanged") == 1 && count(disabled.mb, "OnTransformParentChanged") == 1,
               "an awakened script gets it, enabled or not");
        expect(count(sleeping.mb, "OnTransformParentChanged") == 0, "a script before Awake doesn't");
        expect(count(inactive.mb, "OnTransformParentChanged") == 0 &&
                   count(under_inactive.mb, "OnTransformParentChanged") == 0,
               "scripts on an inactive child and under it don't");
        root.go->active = false;
        g_messages.clear();
        set_parent(ptr(root.t), 0, true);
        expect(g_messages.empty(), "nothing goes out when the moved root is inactive");
    }

    // 3. OnCanvasGroupChanged.
    {
        Node root = node("group", nullptr);
        Node child = node("button", root.t);
        auto* cg = new render::CanvasGroup();
        root.go->add_component(cg);
        const intptr_t g = ptr(cg);
        auto changed = [&]() {
            const int n = count(root.mb, "OnCanvasGroupChanged");
            const bool both = n == count(child.mb, "OnCanvasGroupChanged");
            g_messages.clear();
            return both ? n : -1;
        };
        g_messages.clear();
        set_alpha(g, 0.5f);
        expect(changed() == 1 && get_alpha(g) == 0.5f, "alpha changed: the group and its children get it once");
        set_alpha(g, 0.5f);
        expect(changed() == 0, "alpha set to the value it has: nothing");
        set_alpha(g, 1.1f);
        expect(changed() == 1 && get_alpha(g) == 1.0f, "alpha 1.1 is stored clamped to 1, and notifies");
        set_alpha(g, 1.1f);
        expect(changed() == 1 && get_alpha(g) == 1.0f,
               "alpha 1.1 again: compared raw with the stored 1, so it notifies again (Unity does)");
        set_alpha(g, -0.25f);
        expect(changed() == 1 && get_alpha(g) == 0.0f, "a negative alpha is stored as 0");
        set_interactable(g, false);
        set_interactable(g, false);
        expect(changed() == 1, "interactable: once per change");
        set_blocks(g, false);
        set_ignore(g, true);
        expect(changed() == 2, "blocksRaycasts and ignoreParentGroups notify");
        set_enabled(g, false);
        expect(changed() == 1, "disabling the group notifies");
        set_alpha(g, 0.3f);
        set_interactable(g, true);
        expect(changed() == 0 && get_alpha(g) == 0.3f, "a disabled group's changes are stored but don't notify");
        set_enabled(g, true);
        expect(changed() == 1, "enabling the group notifies");
        child.go->active = false;
        set_alpha(g, 0.9f);
        expect(count(root.mb, "OnCanvasGroupChanged") == 1 && count(child.mb, "OnCanvasGroupChanged") == 0,
               "an inactive child doesn't get it");
        g_messages.clear();
    }

    // 4. A reparent that resizes a stretched RectTransform: both messages.
    {
        Node small = node("small", nullptr, true);
        static_cast<RectTransform*>(small.t)->size_delta = {100, 100};
        Node big = node("big", nullptr, true);
        static_cast<RectTransform*>(big.t)->size_delta = {300, 200};
        Node panel = node("panel", small.t, true);
        auto* prt = static_cast<RectTransform*>(panel.t);
        prt->anchor_min = {0, 0};
        prt->anchor_max = {1, 1};
        prt->size_delta = {0, 0};
        g_messages.clear();
        g_dimensions.clear();
        set_parent(ptr(panel.t), ptr(big.t), false);
        const bool resized = std::count(g_dimensions.begin(), g_dimensions.end(), panel.mb->instance_id) == 1;
        expect(resized && count(panel.mb, "OnTransformParentChanged") == 1,
               "reparenting a stretched RectTransform under a bigger parent: OnRectTransformDimensionsChange and "
               "OnTransformParentChanged");
    }

    expect(count_all("OnCanvasGroupChanged") == 0, "no stray OnCanvasGroupChanged");
    player::set_hierarchy_message_observer_for_test(nullptr);
    render::set_dimensions_change_observer_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
