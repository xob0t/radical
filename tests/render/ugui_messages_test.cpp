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
#include <functional>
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
#include "test_runner.h"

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
FakeClass g_layout{"Layout", nullptr, {{"OnTransformParentChanged", nullptr}, {"OnTransformChildrenChanged", nullptr},
                                       {"OnDisable", nullptr}, {"OnDestroy", nullptr}}};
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
std::function<void(int32_t, const char*)> g_on_invoke;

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
        const int32_t sid = native ? native->instance_id : 0;
        g_invoked.push_back({sid, fm->name, fm->owner});
        if (g_on_invoke) g_on_invoke(sid, fm->name);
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
    g_on_invoke = nullptr;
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

RADICAL_TEST_MAIN() {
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

    // 2. Who gets OnTransformParentChanged (Unity 6000.3: active, disabled, unawakened, and inactive moved subtrees).
    {
        Node root = node("root", nullptr);
        Node disabled = node("disabled", root.t);
        disabled.mb->enabled = false;
        Node sleeping = node("sleeping", root.t);
        sleeping.mb->did_awake = false;
        Node inactive = node("inactive", root.t);
        inactive.go->set_active_self(false);
        Node under_inactive = node("under-inactive", inactive.t);
        under_inactive.mb->did_awake = false;
        Node target = node("target", nullptr);
        reset();
        set_parent(ptr(root.t), ptr(target.t), true);
        expect(count(root.mb, "OnTransformParentChanged") == 1 && count(disabled.mb, "OnTransformParentChanged") == 1,
               "OnTransformParentChanged reaches awakened scripts, enabled or not");
        expect(count(sleeping.mb, "OnTransformParentChanged") == 1,
               "OnTransformParentChanged reaches never-awakened scripts too");
        expect(count(inactive.mb, "OnTransformParentChanged") == 1 &&
                   count(under_inactive.mb, "OnTransformParentChanged") == 1,
               "OnTransformParentChanged reaches inactive children and descendants");
        root.go->set_active_self(false);
        reset();
        set_parent(ptr(root.t), 0, true);
        expect(count(root.mb, "OnTransformParentChanged") == 1,
               "OnTransformParentChanged still goes out when the moved root is inactive");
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
        (void)b;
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

        // 7. Reparenting during destruction: OnDisable allows reparent with full notifications; OnDestroy rejects it.
        {
            Node a_par = node("a_par", nullptr, false, &g_layout);
            Node b_par = node("b_par", nullptr, false, &g_layout);
            Node x = node("x_dis", a_par.t, false, &g_layout);
            x.mb->enabled_active = true;
            reset();
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (sid == x.mb->instance_id && std::strcmp(method, "OnDisable") == 0) {
                    set_parent(ptr(x.t), ptr(b_par.t), false);
                }
            };
            player::destroy_immediate(x.go);
            expect(count(x.mb, "OnTransformParentChanged") == 1 && count(a_par.mb, "OnTransformChildrenChanged") == 1 &&
                       count(b_par.mb, "OnTransformChildrenChanged") == 2 && b_par.t->children.empty(),
                   "DestroyImmediate OnDisable reparent: sends OnTransformParentChanged, A, B, then B on unlink");

            Node a2 = node("a2", nullptr, false, &g_layout);
            Node b2 = node("b2", nullptr, false, &g_layout);
            Node x2 = node("x_des", a2.t, false, &g_layout);
            x2.mb->enabled_active = true;
            reset();
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (sid == x2.mb->instance_id && std::strcmp(method, "OnDestroy") == 0) {
                    set_parent(ptr(x2.t), ptr(b2.t), false);
                }
            };
            player::destroy_immediate(x2.go);
            expect(count(x2.mb, "OnTransformParentChanged") == 0 && count(a2.mb, "OnTransformChildrenChanged") == 1 &&
                       count(b2.mb, "OnTransformChildrenChanged") == 0 && a2.t->children.empty() &&
                       b2.t->children.empty(),
                   "DestroyImmediate OnDestroy reparent: rejected, keeps X under A and notifies A on unlink");

            // DestroyImmediate(R) on A -> R -> X where X.OnDisable tries X.SetParent(B): rejected, B never notified,
            // A notified once on unlink, and R + X both retire cleanly.
            Node a3 = node("a3", nullptr, false, &g_layout);
            Node r3 = node("r3", a3.t, false, &g_layout);
            Node x3 = node("x3", r3.t, false, &g_layout);
            Node b3 = node("b3", nullptr, false, &g_layout);
            r3.mb->enabled_active = true;
            x3.mb->enabled_active = true;
            reset();
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (sid == x3.mb->instance_id && std::strcmp(method, "OnDisable") == 0) {
                    set_parent(ptr(x3.t), ptr(b3.t), false);
                }
            };
            player::destroy_immediate(r3.go);
            expect(count(x3.mb, "OnTransformParentChanged") == 0 && count(b3.mb, "OnTransformChildrenChanged") == 0 &&
                       count(a3.mb, "OnTransformChildrenChanged") == 1 && a3.t->children.empty() &&
                       b3.t->children.empty() && x3.go->is_destroyed(),
                   "DestroyImmediate(R) descendant X.OnDisable reparent: rejected, B never notified, A notified once");

            // Reparenting an unrelated live object INTO a GameObject currently in DestroyImmediate's OnDisable:
            // rejected, live object stays under its original parent.
            Node a4 = node("a4", nullptr, false, &g_layout);
            Node r4 = node("r4", a4.t, false, &g_layout);
            Node live_p = node("live_p", nullptr, false, &g_layout);
            Node live_ch = node("live_ch", live_p.t, false, &g_layout);
            r4.mb->enabled_active = true;
            reset();
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (sid == r4.mb->instance_id && std::strcmp(method, "OnDisable") == 0) {
                    set_parent(ptr(live_ch.t), ptr(r4.t), false);
                }
            };
            player::destroy_immediate(r4.go);
            expect(live_ch.t->parent == live_p.t && count(live_p.mb, "OnTransformChildrenChanged") == 0 &&
                       count(live_ch.mb, "OnTransformParentChanged") == 0 &&
                       count(a4.mb, "OnTransformChildrenChanged") == 1,
                   "DestroyImmediate: reparenting live object into destroying parent is rejected");
        }

        // 8. DetachChildren live reorder & live append.
        {
            Node p = node("det_re", nullptr, false, &g_layout);
            Node x = node("x", p.t, false, &g_layout);
            Node y = node("y", p.t, false, &g_layout);
            Node z = node("z", p.t, false, &g_layout);
            reset();
            bool moved = false;
            std::vector<int32_t> order;
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (std::strcmp(method, "OnTransformParentChanged") == 0) order.push_back(sid);
                if (!moved && sid == p.mb->instance_id && std::strcmp(method, "OnTransformChildrenChanged") == 0) {
                    moved = true;
                    set_first(ptr(z.t));
                }
            };
            detach(ptr(p.t));
            expect(order.size() == 3 && order[0] == x.mb->instance_id && order[1] == z.mb->instance_id &&
                       order[2] == y.mb->instance_id && p.t->children.empty(),
                   "DetachChildren live reorder detaches X, Z, Y");

            Node p2 = node("det_app", nullptr, false, &g_layout);
            Node x2 = node("x2", p2.t, false, &g_layout);
            Node y2 = node("y2", p2.t, false, &g_layout);
            Node z2 = node("z2", p2.t, false, &g_layout);
            Node extra = node("extra", nullptr, false, &g_layout);
            reset();
            bool appended = false;
            std::vector<int32_t> order2;
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (std::strcmp(method, "OnTransformParentChanged") == 0 && sid != extra.mb->instance_id)
                    order2.push_back(sid);
                else if (std::strcmp(method, "OnTransformParentChanged") == 0 && extra.t->parent == nullptr)
                    order2.push_back(sid);
                if (!appended && sid == p2.mb->instance_id && std::strcmp(method, "OnTransformChildrenChanged") == 0) {
                    appended = true;
                    set_parent(ptr(extra.t), ptr(p2.t), false);
                }
            };
            detach(ptr(p2.t));
            expect(order2.size() == 4 && order2[0] == x2.mb->instance_id && order2[1] == y2.mb->instance_id &&
                       order2[2] == z2.mb->instance_id && order2[3] == extra.mb->instance_id && p2.t->children.empty(),
                   "DetachChildren live append detaches all four X, Y, Z, B");

            // Single child reattaching once during OnTransformChildrenChanged: retried and detached to 0 children.
            Node p3 = node("det_once", nullptr, false, &g_layout);
            Node lone = node("lone", p3.t, false, &g_layout);
            reset();
            bool reattached = false;
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (!reattached && sid == p3.mb->instance_id &&
                    std::strcmp(method, "OnTransformChildrenChanged") == 0) {
                    reattached = true;
                    set_parent(ptr(lone.t), ptr(p3.t), false);
                }
            };
            detach(ptr(p3.t));
            expect(reattached && p3.t->children.empty() && lone.t->parent == nullptr &&
                       count(p3.mb, "OnTransformChildrenChanged") == 3,
                   "DetachChildren single child reattaching once finishes with 0 children");

            // Two children endlessly reattaching at tail: terminates cleanly within bounded cap without hanging.
            Node p4 = node("det_loop", nullptr, false, &g_layout);
            Node l1 = node("l1", p4.t, false, &g_layout);
            Node l2 = node("l2", p4.t, false, &g_layout);
            reset();
            int reattach_count = 0;
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (sid == p4.mb->instance_id && std::strcmp(method, "OnTransformChildrenChanged") == 0) {
                    Transform* missing = (l1.t->parent == nullptr) ? l1.t : (l2.t->parent == nullptr ? l2.t : nullptr);
                    if (missing) {
                        reattach_count++;
                        set_parent(ptr(missing), ptr(p4.t), false);
                    }
                }
            };
            detach(ptr(p4.t));
            expect(reattach_count > 0 && reattach_count <= 260,
                   "DetachChildren endless tail-reattach terminates cleanly within bounded step cap");
        }

        // 9. Live component-list mutation during OnTransformChildrenChanged (add, self-remove, remove-other).
        {
            Node p = node("comp_add", nullptr, false, &g_layout);
            Node ch = node("ch", nullptr, false, &g_layout);
            MonoBehaviour* added = nullptr;
            reset();
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (!added && sid == p.mb->instance_id && std::strcmp(method, "OnTransformChildrenChanged") == 0) {
                    added = new MonoBehaviour();
                    added->did_awake = true;
                    added->managed_class.store(real(&g_layout));
                    p.go->add_component(added);
                }
            };
            set_parent(ptr(ch.t), ptr(p.t), false);
            expect(added && count(p.mb, "OnTransformChildrenChanged") == 1 &&
                       count(added, "OnTransformChildrenChanged") == 1,
                   "listener added during OnTransformChildrenChanged is invoked in the same dispatch");

            Node ps = node("comp_self", nullptr, false, &g_layout);
            auto* s2 = new MonoBehaviour();
            s2->did_awake = true;
            s2->managed_class.store(real(&g_layout));
            ps.go->add_component(s2);
            auto* s3 = new MonoBehaviour();
            s3->did_awake = true;
            s3->managed_class.store(real(&g_layout));
            ps.go->add_component(s3);
            Node ch2 = node("ch2", nullptr, false, &g_layout);
            reset();
            g_on_invoke = [&](int32_t sid, const char* method) {
                if (sid == ps.mb->instance_id && std::strcmp(method, "OnTransformChildrenChanged") == 0) {
                    player::destroy_immediate(ps.mb);
                }
            };
            set_parent(ptr(ch2.t), ptr(ps.t), false);
            expect(count(ps.mb, "OnTransformChildrenChanged") == 1 && count(s2, "OnTransformChildrenChanged") == 0 &&
                       count(s3, "OnTransformChildrenChanged") == 1,
                   "self-removal during OnTransformChildrenChanged skips the shifted next component (invokes S3)");
        }

        // 10. Persistent prefab asset: SetParent notifies both ways; Instantiate rejects persistent parent.
        {
            Node prefab = node("prefab", nullptr, false, &g_layout);
            Node prefab_ch = node("prefab_ch", prefab.t, false, &g_layout);
            prefab.go->persistent_asset = true;
            prefab.t->persistent_asset = true;
            prefab.mb->persistent_asset = true;
            prefab_ch.go->persistent_asset = true;
            prefab_ch.t->persistent_asset = true;
            prefab_ch.mb->persistent_asset = true;

            Node scene_p = node("scene_p", nullptr, false, &g_layout);
            Node scene_ch = node("scene_ch", scene_p.t, false, &g_layout);
            reset();
            set_parent(ptr(scene_ch.t), ptr(prefab.t), false);
            expect(count(scene_p.mb, "OnTransformChildrenChanged") == 1 &&
                       count(prefab.mb, "OnTransformChildrenChanged") == 1,
                   "SetParent into persistent prefab notifies both old parent and prefab");
            reset();
            set_parent(ptr(prefab_ch.t), ptr(scene_p.t), false);
            expect(count(prefab.mb, "OnTransformChildrenChanged") == 1 &&
                       count(scene_p.mb, "OnTransformChildrenChanged") == 1,
                   "SetParent out of persistent prefab notifies both prefab and scene parent");

            // Instantiate with persistent parent rejects parenting -> unparented clone, prefab not notified.
            auto* orig_go = new GameObject();
            orig_go->name = "orig";
            auto* orig_t = new Transform();
            orig_go->add_component(orig_t);
            reset();
            Object* cloned = player::instantiate(orig_go, prefab.t, false);
            auto* cloned_go = fast_object_cast<GameObject>(cloned);
            expect(cloned_go && cloned_go->transform() && cloned_go->transform()->parent == nullptr &&
                       count(prefab.mb, "OnTransformChildrenChanged") == 0,
                   "Instantiate(..., persistent prefab) rejects parenting and does not notify prefab");
        }
        reset();
    }

    expect(count_all("OnCanvasGroupChanged") == 0, "no stray OnCanvasGroupChanged");
    test_seams::set_hierarchy_message_observer(nullptr);
    render::set_dimensions_change_observer_for_test(nullptr);
    flush_graveyard();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
