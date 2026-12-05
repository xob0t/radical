// Layer names and the obsolete GameObject.active, linked against the whole runtime with no managed runtime loaded:
// - assets::name_to_layer / layer_to_name (LayerMask.NameToLayer / LayerToName) over a TagManager's layer names;
// - GameObject.active reads activeInHierarchy and writes as SetActive (the get_active / set_active icalls).
#include <cstdint>
#include <cstdio>

#include "assets/settings.h"
#include "core/object.h"
#include "player/player.h"
#include "scripting/icalls.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    void* fn = icalls::registered_for_test(name);
    if (!fn) std::printf("FAIL: no icall %s\n", name), g_failures++;
    return reinterpret_cast<F>(fn);
}

GameObject* new_game_object(Transform* parent = nullptr) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    go->active = true;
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
    expect(!parent->active, "active = false deactivates the object itself (SetActive)");
    expect(child->active && !get_active(intptr_t(child)), "active reads activeInHierarchy: false under an inactive parent");
    set_active(intptr_t(parent), true);
    expect(parent->active && get_active(intptr_t(child)), "active = true reactivates it");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
