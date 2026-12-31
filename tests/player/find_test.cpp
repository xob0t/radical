// GameObject.Find (player::find_game_object): active scene objects only, by name or by a '/' path (a leading '/' from a
// root), of several the one active first (Unity's active list; tests/conformance's find probe records Unity's); the index follows objects made, destroyed, renamed, activated and deactivated.
// Also times a call against the registry scan it replaced, with many objects (printed, not checked). Headless.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "core/object.h"
#include "core/profile.h"
#include "player/active.h"
#include "player/player.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

GameObject* make(const char* name, GameObject* parent = nullptr) {
    GameObject* go = player::create_game_object(name);
    go->scene_handle = 1;
    if (parent) player::set_parent(go->transform(), parent->transform(), true);
    return go;
}

// The registry scan GameObject.Find was before the index (bindings/resources.cpp until this change), for timing.
GameObject* scan_find(const std::string& path) {
    const bool rooted = !path.empty() && path[0] == '/';
    std::vector<std::string> parts;
    for (size_t pos = rooted ? 1 : 0; pos <= path.size();) {
        size_t slash = path.find('/', pos);
        if (slash == std::string::npos) slash = path.size();
        parts.push_back(path.substr(pos, slash - pos));
        pos = slash + 1;
    }
    GameObject* best = nullptr;
    for (Object* o : all_objects()) {
        auto* go = o->class_id == ClassID::GameObject && !o->destroying ? static_cast<GameObject*>(o) : nullptr;
        if (!go || go->persistent_asset || go->name != parts.back() || !player::active_in_hierarchy(go)) continue;
        if (best && best->instance_id < go->instance_id) continue;
        Transform* t = go->transform();
        bool ok = t != nullptr;
        for (size_t i = parts.size() - 1; ok && i-- > 0;) {
            t = t->parent;
            ok = t && t->game_object && t->game_object->name == parts[i];
        }
        if (ok && rooted && t && t->parent) ok = false;
        if (ok) best = go;
    }
    return best;
}

template <class F>
double ns_per_call(int calls, F f) {
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < calls; i++) f();
    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / calls;
}

}  // namespace

RADICAL_TEST_MAIN() {
    profile::set_main_thread();
    GameObject* level = make("Level");
    GameObject* enemies = make("Enemies", level);
    GameObject* a = make("Enemy", enemies);
    GameObject* b = make("Enemy", enemies);
    GameObject* boss = make("Boss", level);
    GameObject* hud = make("HUD");

    expect(player::find_game_object("Enemy") == a, "a name: the earliest made of several");
    expect(player::find_game_object("Level/Enemies/Enemy") == a, "a path");
    expect(player::find_game_object("Enemies/Enemy") == a, "a path need not start at a root");
    expect(player::find_game_object("/Level/Enemies/Enemy") == a, "a rooted path");
    expect(player::find_game_object("/Enemies/Enemy") == nullptr, "a rooted path whose first part isn't a root");
    expect(player::find_game_object("Level/Enemy") == nullptr, "a path with a wrong parent");
    expect(player::find_game_object("/HUD") == hud && player::find_game_object("HUD") == hud, "a root");
    expect(player::find_game_object("Nobody") == nullptr, "no such name");

    a->set_active_self(false);
    expect(player::find_game_object("Enemy") == b, "inactive objects aren't found");
    enemies->set_active_self(false);
    expect(player::find_game_object("Enemy") == nullptr, "nor those under an inactive parent");
    enemies->set_active_self(true);
    expect(player::find_game_object("Enemy") == b, "activated together again: in hierarchy order");
    a->set_active_self(true);
    expect(player::find_game_object("Enemy") == b, "one activated again goes after the others (Unity's active list)");
    GameObject* late_enemy = make("Enemy");
    expect(player::find_game_object("Enemy") == b, "a new one after those already active");
    retire_object(late_enemy);
    // A subtree activated at once: its objects in hierarchy order (parents first, siblings in order).
    enemies->set_active_self(false);
    enemies->set_active_self(true);
    expect(player::find_game_object("Enemy") == a, "a subtree activated at once: siblings in order");
    // Reordered after: the order they were activated in stands (Unity's active list).
    {
        auto& kids = enemies->transform()->children;
        auto ia = std::find(kids.begin(), kids.end(), a->transform());
        auto ib = std::find(kids.begin(), kids.end(), b->transform());
        std::iter_swap(ia, ib);
    }
    expect(player::find_game_object("Enemy") == a, "siblings reordered after activation: activation order stands");

    a->name = "Dead";
    expect(player::find_game_object("Enemy") == b && player::find_game_object("Dead") == a, "a rename");
    boss->persistent_asset = true;
    expect(player::find_game_object("Boss") == nullptr, "no assets (prefabs)");
    boss->persistent_asset = false;
    retire_object(b);
    expect(player::find_game_object("Enemy") == nullptr, "a destroyed object isn't found");
    GameObject* c = make("Enemy", enemies);
    expect(player::find_game_object("Enemy") == c, "a new one is");
    GameObject* late = player::create_game_object("");
    late->scene_handle = 1;
    player::find_game_object("Enemy");  // indexed while unnamed
    late->name = "Late";
    expect(player::find_game_object("Late") == late, "an object named after it was indexed");
    flush_graveyard();

    // Timing: many objects, as a level with a few thousand GameObjects (each with its Transform) has.
    for (int i = 0; i < 4000; i++) make(("Prop" + std::to_string(i)).c_str(), i % 2 ? level : nullptr);
    const int calls = 2000;
    GameObject* hit = nullptr;
    const double scan_ns = ns_per_call(calls, [&] { hit = scan_find("Level/Enemies/Enemy"); });
    expect(hit == c, "the old scan agrees");
    const double index_ns = ns_per_call(calls, [&] { hit = player::find_game_object("Level/Enemies/Enemy"); });
    expect(hit == c, "the index agrees");
    std::printf("GameObject.Find with %zu objects: registry scan %.0f ns/call, index %.0f ns/call\n",
                size_t(live_object_count()), scan_ns, index_ns);

    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("find: all passed\n");
    return 0;
}
