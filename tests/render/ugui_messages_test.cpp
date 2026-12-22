// Contract tests of the hierarchy messages uGUI depends on (player/player.cpp's send_hierarchy_message, set_parent and
// set_behaviour_enabled; bindings/ui.cpp's CanvasGroup setters; render/ui.cpp's OnRectTransformDimensionsChange),
// headless. A fake IL2CPP runtime (the il2cpp_* entry points the delivery path uses) stands for the game's: the test's
// scripts have managed classes whose methods the engine finds by name, and every message is checked where it arrives,
// at il2cpp_runtime_invoke on the script's wrapper, through the engine's own lookup, send(), wrapper_of() and
// managed::invoke(). The test-only observers (tests/common/test_seams.h) also see recipients before the lookup.
// - OnTransformParentChanged: Transform.SetParent sends it to the moved object's scripts and its active descendants'
//   (parents first), not to the old or new parent's; a SetParent to the parent it already has sends nothing;
// - OnCanvasGroupChanged: a CanvasGroup property that changes (alpha, interactable, blocksRaycasts,
//   ignoreParentGroups) tells the group's hierarchy; setting the value it has doesn't; alpha is stored clamped to
//   [0, 1] but compared raw (a tween overshooting to 1.1 every frame notifies every frame, as in Unity); a disabled
//   group doesn't notify, and enabling or disabling the group does;
// - who gets a hierarchy message: awakened scripts on active objects, enabled or not; not a script before Awake, not
//   one on an inactive child; nothing at all when the root is inactive;
// - OnRectTransformDimensionsChange on a reparent that changes a stretched RectTransform's size, alongside
//   OnTransformParentChanged (rect_dimensions_test.cpp covers the resize rules themselves);
// - managed delivery: a message reaches a method a script's class inherits, and a class without the method gets no
//   call (though the script is a recipient).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "core/object.h"
#include "player/player.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_seams.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// ---- a fake IL2CPP runtime: classes with parameterless instance methods, objects, and invoke ----

struct FakeClass;
struct FakeMethod {
    const char* name;
    FakeClass* owner;
};
struct FakeClass {
    const char* name;
    FakeClass* parent;
    std::vector<FakeMethod> methods;
};

FakeClass g_panel{"Panel", nullptr, {{"OnTransformParentChanged", nullptr}, {"OnCanvasGroupChanged", nullptr},
                                     {"OnRectTransformDimensionsChange", nullptr}}};
FakeClass g_layout{"Layout", nullptr, {{"OnTransformParentChanged", nullptr}, {"OnTransformChildrenChanged", nullptr}}};
FakeClass g_derived{"DerivedPanel", &g_panel, {}};  // inherits Panel's methods
FakeClass g_plain{"Plain", nullptr, {}};            // has none

FakeClass* fake(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
Il2CppClass* real(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }

// What reached managed code: (the script whose wrapper was invoked, method name, the class declaring the method).
struct Invoked {
    int32_t script_id;
    std::string method;
    FakeClass* owner;
};
std::vector<Invoked> g_invoked;

void install_fake_runtime() {
    for (FakeClass* k : {&g_panel, &g_layout, &g_derived, &g_plain})
        for (FakeMethod& m : k->methods) m.owner = k;
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return fake(k)->name; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) -> const char* { return "Game"; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* { return real(fake(k)->parent); };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass*, const char*, int) -> const MethodInfo* {
        return nullptr;  // No constructor in the fake classes.
    };
    il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
        const uintptr_t i = reinterpret_cast<uintptr_t>(*iter);
        if (i >= fake(k)->methods.size()) return nullptr;
        *iter = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<const MethodInfo*>(&fake(k)->methods[i]);
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo*) -> uint32_t { return 0; };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* {
        return reinterpret_cast<const FakeMethod*>(m)->name;
    };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
        return real(reinterpret_cast<const FakeMethod*>(m)->owner);
    };
    // A wrapper is a zeroed block; the engine keeps its native object at m_CachedPtr (offset 0 without a runtime).
    il2cpp::il2cpp_object_new = [](const Il2CppClass*) -> Il2CppObject* {
        return static_cast<Il2CppObject*>(std::calloc(1, 64));
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* { return std::calloc(1, size); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void**, Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        auto* native = *reinterpret_cast<Object**>(obj);
        const auto* fm = reinterpret_cast<const FakeMethod*>(m);
        g_invoked.push_back({native ? native->instance_id : 0, fm->name, fm->owner});
        return nullptr;
    };
}

// ---- what the test sees ----

std::vector<std::pair<int32_t, std::string>> g_messages;  // recipients, from the test-only observer
std::vector<int32_t> g_dimensions;

void on_message(int32_t id, const char* message) { g_messages.push_back({id, message}); }
void on_dimensions(int32_t id, render::DimensionMessage message) {
    if (message == render::DimensionMessage::Self) g_dimensions.push_back(id);
}

void reset() {
    g_messages.clear();
    g_dimensions.clear();
    g_invoked.clear();
}

// How many times managed code got `message` on `mb`'s wrapper.
int count(const MonoBehaviour* mb, const char* message) {
    int n = 0;
    for (const auto& m : g_invoked) n += m.script_id == mb->instance_id && m.method == message;
    return n;
}
int count_all(const char* message) {
    int n = 0;
    for (const auto& m : g_invoked) n += m.method == message;
    return n;
}
// How many times the engine picked `mb` as a recipient of `message` (before the managed lookup).
int recipient(const MonoBehaviour* mb, const char* message) {
    int n = 0;
    for (const auto& m : g_messages) n += m.first == mb->instance_id && m.second == message;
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

// A GameObject (RectTransform when `rect`) with an awakened script of class `klass`, under `parent`.
Node node(const char* name, Transform* parent, bool rect = false, FakeClass* klass = &g_panel) {
    Node n;
    n.go = new GameObject();
    n.go->name = name;
    n.t = rect ? new RectTransform() : new Transform();
    n.go->add_component(n.t);
    n.mb = new MonoBehaviour();
    n.mb->did_awake = true;
    n.mb->managed_class.store(real(klass));
    n.go->add_component(n.mb);
    if (parent) n.t->set_parent(parent, false);
    return n;
}

}  // namespace

int main() {
    install_fake_runtime();
    test_seams::set_hierarchy_message_observer(on_message);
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
    using DirectObject = Il2CppObject* (*)(Il2CppObject*);
    auto owner = icall<DirectObject>("UnityEngine.Component::get_gameObject()");
    auto transform = icall<DirectObject>("UnityEngine.GameObject::get_transform()");
    auto enabled = icall<bool (*)(Il2CppObject*)>("UnityEngine.Behaviour::get_isActiveAndEnabled()");
    auto direct_enable = icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Behaviour::set_enabled(System.Boolean)");
    if (g_failures) return 1;
    auto ptr = [](Object* o) { return reinterpret_cast<intptr_t>(o); };

    // Unity 2020 passes the wrapper directly and expects wrapper identity on return.
    {
        Node n = node("direct", nullptr);
        n.go->managed_class.store(real(&g_plain));
        n.t->managed_class.store(real(&g_plain));
        auto* script = managed::wrapper_of(n.mb);
        auto* go = managed::wrapper_of(n.go);
        expect(go && owner(script) == go, "direct Component.gameObject returns the existing wrapper");
        expect(transform(go) == managed::wrapper_of(n.t), "direct GameObject.transform returns the transform wrapper");
        direct_enable(script, false);
        expect(!n.mb->enabled && !enabled(script), "direct set_enabled changes the native component");
        set_enabled(ptr(n.mb), true);
        expect(enabled(script), "direct and injected accessors see the same behaviour state");
        reset();
    }

    // 1. OnTransformParentChanged on SetParent.
    {
        Node old_parent = node("old", nullptr);
        Node new_parent = node("new", nullptr);
        Node moved = node("moved", old_parent.t);
        Node child = node("child", moved.t);
        Node grandchild = node("grandchild", child.t);
        reset();
        set_parent(ptr(moved.t), ptr(new_parent.t), true);
        expect(count(moved.mb, "OnTransformParentChanged") == 1 && count(child.mb, "OnTransformParentChanged") == 1 &&
                   count(grandchild.mb, "OnTransformParentChanged") == 1,
               "SetParent: the moved object and its descendants get OnTransformParentChanged once each");
        expect(count(old_parent.mb, "OnTransformParentChanged") == 0 &&
                   count(new_parent.mb, "OnTransformParentChanged") == 0,
               "SetParent: neither the old nor the new parent gets it");
        expect(g_invoked.size() == 3 && g_invoked[0].script_id == moved.mb->instance_id &&
                   g_invoked[1].script_id == child.mb->instance_id && g_invoked[2].script_id == grandchild.mb->instance_id,
               "SetParent: parents first");
        reset();
        set_parent(ptr(moved.t), ptr(new_parent.t), true);
        expect(g_invoked.empty() && g_messages.empty(), "SetParent to the parent it already has sends nothing");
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
        inactive.go->set_active_self(false);
        Node under_inactive = node("under-inactive", inactive.t);
        Node target = node("target", nullptr);
        reset();
        set_parent(ptr(root.t), ptr(target.t), true);
        expect(count(root.mb, "OnTransformParentChanged") == 1 && count(disabled.mb, "OnTransformParentChanged") == 1,
               "an awakened script gets it, enabled or not");
        expect(count(sleeping.mb, "OnTransformParentChanged") == 0, "a script before Awake doesn't");
        expect(count(inactive.mb, "OnTransformParentChanged") == 0 &&
                   count(under_inactive.mb, "OnTransformParentChanged") == 0,
               "scripts on an inactive child and under it don't");
        root.go->set_active_self(false);
        reset();
        set_parent(ptr(root.t), 0, true);
        expect(count_all("OnTransformParentChanged") == 0 && recipient(root.mb, "OnTransformParentChanged") == 0,
               "no OnTransformParentChanged goes out when the moved root is inactive");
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
            reset();
            return both ? n : -1;
        };
        reset();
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
        child.go->set_active_self(false);
        set_alpha(g, 0.9f);
        expect(count(root.mb, "OnCanvasGroupChanged") == 1 && count(child.mb, "OnCanvasGroupChanged") == 0,
               "an inactive child doesn't get it");
        reset();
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
        reset();
        g_dimensions.clear();
        set_parent(ptr(panel.t), ptr(big.t), false);
        const bool resized = std::count(g_dimensions.begin(), g_dimensions.end(), panel.mb->instance_id) == 1 &&
                             count(panel.mb, "OnRectTransformDimensionsChange") == 1;
        expect(resized && count(panel.mb, "OnTransformParentChanged") == 1,
               "reparenting a stretched RectTransform under a bigger parent: OnRectTransformDimensionsChange and "
               "OnTransformParentChanged");
    }

    // 5. Managed delivery: an inherited method, and a class without one.
    {
        Node root = node("root", nullptr, false, &g_derived);
        Node plain = node("plain", root.t, false, &g_plain);
        Node target = node("target", nullptr);
        reset();
        set_parent(ptr(root.t), ptr(target.t), true);
        expect(count(root.mb, "OnTransformParentChanged") == 1 && g_invoked.size() == 1 &&
                   g_invoked[0].owner == &g_panel,
               "a script whose class inherits the method gets it through the base class's method");
        expect(recipient(plain.mb, "OnTransformParentChanged") == 1 && count(plain.mb, "OnTransformParentChanged") == 0,
               "a class without the method is a recipient but gets no call");
        reset();
    }

    // 6. OnTransformChildrenChanged: SetParent, sibling order, DetachChildren, DestroyImmediate, inactive/disabled.
    {
        auto set_sibling_index = icall<void (*)(intptr_t, int32_t)>(
            "UnityEngine.Transform::SetSiblingIndex_Injected(System.IntPtr,System.Int32)");
        auto set_first = icall<void (*)(intptr_t)>("UnityEngine.Transform::SetAsFirstSibling_Injected(System.IntPtr)");
        auto set_last = icall<void (*)(intptr_t)>("UnityEngine.Transform::SetAsLastSibling_Injected(System.IntPtr)");
        auto detach = icall<void (*)(intptr_t)>("UnityEngine.Transform::DetachChildren_Injected(System.IntPtr)");

        Node gp = node("gp", nullptr, false, &g_layout);
        Node p1 = node("p1", gp.t, false, &g_layout);
        Node p2 = node("p2", gp.t, false, &g_layout);
        Node child = node("child", p1.t, false, &g_layout);
        reset();
        set_parent(ptr(child.t), ptr(p2.t), false);
        expect(count(gp.mb, "OnTransformChildrenChanged") == 0 && count(child.mb, "OnTransformChildrenChanged") == 0,
               "OnTransformChildrenChanged: direct parents only (not grandparent or moved child)");
        expect(count(p1.mb, "OnTransformChildrenChanged") == 1 && count(p2.mb, "OnTransformChildrenChanged") == 1,
               "OnTransformChildrenChanged: both old and new direct parents notified");
        expect(g_invoked.size() == 3 && g_invoked[0].script_id == child.mb->instance_id &&
                   g_invoked[0].method == "OnTransformParentChanged" && g_invoked[1].script_id == p1.mb->instance_id &&
                   g_invoked[1].method == "OnTransformChildrenChanged" &&
                   g_invoked[2].script_id == p2.mb->instance_id && g_invoked[2].method == "OnTransformChildrenChanged",
               "SetParent order: child OnTransformParentChanged, oldParent, newParent");

        // Disabled and inactive/unawakened parents still receive OnTransformChildrenChanged.
        Node inact = node("inact", nullptr, false, &g_layout);
        inact.go->set_active_self(false);
        inact.mb->enabled = false;
        inact.mb->did_awake = false;
        reset();
        set_parent(ptr(child.t), ptr(inact.t), false);
        expect(count(p2.mb, "OnTransformChildrenChanged") == 1 && count(inact.mb, "OnTransformChildrenChanged") == 1,
               "OnTransformChildrenChanged fires on inactive/disabled/unawakened parent");

        // Sibling ordering (including negative index -> last and no-op suppression).
        Node sp = node("sp", nullptr, false, &g_layout);
        Node a = node("a", sp.t, false, &g_layout);
        Node b = node("b", sp.t, false, &g_layout);
        Node c = node("c", sp.t, false, &g_layout);
        reset();
        set_sibling_index(ptr(c.t), 0);
        expect(count(sp.mb, "OnTransformChildrenChanged") == 1 && sp.t->children[0] == c.t,
               "SetSiblingIndex(0) moves child and notifies parent");
        reset();
        set_sibling_index(ptr(c.t), 0);
        expect(count(sp.mb, "OnTransformChildrenChanged") == 0, "SetSiblingIndex no-op does not notify");
        set_sibling_index(ptr(c.t), -1);
        expect(count(sp.mb, "OnTransformChildrenChanged") == 1 && sp.t->children[2] == c.t,
               "SetSiblingIndex(-1) moves child to last and notifies parent");
        reset();
        set_last(ptr(c.t));
        expect(count(sp.mb, "OnTransformChildrenChanged") == 0, "SetAsLastSibling no-op does not notify");
        set_first(ptr(c.t));
        expect(count(sp.mb, "OnTransformChildrenChanged") == 1 && sp.t->children[0] == c.t,
               "SetAsFirstSibling notifies parent");
        reset();
        set_last(ptr(a.t));
        expect(count(sp.mb, "OnTransformChildrenChanged") == 1 && sp.t->children[2] == a.t,
               "SetAsLastSibling notifies parent when moving");

        // DetachChildren: once per child, no-op when empty.
        reset();
        detach(ptr(sp.t));
        expect(count(sp.mb, "OnTransformChildrenChanged") == 3 && sp.t->children.empty(),
               "DetachChildren notifies parent once per detached child");
        reset();
        detach(ptr(sp.t));
        expect(count(sp.mb, "OnTransformChildrenChanged") == 0, "DetachChildren on empty parent sends nothing");

        // DestroyImmediate: surviving parent notified; destroyed parent+child subtree does not notify destroyed parent.
        Node dp = node("dp", nullptr, false, &g_layout);
        Node dc = node("dc", dp.t, false, &g_layout);
        Node dgc = node("dgc", dc.t, false, &g_layout);
        (void)dgc;
        reset();
        player::destroy_immediate(dc.go);
        expect(count(dp.mb, "OnTransformChildrenChanged") == 1 && dp.t->children.empty(),
               "DestroyImmediate(child): surviving parent notified after unlink");
        expect(count(dc.mb, "OnTransformChildrenChanged") == 0,
               "DestroyImmediate(child): destroyed child not notified for its own grandchild");

        Node sub_p = node("sub_p", nullptr, false, &g_layout);
        Node sub_c = node("sub_c", sub_p.t, false, &g_layout);
        (void)sub_c;
        reset();
        player::destroy_immediate(sub_p.go);
        expect(count(sub_p.mb, "OnTransformChildrenChanged") == 0,
               "DestroyImmediate(parent): destroyed parent not notified for its own children");
        reset();
    }

    expect(count_all("OnCanvasGroupChanged") == 0, "no stray OnCanvasGroupChanged");
    test_seams::set_hierarchy_message_observer(nullptr);
    render::set_dimensions_change_observer_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
