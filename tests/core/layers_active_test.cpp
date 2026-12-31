// Layer names and the obsolete GameObject.active, linked against the whole runtime with no managed runtime loaded:
// - assets::name_to_layer / layer_to_name (LayerMask.NameToLayer / LayerToName) over a TagManager's layer names;
// - GameObject.active reads activeInHierarchy and writes as SetActive (the get_active / set_active icalls);
// - GetComponent(s)InChildren without includeInactive: the GameObject it is called on is searched whatever its state,
//   and below it every GameObject that is active itself, but nothing under a child that isn't.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "assets/assets.h"
#include "assets/settings.h"
#include "assets/scene.h"
#include "core/object.h"
#include "player/player.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

namespace radical::bindings {
std::vector<Object*> find_objects_of_type_for_test(Il2CppClass* k);
}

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

RADICAL_TEST_MAIN() {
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

    // Active SpriteRenderer layer-bucket tracking across SetActive, SetParent, retire, and prefabs.
    {
        GameObject* parent = new_game_object();
        GameObject* child = new_game_object(parent->transform());
        child->layer = 5;
        bump_layer_generation();
        auto* sr = new render::SpriteRenderer();
        expect(sr->active_slot == -1, "sprite active list: unattached SpriteRenderer is not listed");
        child->add_component(sr);
        expect(sr->active_slot >= 0 && sr->active_layer == 5,
               "sprite active list: attaching to active GameObject lists in its layer");

        parent->set_active_self(false);
        expect(sr->active_slot == -1, "sprite active list: deactivating ancestor removes SpriteRenderer");
        parent->set_active_self(true);
        expect(sr->active_slot >= 0 && sr->active_layer == 5,
               "sprite active list: reactivating ancestor restores SpriteRenderer");

        GameObject* off_parent = new_game_object();
        off_parent->set_active_self(false);
        child->transform()->set_parent(off_parent->transform(), false);
        expect(sr->active_slot == -1, "sprite active list: reparenting under inactive parent removes SpriteRenderer");
        child->transform()->set_parent(nullptr, false);
        expect(sr->active_slot >= 0, "sprite active list: detaching to top-level restores SpriteRenderer");

        retire_object(sr);
        expect(sr->active_slot == -1, "sprite active list: retiring SpriteRenderer removes it");

        // Persistent prefab SpriteRenderers are never listed, including when persistent_asset is set after attach
        // (as assets::finish() does for prefabs).
        GameObject* prefab = new_game_object();
        prefab->persistent_asset = true;
        auto* prefab_sr = new render::SpriteRenderer();
        prefab_sr->persistent_asset = true;
        prefab->add_component(prefab_sr);
        expect(prefab_sr->active_slot == -1, "sprite active list: prefab SpriteRenderer is excluded");

        GameObject* late_prefab = new_game_object();
        auto* late_sr = new render::SpriteRenderer();
        late_prefab->add_component(late_sr);
        expect(late_sr->active_slot >= 0, "sprite active list: attached before finish() enters list");
        late_prefab->persistent_asset = true;
        notify_persistent_asset_changed(late_prefab);
        expect(late_sr->active_slot == -1,
               "sprite active list: notify_persistent_asset_changed on GameObject evicts late-finished prefab");

        retire_object(late_sr);
        retire_object(late_prefab);
        retire_object(prefab_sr);
        retire_object(prefab);
        retire_object(child);
        retire_object(off_parent);
        retire_object(parent);
        flush_graveyard();
    }

    // Deferred scene-load wiring: inactive parent with active child (+ observed SpriteRenderer) gets accurate
    // active_in_hierarchy and ActiveSpriteTable state from refresh_loaded_scene_active() before any Awake runs.
    {
        auto* parent = new GameObject();
        auto* child = new GameObject();
        auto* active_root = new GameObject();
        auto* active_child = new GameObject();
        parent->set_active_self(false);
        child->set_active_self(true);
        active_root->set_active_self(true);
        active_child->set_active_self(true);
        auto* pt = new Transform();
        auto* ct = new Transform();
        auto* art = new Transform();
        auto* act = new Transform();
        ct->parent = pt;
        pt->children.push_back(ct);
        act->parent = art;
        art->children.push_back(act);
        auto* child_sr = new render::SpriteRenderer();
        auto* active_sr = new render::SpriteRenderer();
        // Wire with refresh_active=false, matching load_game_object during load_scene().
        parent->add_component(pt, false);
        child->add_component(ct, false);
        child->add_component(child_sr, false);
        active_root->add_component(art, false);
        active_child->add_component(act, false);
        active_child->add_component(active_sr, false);

        std::vector<GameObject*> loaded = {parent, child, active_root, active_child};
        assets::refresh_loaded_scene_active(loaded);
        expect(!parent->active_in_hierarchy() && !child->active_in_hierarchy(),
               "scene-load pass: active child under inactive parent is inactive before Awake");
        expect(child_sr->active_slot == -1,
               "scene-load pass: inactive child's SpriteRenderer is evicted from active list");
        expect(active_root->active_in_hierarchy() && active_child->active_in_hierarchy() && active_sr->active_slot >= 0,
               "scene-load pass: active root/child and its SpriteRenderer stay active");

        retire_object(child_sr);
        retire_object(active_sr);
        retire_object(ct);
        retire_object(pt);
        retire_object(act);
        retire_object(art);
        retire_object(child);
        retire_object(parent);
        retire_object(active_child);
        retire_object(active_root);
        flush_graveyard();
    }

    // FindObjectsByType adaptive cache: churning MonoBehaviours across calls produces identical results on the
    // linear-fallback path (generation changed) and cached by_class path (stable generation), including subclasses.
    {
        static int tag_a = 0, tag_sub_a = 0, tag_b = 0;
        auto* class_a = reinterpret_cast<Il2CppClass*>(&tag_a);
        auto* class_sub_a = reinterpret_cast<Il2CppClass*>(&tag_sub_a);
        auto* class_b = reinterpret_cast<Il2CppClass*>(&tag_b);
        auto prev_is_sub = il2cpp::il2cpp_class_is_subclass_of;
        il2cpp::il2cpp_class_is_subclass_of = +[](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
            return k == base ||
                   (k == reinterpret_cast<Il2CppClass*>(&tag_sub_a) &&
                    base == reinterpret_cast<Il2CppClass*>(&tag_a));
        };
        auto make_mb = [](Il2CppClass* k) {
            auto* mb = new MonoBehaviour();
            mb->managed_class.store(k, std::memory_order_release);
            return mb;
        };
        MonoBehaviour* a1 = make_mb(class_a);
        MonoBehaviour* b1 = make_mb(class_b);
        MonoBehaviour* a2 = make_mb(class_sub_a);

        // Call 1 after churn -> linear fallback; Call 2 same gen -> builds by_class; Call 3 same gen -> cache hit.
        std::vector<Object*> lin1 = bindings::find_objects_of_type_for_test(class_a);
        std::vector<Object*> build1 = bindings::find_objects_of_type_for_test(class_a);
        std::vector<Object*> hit1 = bindings::find_objects_of_type_for_test(class_a);
        expect(lin1.size() == 2 && ((lin1[0] == a1 && lin1[1] == a2) || (lin1[0] == a2 && lin1[1] == a1)),
               "FindObjectsByType linear fallback finds base and subclass");
        expect(build1 == lin1 && hit1 == lin1, "FindObjectsByType cached build and hit match linear fallback");

        // Churn: retire a1 and add a3; verify linear fallback matches rebuilt cache.
        retire_object(a1);
        MonoBehaviour* a3 = make_mb(class_a);
        std::vector<Object*> lin2 = bindings::find_objects_of_type_for_test(class_a);
        std::vector<Object*> build2 = bindings::find_objects_of_type_for_test(class_a);
        std::vector<Object*> hit2 = bindings::find_objects_of_type_for_test(class_a);
        expect(lin2.size() == 2 && ((lin2[0] == a2 && lin2[1] == a3) || (lin2[0] == a3 && lin2[1] == a2)),
               "FindObjectsByType linear fallback reflects churn");
        expect(build2 == lin2 && hit2 == lin2, "FindObjectsByType post-churn cached path matches linear fallback");
        std::vector<Object*> b_res = bindings::find_objects_of_type_for_test(class_b);
        expect(b_res.size() == 1 && b_res[0] == b1, "FindObjectsByType finds B without cross-class leakage");

        // Same-batch add+destroy and lazy managed_class promotion under incremental delta tracking.
        MonoBehaviour* transient = make_mb(class_a);
        delete transient;
        MonoBehaviour* lazy = new MonoBehaviour();
        std::vector<Object*> before_bind = bindings::find_objects_of_type_for_test(class_b);
        expect(before_bind.size() == 1 && before_bind[0] == b1,
               "FindObjectsByType ignores transient deleted object and untyped object before class bind");
        lazy->managed_class.store(class_b, std::memory_order_release);
        std::vector<Object*> after_bind = bindings::find_objects_of_type_for_test(class_b);
        expect(after_bind.size() == 2 &&
                   ((after_bind[0] == b1 && after_bind[1] == lazy) ||
                    (after_bind[0] == lazy && after_bind[1] == b1)),
               "FindObjectsByType promotes lazily bound MonoBehaviour on unchanged generation");

        // Interface and ScriptableObject queries still match objects stored under ClassID::MonoBehaviour
        // even when managed::classes.mono_behaviour is unrelated to the queried type.
        static int tag_mb_base = 0, tag_so_base = 0, tag_so_sub = 0, tag_iface = 0, tag_other = 0;
        auto* class_so_base = reinterpret_cast<Il2CppClass*>(&tag_so_base);
        auto* class_so_sub = reinterpret_cast<Il2CppClass*>(&tag_so_sub);
        auto* prev_mb_cls = managed::classes.mono_behaviour;
        auto* prev_so_cls = managed::classes.scriptable_object;
        auto* prev_get_flags = il2cpp::il2cpp_class_get_flags;
        managed::classes.mono_behaviour = reinterpret_cast<Il2CppClass*>(&tag_mb_base);
        managed::classes.scriptable_object = class_so_base;
        MonoBehaviour* so1 = make_mb(class_so_sub);
        il2cpp::il2cpp_class_get_flags = +[](const Il2CppClass* k) -> int {
            return k == reinterpret_cast<const Il2CppClass*>(&tag_iface) ? 0x20 : 0;
        };
        il2cpp::il2cpp_class_is_subclass_of = +[](Il2CppClass* k, Il2CppClass* base, bool check_ifaces) -> bool {
            if (k == base) return true;
            if (k == reinterpret_cast<Il2CppClass*>(&tag_a) &&
                base == reinterpret_cast<Il2CppClass*>(&tag_mb_base))
                return true;
            if (k == reinterpret_cast<Il2CppClass*>(&tag_b) &&
                base == reinterpret_cast<Il2CppClass*>(&tag_mb_base))
                return true;
            if (k == reinterpret_cast<Il2CppClass*>(&tag_so_sub) &&
                base == reinterpret_cast<Il2CppClass*>(&tag_so_base))
                return true;
            if (check_ifaces && k == reinterpret_cast<Il2CppClass*>(&tag_a) &&
                base == reinterpret_cast<Il2CppClass*>(&tag_iface))
                return true;
            return false;
        };
        std::vector<Object*> iface_res =
            bindings::find_objects_of_type_for_test(reinterpret_cast<Il2CppClass*>(&tag_iface));
        expect(iface_res.size() == 1 && iface_res[0] == a3,
               "FindObjectsByType still scans MonoBehaviours for interface queries");
        std::vector<Object*> so_base_res = bindings::find_objects_of_type_for_test(class_so_base);
        expect(so_base_res.size() == 1 && so_base_res[0] == so1,
               "FindObjectsByType finds ScriptableObject assets stored as ClassID::MonoBehaviour");
        std::vector<Object*> so_sub_res = bindings::find_objects_of_type_for_test(class_so_sub);
        expect(so_sub_res.size() == 1 && so_sub_res[0] == so1,
               "FindObjectsByType finds derived ScriptableObject assets stored as ClassID::MonoBehaviour");
        std::vector<Object*> other_res =
            bindings::find_objects_of_type_for_test(reinterpret_cast<Il2CppClass*>(&tag_other));
        expect(other_res.empty(), "FindObjectsByType skips MonoBehaviours for unrelated non-interface types");

        // Changing an already-indexed object's managed_class must not return stale matches from its old bucket.
        a3->managed_class.store(class_b, std::memory_order_release);
        std::vector<Object*> after_reclass_a = bindings::find_objects_of_type_for_test(class_a);
        expect(after_reclass_a.empty(),
               "FindObjectsByType filters out and re-buckets an object whose managed_class changed");
        std::vector<Object*> after_reclass_b = bindings::find_objects_of_type_for_test(class_b);
        bool saw_a3_in_b = false;
        for (Object* o : after_reclass_b)
            if (o == a3) saw_a3_in_b = true;
        expect(saw_a3_in_b, "FindObjectsByType finds re-bucketed object under its new managed_class");

        // Deterministic slot order across multiple buckets and after swap-remove churn.
        bool sorted_by_slot = true;
        for (size_t i = 1; i < after_reclass_b.size(); i++) {
            if (after_reclass_b[i - 1]->slot >= after_reclass_b[i]->slot) sorted_by_slot = false;
        }
        expect(after_reclass_b.size() >= 2 && sorted_by_slot,
               "FindObjectsByType default sort_by_slot preserves deterministic ascending slot order");

        // note_object_reclassified() moves an object even when the old bucket is not queried first.
        b1->managed_class.store(class_a, std::memory_order_release);
        note_object_reclassified(b1);
        std::vector<Object*> direct_reclass_a = bindings::find_objects_of_type_for_test(class_a);
        expect(direct_reclass_a.size() == 1 && direct_reclass_a[0] == b1,
               "note_object_reclassified() moves object immediately for queries on its new class");

        // Untyped Placeholders stay fast-skipped across stable queries and promote when managed_class is later assigned;
        // snapshot_guard(), managed_class_epoch(), and live_classes_generation() track transitions accurately.
        {
            const uint64_t lcg0 = live_classes_generation();
            const uint64_t mce0 = managed_class_epoch();
            auto* ph1 = new Placeholder();
            auto* ph2 = new Placeholder();
            expect(live_classes_generation() > lcg0,
                   "live_classes_generation advances when Placeholder class becomes non-empty");
            {
                const ObjectSnapshot g = snapshot_guard();
                expect(g.empty(), "snapshot_guard returns an empty zero-copy ObjectSnapshot");
            }
            std::vector<Object*> ph_before = bindings::find_objects_of_type_for_test(class_a);
            expect(ph_before.size() == 1 && ph_before[0] == b1,
                   "untyped Placeholders do not leak into concrete MonoBehaviour queries");
            // Same-value store does not bump managed_class_epoch; distinct store does.
            ph1->managed_class.store(nullptr, std::memory_order_release);
            expect(managed_class_epoch() == mce0, "no-op managed_class store does not bump managed_class_epoch");
            ph1->managed_class.store(class_a, std::memory_order_release);
            expect(managed_class_epoch() > mce0, "changing managed_class bumps managed_class_epoch");
            std::vector<Object*> ph_after = bindings::find_objects_of_type_for_test(class_a);
            expect(ph_after.size() == 2 &&
                       ((ph_after[0] == b1 && ph_after[1] == ph1) || (ph_after[0] == ph1 && ph_after[1] == b1)),
                   "lazily typed Placeholder is promoted on unchanged class generation");
            retire_object(ph1);
            retire_object(ph2);
        }

        // REVIEW REPRO (PR #358): an untyped Placeholder whose serialized_class_id changes after a query is cached.
        {
            static int tag_eng_x = 0, tag_eng_y = 0;
            auto* eng_x = reinterpret_cast<Il2CppClass*>(&tag_eng_x);
            auto* eng_y = reinterpret_cast<Il2CppClass*>(&tag_eng_y);
            Il2CppClass* prev_obj = managed::classes.object;
            managed::classes.object = eng_x;
            Il2CppClass* got_x = assets::engine_class(900001);
            managed::classes.object = eng_y;
            Il2CppClass* got_y = assets::engine_class(900002);
            managed::classes.object = prev_obj;
            expect(got_x == eng_x && got_y == eng_y, "repro: engine_class stubs");
            auto* ph = new Placeholder();
            ph->serialized_class_id = 900001;
            std::vector<Object*> r0 = bindings::find_objects_of_type_for_test(eng_y);
            std::vector<Object*> r0b = bindings::find_objects_of_type_for_test(eng_y);
            expect(r0.empty() && r0b.empty(), "repro: untyped placeholder of class X does not match Y");
            ph->serialized_class_id = 900002;
            std::vector<Object*> r1 = bindings::find_objects_of_type_for_test(eng_y);
            std::printf("REPRO serialized-class change: %zu result(s)\n", r1.size());
            expect(r1.size() == 1 && r1[0] == ph, "repro: untyped placeholder retyped to Y is found");
            retire_object(ph);
            flush_graveyard();
        }

        // REVIEW REPRO (PR #362): untyped Placeholder retype concurrent with removing a typed Placeholder
        // (both class_generation and managed_class_epoch advance together).
        {
            static int tag_rx = 0, tag_ry = 0, tag_rother = 0;
            auto* rx = reinterpret_cast<Il2CppClass*>(&tag_rx);
            auto* ry = reinterpret_cast<Il2CppClass*>(&tag_ry);
            auto* rother = reinterpret_cast<Il2CppClass*>(&tag_rother);
            Il2CppClass* prev_obj = managed::classes.object;
            managed::classes.object = rx;
            expect(assets::engine_class(900011) == rx, "repro #362: engine_class stub X");
            managed::classes.object = ry;
            expect(assets::engine_class(900012) == ry, "repro #362: engine_class stub Y");
            managed::classes.object = prev_obj;

            auto* p = new Placeholder();
            p->serialized_class_id = 900011;
            auto* typed = new Placeholder();
            typed->managed_class.store(rother, std::memory_order_release);
            expect(bindings::find_objects_of_type_for_test(ry).empty(), "repro #362: warm cache before retype");
            expect(bindings::find_objects_of_type_for_test(ry).empty(), "repro #362: warm query for target class");
            retire_object(typed);
            p->serialized_class_id = 900012;
            std::vector<Object*> found = bindings::find_objects_of_type_for_test(ry);
            std::vector<Object*> again = bindings::find_objects_of_type_for_test(ry);
            expect(found.size() == 1 && found[0] == p && again == found,
                   "repro #362: placeholder retype stays visible when generation and bind epoch change together");
            retire_object(p);
            flush_graveyard();
        }

        managed::classes.mono_behaviour = prev_mb_cls;
        managed::classes.scriptable_object = prev_so_cls;
        il2cpp::il2cpp_class_get_flags = prev_get_flags;
        il2cpp::il2cpp_class_is_subclass_of = prev_is_sub;
        retire_object(so1);
        retire_object(lazy);
        retire_object(a2);
        retire_object(a3);
        retire_object(b1);
        flush_graveyard();
    }

    // graveyard_flush_epoch() advances only when retired objects are freed, and player::set_active()
    // handles deep/wide (>32 children) hierarchies, inactive child pruning, and MonoBehaviour wake/disable.
    {
        const uint64_t ep0 = graveyard_flush_epoch();
        flush_graveyard();
        expect(graveyard_flush_epoch() == ep0, "empty flush_graveyard does not advance graveyard_flush_epoch");

        GameObject* root = new_game_object();
        std::vector<GameObject*> children;
        std::vector<MonoBehaviour*> mbs;
        for (int i = 0; i < 40; i++) {
            GameObject* ch = new_game_object(root->transform());
            auto* mb = new MonoBehaviour();
            mb->execution_order = (i % 3) - 1;
            ch->add_component(mb);
            if (i % 2 == 0) ch->set_active_self(false);  // half inactive: pruned during parent SetActive
            children.push_back(ch);
            mbs.push_back(mb);
        }
        player::set_active(root, false);
        expect(!root->active_in_hierarchy(), "wide set_active(false) deactivates root");
        for (int i = 0; i < 40; i++) {
            expect(!children[i]->active_in_hierarchy(), "wide set_active(false) deactivates all 40 children");
            expect(!mbs[i]->enabled_active, "wide set_active(false) disables active MonoBehaviours");
        }
        player::set_active(root, true);
        expect(root->active_in_hierarchy(), "wide set_active(true) reactivates root");
        for (int i = 0; i < 40; i++) {
            const bool want = (i % 2 != 0);
            expect(children[i]->active_in_hierarchy() == want,
                   "wide set_active(true) preserves activeSelf on all 40 children");
            expect(mbs[i]->enabled_active == want,
                   "wide set_active(true) wakes active children and skips inactive subtrees");
        }
        player::destroy_immediate(root);
        const uint64_t ep1 = graveyard_flush_epoch();
        flush_graveyard();
        expect(graveyard_flush_epoch() == ep1 + 1, "flush_graveyard with retired objects advances epoch");
    }

    return radical::test::summary("layers_active");
}
