// Layer names and the obsolete GameObject.active, linked against the whole runtime with no managed runtime loaded:
// - assets::name_to_layer / layer_to_name (LayerMask.NameToLayer / LayerToName) over a TagManager's layer names;
// - GameObject.active reads activeInHierarchy and writes as SetActive (the get_active / set_active icalls);
// - GetComponent(s)InChildren without includeInactive: the GameObject it is called on is searched whatever its state,
//   and below it every GameObject that is active itself, but nothing under a child that isn't.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "test_assert.h"

namespace {

using namespace radical;
using radical::test::expect;

template <class F>
F icall(const char* name) {
    return radical::test::test_icall<F>(name);
}

GameObject* new_game_object(Transform* parent = nullptr) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    go->set_active_self(true);
    if (parent) t->set_parent(parent, false);
    return go;
}

}  // namespace

int main() {
    assets::Settings s;
    s.layers.assign(32, "");
    s.layers[0] = "Default";
    s.layers[21] = "InteractItem";
    expect(assets::name_to_layer(s, "InteractItem") == 21, "NameToLayer finds a user layer");
    expect(assets::name_to_layer(s, "Default") == 0, "NameToLayer finds a builtin layer");
    expect(assets::name_to_layer(s, "Nope") == -1, "NameToLayer of an unknown name is -1");
    expect(assets::name_to_layer(s, "") == -1, "NameToLayer of an empty name is -1, not an unnamed layer");
    expect(assets::layer_to_name(s, 21) == "InteractItem", "LayerToName of a user layer");
    expect(assets::layer_to_name(s, 5).empty() && assets::layer_to_name(s, 32).empty() &&
               assets::layer_to_name(s, -1).empty(),
           "LayerToName of an unnamed or out-of-range layer is empty");

    auto get_active = icall<bool (*)(intptr_t)>("UnityEngine.GameObject::get_active_Injected(System.IntPtr)");
    auto set_active =
        icall<void (*)(intptr_t, bool)>("UnityEngine.GameObject::set_active_Injected(System.IntPtr,System.Boolean)");
    if (!get_active || !set_active) return 1;
    GameObject* parent = new_game_object();
    GameObject* child = new_game_object(parent->transform());
    expect(get_active(intptr_t(child)), "active: an active child of an active parent");
    set_active(intptr_t(parent), false);
    expect(!parent->active_self(), "active = false deactivates the object itself (SetActive)");
    expect(child->active_self() && !get_active(intptr_t(child)), "active reads activeInHierarchy: false under an inactive parent");
    set_active(intptr_t(parent), true);
    expect(parent->active_self() && get_active(intptr_t(child)), "active = true reactivates it");

    // Cached active_in_hierarchy propagation across hierarchy mutations.
    {
        GameObject* root = new_game_object();
        GameObject* mid = new_game_object(root->transform());
        GameObject* leaf = new_game_object(mid->transform());
        expect(leaf->active_in_hierarchy(), "cache: active 3-level chain is active");

        root->set_active_self(false);
        expect(!root->active_in_hierarchy() && !mid->active_in_hierarchy() && !leaf->active_in_hierarchy(),
               "cache: deactivating root propagates to descendants");

        mid->set_active_self(false);
        root->set_active_self(true);
        expect(root->active_in_hierarchy() && !mid->active_in_hierarchy() && !leaf->active_in_hierarchy(),
               "cache: reactivating root stops at an inactive child");

        // Reparent leaf under active root -> becomes active in hierarchy.
        leaf->transform()->set_parent(root->transform(), false);
        expect(leaf->active_in_hierarchy(), "cache: reparenting under active parent activates leaf");

        // Reparent leaf back under inactive mid -> becomes inactive again.
        leaf->transform()->set_parent(mid->transform(), false);
        expect(!leaf->active_in_hierarchy(), "cache: reparenting under inactive parent deactivates leaf");

        // Reparent leaf to null (top-level) -> active again.
        leaf->transform()->set_parent(nullptr, false);
        expect(leaf->active_in_hierarchy(), "cache: detaching to top-level reactivates leaf");

        // Destroying an inactive parent's Transform detaches children and reactivates them.
        leaf->transform()->set_parent(mid->transform(), false);
        expect(!leaf->active_in_hierarchy(), "cache: inactive under mid before parent Transform destroy");
        delete mid->transform();
        expect(leaf->active_in_hierarchy(), "cache: destroying parent Transform reactivates detached child");

        // Out-of-order scene-load style wiring: parent/children linked before GameObject::add_component.
        auto* p_go = new GameObject();
        auto* c_go = new GameObject();
        auto* p_t = new Transform();
        auto* c_t = new Transform();
        p_go->set_active_self(false);
        c_t->parent = p_t;
        p_t->children.push_back(c_t);
        c_go->add_component(c_t);
        p_go->add_component(p_t);
        expect(!c_go->active_in_hierarchy(), "cache: out-of-order add_component propagates inactive ancestor");
        p_go->set_active_self(true);
        expect(c_go->active_in_hierarchy(), "cache: enabling out-of-order parent activates child");

        // Retiring/destroying a parent GameObject without unlinking its Transform deactivates descendants.
        delete p_go;
        expect(!c_go->active_in_hierarchy(), "cache: destroying parent GameObject deactivates child");
        delete c_t;
        delete p_t;
        delete c_go;

        // Direct delete of a Transform whose child is an orphan Transform (no GameObject) with a grandchild.
        auto* root_go = new_game_object();
        auto* orphan_t = new Transform();
        auto* grand_go = new_game_object();
        orphan_t->set_parent(root_go->transform(), false);
        grand_go->transform()->set_parent(orphan_t, false);
        expect(!grand_go->active_in_hierarchy(), "cache: grandchild under orphan Transform is inactive");
        delete root_go->transform();
        expect(!grand_go->active_in_hierarchy(), "cache: deleting root Transform keeps grandchild under orphan inactive");
        delete orphan_t;
        expect(grand_go->active_in_hierarchy(), "cache: deleting orphan Transform reactivates detached grandchild");
        delete root_go;
        delete grand_go->transform();
        delete grand_go;

        // Deep hierarchy (2000 nodes) propagates active_in_hierarchy iteratively without stack overflow.
        std::vector<GameObject*> chain;
        chain.reserve(2000);
        Transform* prev = nullptr;
        for (int i = 0; i < 2000; i++) {
            GameObject* node = new_game_object(prev);
            chain.push_back(node);
            prev = node->transform();
        }
        chain[0]->set_active_self(false);
        expect(!chain.back()->active_in_hierarchy(), "cache: deep chain deactivates leaf iteratively");
        chain[0]->set_active_self(true);
        expect(chain.back()->active_in_hierarchy(), "cache: deep chain reactivates leaf iteratively");
        for (int i = 1999; i >= 0; i--) {
            retire_object(chain[size_t(i)]->transform());
            retire_object(chain[size_t(i)]);
        }
        flush_graveyard();
    }

    // GetComponent(s)InChildren's active rule. The searched class is a stand-in: a component matches when its managed
    // class is that very pointer (managed::is_subclass returns before asking the runtime).
    {
        static int stand_in = 0;
        auto* klass = reinterpret_cast<Il2CppClass*>(&stand_in);
        auto with_script = [&](GameObject* go) {
            auto* mb = new MonoBehaviour();
            go->add_component(mb);
            mb->managed_class.store(klass);
            return mb;
        };
        GameObject* root = new_game_object();
        root->set_active_self(false);  // an inactive root ...
        GameObject* in_root = new_game_object(root->transform());
        MonoBehaviour* in_child = with_script(in_root);  // ... with an active child holding the component
        expect(player::get_component_in_children(root, klass, false) == in_child,
               "InChildren: an active child under an inactive root is found");

        GameObject* top = new_game_object();
        GameObject* off = new_game_object(top->transform());
        off->set_active_self(false);
        GameObject* grandchild = new_game_object(off->transform());  // active itself, under an inactive child
        MonoBehaviour* in_grandchild = with_script(grandchild);
        expect(player::get_component_in_children(top, klass, false) == nullptr,
               "InChildren: an active grandchild under an inactive child is not found");
        expect(player::get_component_in_children(top, klass, true) == in_grandchild,
               "InChildren: includeInactive finds it");
        std::vector<Component*> found;
        player::get_components(root, klass, true, false, false, found);
        expect(found.size() == 1 && found[0] == in_child, "InChildren (all): the active child under an inactive root");
        found.clear();
        player::get_components(top, klass, true, false, false, found);
        expect(found.empty(), "InChildren (all): nothing under an inactive child");
    }

    return radical::test::summary("layers_active");
}
