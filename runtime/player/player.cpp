#include "player/player.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <tuple>
#include <unordered_set>

#include "assets/asset_objects.h"
#include "animation/animation.h"
#include "animation/data.h"
#include "animation/timeline.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "assets/scene.h"
#include "assets/settings.h"
#include "audio/audio.h"
#include "core/env_switch.h"
#include "core/frame_counts.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "input/input.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#include "player/first_use.h"
#include "player/player_loop.h"
#include "player/player_test_hooks.h"
#include "player/report.h"
#include "player/runtime_init.h"
#include "player/screen.h"
#include "player/stats.h"
#include "player/state_hash.h"
#include "player/test_calls.h"
#include "text/font.h"
#include "player/timing.h"
#include "render/line.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "scripting/gc.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/block_cache.h"

namespace radical::player {

State state;

namespace {

// Script messages, looked up once per class. Walks the class and its parents up to (not
// including) UnityEngine.MonoBehaviour, most derived first, so overrides win.
struct Messages {
    const MethodInfo* default_ctor = nullptr;
    const MethodInfo* awake = nullptr;
    const MethodInfo* on_enable = nullptr;
    const MethodInfo* on_disable = nullptr;
    const MethodInfo* on_destroy = nullptr;
    const MethodInfo* start = nullptr;
    const MethodInfo* fixed_update = nullptr;
    const MethodInfo* update = nullptr;
    const MethodInfo* late_update = nullptr;
    const MethodInfo* on_pre_cull = nullptr;
    const MethodInfo* on_pre_render = nullptr;
    const MethodInfo* on_render_object = nullptr;
    const MethodInfo* on_post_render = nullptr;
    const MethodInfo* on_render_image = nullptr;
    const MethodInfo* on_application_focus = nullptr;
    const MethodInfo* on_application_pause = nullptr;
    const MethodInfo* on_became_visible = nullptr;
    const MethodInfo* on_became_invisible = nullptr;
    std::string full_name;
    report::MessageSlot* ctor_slot = nullptr;
    report::MessageSlot* awake_slot = nullptr;
    report::MessageSlot* on_enable_slot = nullptr;
    report::MessageSlot* on_disable_slot = nullptr;
    report::MessageSlot* start_slot = nullptr;
    report::MessageSlot* fixed_update_slot = nullptr;
    report::MessageSlot* update_slot = nullptr;
    report::MessageSlot* late_update_slot = nullptr;
    report::MessageSlot* on_render_object_slot = nullptr;
    profile::Counter* fixed_update_prof = nullptr;
    profile::Counter* update_prof = nullptr;
    profile::Counter* late_update_prof = nullptr;
    // RADICAL_PROFILE: the activation messages too, so a slow SetActive, Instantiate or scene load names its scripts.
    profile::Counter* awake_prof = nullptr;
    profile::Counter* on_enable_prof = nullptr;
    profile::Counter* on_disable_prof = nullptr;
    profile::Counter* start_prof = nullptr;
};

const char* class_assembly_name(Il2CppClass* klass);

std::unordered_map<Il2CppClass*, Messages> g_messages;

// uGUI's UIBehaviour declares these messages as empty virtuals: a script that doesn't override one has nothing to run,
// so the lookup stops there instead of sending every UI component an empty call on each activation.
bool is_noop_uibehaviour_message(Il2CppClass* owner, const char* name, uint32_t argc) {
    if (argc != 0 || !owner || !il2cpp::il2cpp_class_get_name || !il2cpp::il2cpp_class_get_namespace) return false;
    const char* cname = il2cpp::il2cpp_class_get_name(owner);
    const char* ns = il2cpp::il2cpp_class_get_namespace(owner);
    if (!cname || !ns || std::strcmp(cname, "UIBehaviour") != 0 || std::strcmp(ns, "UnityEngine.EventSystems") != 0)
        return false;
    return std::strcmp(name, "Awake") == 0 || std::strcmp(name, "OnEnable") == 0 || std::strcmp(name, "Start") == 0 ||
           std::strcmp(name, "OnDisable") == 0 || std::strcmp(name, "OnDestroy") == 0 ||
           std::strcmp(name, "OnRectTransformDimensionsChange") == 0 ||
           std::strcmp(name, "OnBeforeTransformParentChanged") == 0 ||
           std::strcmp(name, "OnTransformParentChanged") == 0 ||
           std::strcmp(name, "OnDidApplyAnimationProperties") == 0 ||
           std::strcmp(name, "OnCanvasGroupChanged") == 0 || std::strcmp(name, "OnCanvasHierarchyChanged") == 0;
}

const MethodInfo* find_message(Il2CppClass* klass, const char* name, uint32_t argc) {
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (is_noop_uibehaviour_message(k, name, argc)) return nullptr;
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (il2cpp::il2cpp_method_get_param_count(m) == argc && il2cpp::il2cpp_method_is_instance(m) &&
                std::strcmp(il2cpp::il2cpp_method_get_name(m), name) == 0 && !managed::takes_byref(m))
                return m;
        }
    }
    return nullptr;
}

void send_visibility_message(GameObject* go, render::VisibilityMessage which);

const Messages& messages_of(Il2CppClass* klass) {
    if (!klass) {
        static const Messages empty;
        return empty;
    }
    auto it = g_messages.find(klass);
    if (it != g_messages.end()) return it->second;
    Messages m;
    m.full_name = managed::class_full_name(klass);
    m.default_ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0);
    m.awake = find_message(klass, "Awake", 0);
    m.on_enable = find_message(klass, "OnEnable", 0);
    m.on_disable = find_message(klass, "OnDisable", 0);
    m.on_destroy = find_message(klass, "OnDestroy", 0);
    m.start = find_message(klass, "Start", 0);
    m.fixed_update = find_message(klass, "FixedUpdate", 0);
    m.update = find_message(klass, "Update", 0);
    m.late_update = find_message(klass, "LateUpdate", 0);
    m.on_pre_cull = find_message(klass, "OnPreCull", 0);
    m.on_pre_render = find_message(klass, "OnPreRender", 0);
    m.on_render_object = find_message(klass, "OnRenderObject", 0);
    m.on_post_render = find_message(klass, "OnPostRender", 0);
    m.on_render_image = find_message(klass, "OnRenderImage", 2);
    m.on_application_focus = find_message(klass, "OnApplicationFocus", 1);
    m.on_application_pause = find_message(klass, "OnApplicationPause", 1);
    m.on_became_visible = find_message(klass, "OnBecameVisible", 0);
    m.on_became_invisible = find_message(klass, "OnBecameInvisible", 0);
    // The renderers' visible set and its messages are kept only for games that have them (render/visibility.h).
    if (m.on_became_visible || m.on_became_invisible) {
        // Before any render can need it: a script's Camera.Render may be the first.
        render::set_visibility_message_hook(send_visibility_message);
        render::visibility_track_became_messages();
    }
    if (m.default_ctor) m.ctor_slot = report::message_slot(m.full_name + "..ctor");
    if (m.awake) m.awake_slot = report::message_slot(m.full_name + ".Awake");
    if (m.on_enable) m.on_enable_slot = report::message_slot(m.full_name + ".OnEnable");
    if (m.on_disable) m.on_disable_slot = report::message_slot(m.full_name + ".OnDisable");
    if (m.start) m.start_slot = report::message_slot(m.full_name + ".Start");
    if (m.fixed_update) m.fixed_update_slot = report::message_slot(m.full_name + ".FixedUpdate");
    if (m.update) m.update_slot = report::message_slot(m.full_name + ".Update");
    if (m.late_update) m.late_update_slot = report::message_slot(m.full_name + ".LateUpdate");
    if (m.on_render_object) m.on_render_object_slot = report::message_slot(m.full_name + ".OnRenderObject");
    if (profile::enabled()) {
        const char* asm_name = class_assembly_name(klass);
        if (m.fixed_update)
            m.fixed_update_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "FixedUpdate");
        if (m.update) m.update_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "Update");
        if (m.late_update)
            m.late_update_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "LateUpdate");
        if (m.awake) m.awake_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "Awake");
        if (m.on_enable) m.on_enable_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "OnEnable");
        if (m.on_disable) m.on_disable_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "OnDisable");
        if (m.start) m.start_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "Start");
    }
    std::string found;
    const std::pair<const char*, const MethodInfo*> all[] = {
        {"Awake", m.awake}, {"OnEnable", m.on_enable}, {"OnDisable", m.on_disable}, {"OnDestroy", m.on_destroy},
        {"Start", m.start}, {"FixedUpdate", m.fixed_update}, {"Update", m.update}, {"LateUpdate", m.late_update},
        {"OnPreCull", m.on_pre_cull}, {"OnPreRender", m.on_pre_render}, {"OnRenderObject", m.on_render_object},
        {"OnPostRender", m.on_post_render},
        {"OnRenderImage", m.on_render_image}, {"OnApplicationFocus", m.on_application_focus},
        {"OnApplicationPause", m.on_application_pause}, {"OnBecameVisible", m.on_became_visible},
        {"OnBecameInvisible", m.on_became_invisible}};
    for (auto& p : all)
        if (p.second) found += std::string(found.empty() ? "" : " ") + p.first;
    RLOG("player", "messages of %s: %s", m.full_name.c_str(), found.empty() ? "(none)" : found.c_str());
    return g_messages.emplace(klass, std::move(m)).first->second;
}

MonoBehaviour* live_mono_behaviour(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::MonoBehaviour) ? static_cast<MonoBehaviour*>(o) : nullptr;
}

GameObject* live_game_object(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::GameObject) ? static_cast<GameObject*>(o) : nullptr;
}

PlayableDirector* live_director(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::PlayableDirector) ? static_cast<PlayableDirector*>(o) : nullptr;
}

// Every MonoBehaviour in Unity's execution order (script execution order, then creation), kept until a
// MonoBehaviour is made or destroyed (class_generation), so a message pass doesn't collect and sort every script
// again. Each pass holds its list (shared) for its whole loop: a script that makes or destroys scripts during the
// pass makes the next pass rebuild it; scripts made during a pass wait for the next one. A listed script may be retired
// during the pass (is_destroyed()); the graveyard keeps its memory until the frame's end, after every pass, and a
// retirement changes the generation, so no list outlives it into the next frame.
using ScriptList = ClassCache<MonoBehaviour>::Snapshot;
struct DispatchEntry {
    MonoBehaviour* mb = nullptr;
    Il2CppObject* wrapper = nullptr;  // cached live wrapper (guarded by !mb->destroyed and wrapper_rebind_generation)
    const MethodInfo* method = nullptr;
    void* direct_fn = nullptr;        // direct void(Il2CppObject*) entry point when backend supports it + cctor done
    report::MessageSlot* slot = nullptr;
    profile::Counter* prof_counter = nullptr;
};
using DispatchList = std::shared_ptr<const std::vector<DispatchEntry>>;
struct ScriptOrder {
    ClassCache<MonoBehaviour> cache{ClassID::MonoBehaviour};
    ScriptList all;
    // The scripts whose class has a message (Messages member), or whose class wasn't bound when the list was made,
    // with their resolved MethodInfo and report slot cached per entry.
    std::vector<std::pair<const MethodInfo* Messages::*, DispatchList>> by_message;
} g_script_order;

const ScriptOrder& script_order() {
    bool rebuilt = false;
    g_script_order.all = g_script_order.cache.get_filtered(
        [](const MonoBehaviour* mb) {
            return mb && !mb->persistent_asset && (!mb->game_object || !mb->game_object->persistent_asset);
        },
        [](const MonoBehaviour* a, const MonoBehaviour* b) {
            if (a->execution_order != b->execution_order) return a->execution_order < b->execution_order;
            return a->creation < b->creation;
        },
        &rebuilt);
    if (rebuilt) g_script_order.by_message.clear();
    return g_script_order;
}

// The scripts that may have the message, in execution order: those whose class has it, with method and report slot.
DispatchList scripts_with(const MethodInfo* Messages::*which, const char* message_name) {
    script_order();
    for (const auto& [message, list] : g_script_order.by_message)
        if (message == which) return list;
    std::vector<DispatchEntry> out;
    std::unordered_map<Il2CppClass*, std::pair<const MethodInfo*, report::MessageSlot*>> by_class;
    for (MonoBehaviour* mb : *g_script_order.all) {
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) {
            out.push_back({mb, nullptr, nullptr, nullptr, nullptr, nullptr});
            continue;
        }
        auto it = by_class.find(klass);
        if (it == by_class.end()) {
            const MethodInfo* m = messages_of(klass).*which;
            report::MessageSlot* slot = m ? report::message_slot(managed::class_full_name(klass) + "." + message_name) : nullptr;
            it = by_class.emplace(klass, std::make_pair(m, slot)).first;
        }
        if (it->second.first) out.push_back({mb, nullptr, it->second.first, nullptr, it->second.second, nullptr});
    }
    DispatchList list = std::make_shared<const std::vector<DispatchEntry>>(std::move(out));
    g_script_order.by_message.emplace_back(which, list);
    return list;
}

// A listed script that is still there to get messages (not destroyed since the list was made).
inline bool listed_alive(const MonoBehaviour* mb) { return mb && !mb->destroyed && !mb->destroying; }

// The order of the per-frame lists (FixedUpdate, Update, LateUpdate, OnRenderObject): execution order, then the order
// the scripts were enabled (Unity appends a script to its list when it is enabled; MonoBehaviour::enable_seq).
inline bool script_order_less(const MonoBehaviour* a, const MonoBehaviour* b) {
    if (a->execution_order != b->execution_order) return a->execution_order < b->execution_order;
    if (a->enable_seq != b->enable_seq) return a->enable_seq < b->enable_seq;
    return a->creation < b->creation;
}

// The order an activation wakes scripts in (SetActive, Instantiate): execution order, then Unity's instance ID,
// highest first (MonoBehaviour::load_order): scripts loaded from a scene in reverse file order, then the ones made at
// run time in the order they were made.
inline bool activation_order_less(const MonoBehaviour* a, const MonoBehaviour* b) {
    if (a->execution_order != b->execution_order) return a->execution_order < b->execution_order;
    if (a->load_order != b->load_order) return a->load_order > b->load_order;
    return a->creation < b->creation;
}

// MonoBehaviour::enable_seq's source. A tick pass calls only the scripts enabled before it started.
uint64_t g_enable_seq = 0;

constexpr uint8_t kTickBitFixedUpdate = 1u << 0;
constexpr uint8_t kTickBitUpdate = 1u << 1;
constexpr uint8_t kTickBitLateUpdate = 1u << 2;
constexpr uint8_t kTickBitOnRenderObject = 1u << 3;

// Active, started scripts for the per-frame tick messages (FixedUpdate, Update, LateUpdate, OnRenderObject),
// maintained incrementally from lifecycle transitions (Start, OnEnable, OnDisable) and pruned before
// flush_graveyard(). Avoids rescanning and sorting all live MonoBehaviours on every spawn/destroy and avoids
// walking thousands of inactive or unstarted behaviours during every tick pass.
struct ActiveTickList {
    explicit ActiveTickList(uint8_t b) : bit(b) {}
    uint8_t bit = 0;
    std::vector<DispatchEntry> entries;
    std::shared_ptr<std::vector<DispatchEntry>> snapshot;
    uint32_t entries_rebind_gen = 0;
    uint32_t snapshot_rebind_gen = 0;
    bool dirty = false;
    bool needs_sort = false;
    uint64_t pruned_mb_gen = 0;

    void add(MonoBehaviour* mb, const MethodInfo* method, report::MessageSlot* slot,
             profile::Counter* prof_counter = nullptr) {
        if (!mb) return;
        if (mb->tick_mask & bit) {
            // Still listed from before a disable (pruned only at the next snapshot): enabled again, it moves to its
            // new place (enable_seq).
            needs_sort = dirty = true;
            return;
        }
        mb->tick_mask |= bit;
        if (!entries.empty() && script_order_less(mb, entries.back().mb)) needs_sort = true;
        const uint32_t cur_gen = managed::wrapper_rebind_generation();
        if (entries.empty()) entries_rebind_gen = cur_gen;
        void* direct_fn = (method && il2cpp::radical_method_direct_void0)
                              ? il2cpp::radical_method_direct_void0(method)
                              : nullptr;
        entries.push_back({mb, managed::bound_wrapper(mb), method, direct_fn, slot, prof_counter});
        dirty = true;
    }

    void mark_dirty() {
        if (entries.empty()) return;
        dirty = true;
    }

    void prune_dead(uint64_t mb_gen) {
        if (pruned_mb_gen == mb_gen) return;
        pruned_mb_gen = mb_gen;
        if (entries.empty()) {
            if (snapshot && snapshot.use_count() == 1) snapshot->clear();
            else snapshot.reset();
            return;
        }
        size_t out = 0;
        for (size_t i = 0; i < entries.size(); ++i) {
            MonoBehaviour* mb = entries[i].mb;
            if (!mb || mb->destroyed) {
                if (mb) mb->tick_mask &= uint8_t(~bit);
                continue;
            }
            if (out != i) entries[out] = entries[i];
            ++out;
        }
        if (out != entries.size() || dirty) {
            entries.resize(out);
            dirty = true;
            // Never leave a dead MonoBehaviour* inside snapshot across flush_graveyard().
            if (snapshot && snapshot.use_count() == 1) snapshot->clear();
            else snapshot.reset();
        }
    }

    DispatchList get_snapshot(uint32_t& out_rebind_gen) {
        if (entries.empty()) {
            dirty = false;
            out_rebind_gen = 0;
            return nullptr;
        }
        const uint32_t cur_gen = managed::wrapper_rebind_generation();
        if (!dirty && snapshot && !snapshot->empty() && snapshot_rebind_gen == cur_gen) {
            out_rebind_gen = snapshot_rebind_gen;
            return snapshot;
        }
        const bool refresh_wrappers = (entries_rebind_gen != cur_gen);
        auto direct_lookup = il2cpp::radical_method_direct_void0;
        size_t out = 0;
        for (size_t i = 0; i < entries.size(); ++i) {
            DispatchEntry& e = entries[i];
            MonoBehaviour* mb = e.mb;
            if (!listed_alive(mb) || !mb->enabled_active) {
                if (mb) mb->tick_mask &= uint8_t(~bit);
                continue;
            }
            if (refresh_wrappers || !e.wrapper) e.wrapper = managed::bound_wrapper(mb);
            if (!e.direct_fn && e.method && direct_lookup) e.direct_fn = direct_lookup(e.method);
            if (out != i) entries[out] = e;
            ++out;
        }
        entries.resize(out);
        if (needs_sort) {
            if (entries.size() > 1) {
                std::sort(entries.begin(), entries.end(),
                          [](const DispatchEntry& a, const DispatchEntry& b) { return script_order_less(a.mb, b.mb); });
            }
            needs_sort = false;
        }
        dirty = false;
        entries_rebind_gen = cur_gen;
        snapshot_rebind_gen = cur_gen;
        pruned_mb_gen = class_generation(ClassID::MonoBehaviour);
        if (entries.empty()) {
            if (snapshot && snapshot.use_count() == 1) snapshot->clear();
            else snapshot.reset();
            out_rebind_gen = cur_gen;
            return nullptr;
        }
        if (snapshot && snapshot.use_count() == 1) {
            *snapshot = entries;
        } else {
            snapshot = std::make_shared<std::vector<DispatchEntry>>(entries);
        }
        out_rebind_gen = snapshot_rebind_gen;
        return snapshot;
    }
};

struct ActiveTickLists {
    ActiveTickList fixed_update{kTickBitFixedUpdate};
    ActiveTickList update{kTickBitUpdate};
    ActiveTickList late_update{kTickBitLateUpdate};
    ActiveTickList on_render_object{kTickBitOnRenderObject};
} g_tick_lists;

ActiveTickList* active_tick_list_for(const MethodInfo* Messages::*which) {
    if (which == &Messages::fixed_update) return &g_tick_lists.fixed_update;
    if (which == &Messages::update) return &g_tick_lists.update;
    if (which == &Messages::late_update) return &g_tick_lists.late_update;
    if (which == &Messages::on_render_object) return &g_tick_lists.on_render_object;
    return nullptr;
}

// A script joins the FixedUpdate, Update and LateUpdate lists when it is enabled, started or not: as in Unity, a pass
// that reaches one whose Start hasn't run yet starts it first (send_all_impl; tests/conformance fixed-start). The
// OnRenderObject list takes it once it has started (note_tick_started).
void note_tick_active(MonoBehaviour* mb) {
    if (!mb || !mb->enabled_active || !listed_alive(mb) || mb->persistent_asset || !mb->game_object ||
        mb->game_object->persistent_asset)
        return;
    Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
    if (!klass) {
        g_tick_lists.fixed_update.add(mb, nullptr, nullptr);
        g_tick_lists.update.add(mb, nullptr, nullptr);
        g_tick_lists.late_update.add(mb, nullptr, nullptr);
        if (mb->did_start) g_tick_lists.on_render_object.add(mb, nullptr, nullptr);
        return;
    }
    const Messages& m = messages_of(klass);
    if (m.fixed_update) g_tick_lists.fixed_update.add(mb, m.fixed_update, m.fixed_update_slot, m.fixed_update_prof);
    if (m.update) g_tick_lists.update.add(mb, m.update, m.update_slot, m.update_prof);
    if (m.late_update) g_tick_lists.late_update.add(mb, m.late_update, m.late_update_slot, m.late_update_prof);
    if (m.on_render_object && mb->did_start)
        g_tick_lists.on_render_object.add(mb, m.on_render_object, m.on_render_object_slot);
}

// A script has just started: it joins the OnRenderObject list (it is in the others since it was enabled).
void note_tick_started(MonoBehaviour* mb) {
    if (!mb || !mb->enabled_active || !listed_alive(mb) || mb->persistent_asset || !mb->game_object ||
        mb->game_object->persistent_asset)
        return;
    Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
    const MethodInfo* oro = klass ? messages_of(klass).on_render_object : nullptr;
    if (!klass || oro) g_tick_lists.on_render_object.add(mb, oro, klass ? messages_of(klass).on_render_object_slot : nullptr);
}

void note_tick_inactive(MonoBehaviour* mb) {
    if (!mb) return;
    const uint8_t mask = mb->tick_mask;
    if (!mask) return;
    if (mask & kTickBitFixedUpdate) g_tick_lists.fixed_update.mark_dirty();
    if (mask & kTickBitUpdate) g_tick_lists.update.mark_dirty();
    if (mask & kTickBitLateUpdate) g_tick_lists.late_update.mark_dirty();
    if (mask & kTickBitOnRenderObject) g_tick_lists.on_render_object.mark_dirty();
}

void flush_graveyard_and_prune_ticks() {
    const uint64_t mb_gen = class_generation(ClassID::MonoBehaviour);
    g_tick_lists.fixed_update.prune_dead(mb_gen);
    g_tick_lists.update.prune_dead(mb_gen);
    g_tick_lists.late_update.prune_dead(mb_gen);
    g_tick_lists.on_render_object.prune_dead(mb_gen);
    flush_graveyard();
}

inline bool active_and_enabled(MonoBehaviour* mb) {
    return mb && !mb->destroying && mb->enabled && mb->game_object && !mb->persistent_asset &&
           !mb->game_object->persistent_asset && !mb->game_object->destroying && active_in_hierarchy(mb->game_object);
}

// Whether `method` returns IEnumerator: Unity starts such a Start, SendMessage receiver or physics message as a
// coroutine on its script (MonoBehaviour::InvokeMethodOrCoroutineChecked) instead of dropping the enumerator.
bool returns_enumerator(const MethodInfo* method) {
    static std::unordered_map<const MethodInfo*, bool> cache;
    if (!method) return false;
    auto it = cache.find(method);
    if (it != cache.end()) return it->second;
    bool yes = false;
    if (const Il2CppType* t = il2cpp::il2cpp_method_get_return_type ? il2cpp::il2cpp_method_get_return_type(method)
                                                                      : nullptr) {
        // By name: dn2cpp's class for a signature's type isn't always the one find_class returns.
        Il2CppClass* k = il2cpp::il2cpp_class_from_type(t);
        yes = k && managed::class_full_name(k) == "System.Collections.IEnumerator";
    }
    return cache.emplace(method, yes).first->second;
}

// Starts the enumerator a coroutine message returned on its script (the script may have gone in the call).
void start_message_coroutine(int32_t mb_id, Il2CppObject* enumerator, const char* message) {
    if (!enumerator) return;
    if (MonoBehaviour* owner = live_mono_behaviour(mb_id)) start_coroutine(owner, enumerator, message);
}

// Sends one message. Returns false if the script threw. `coroutine`: a receiver returning IEnumerator runs as a
// coroutine (Start, SendMessage, physics messages), as in Unity.
bool send(MonoBehaviour* mb, const MethodInfo* method, const char* message, void** args = nullptr,
          bool coroutine = false) {
    if (!method || !mb || mb->destroyed) return true;  // a destroyed script's wrapper is gone: never make a new one
    Il2CppObject* self = managed::wrapper_of(mb);
    if (!self) return true;
    std::string what = managed::class_full_name(mb->managed_class) + "." + message;
    std::string phase_before = icalls::current_phase();
    report::note_message_begin(what);
    const bool as_coroutine = coroutine && returns_enumerator(method);
    const int32_t mb_id = mb->instance_id;
    Il2CppObject* ret = nullptr;
    bool ok = managed::invoke(method, self, args, what.c_str(), as_coroutine ? &ret : nullptr);
    report::note_message(what, ok);
    if (ok && as_coroutine) start_message_coroutine(mb_id, ret, message);
    icalls::set_phase(phase_before);
    return ok;
}

// Fast path for passes with arguments (OnApplicationFocus / OnApplicationPause).
bool send_fast(MonoBehaviour* mb, const MethodInfo* method, report::MessageSlot* slot, const std::string& phase,
               uint64_t& phase_gen, void** args = nullptr) {
    if (!method || !mb || mb->destroyed) return true;
    Il2CppObject* self = managed::wrapper_of(mb);
    if (!self) return true;
    report::note_message_begin(slot);
    bool ok = managed::invoke(method, self, args, report::message_slot_name(slot));
    report::note_message(slot, ok);
    if (icalls::phase_generation() != phase_gen) {
        phase_gen = icalls::set_phase(phase);
    }
    return ok;
}

const char* class_assembly_name(Il2CppClass* klass) {
    if (!klass) return "";
    if (il2cpp::il2cpp_class_get_image && il2cpp::il2cpp_image_get_name) {
        if (const Il2CppImage* img = il2cpp::il2cpp_class_get_image(klass)) {
            if (const char* n = il2cpp::il2cpp_image_get_name(img); n && n[0]) return n;
        }
    }
    if (il2cpp::il2cpp_class_get_assemblyname) {
        if (const char* n = il2cpp::il2cpp_class_get_assemblyname(klass); n && n[0]) return n;
    }
    return "";
}

std::vector<int32_t> g_pending_starts;

void enqueue_pending_start(MonoBehaviour* mb) {
    if (!mb || mb->did_start || mb->start_pending) return;
    mb->start_pending = true;
    g_pending_starts.push_back(mb->instance_id);
}

// Sends one message using a pre-resolved MessageSlot* when the caller already manages phase.
bool send_slot(MonoBehaviour* mb, const MethodInfo* method, report::MessageSlot* slot, void** args = nullptr,
               const char* coroutine_name = nullptr, profile::Counter* prof = nullptr) {
    if (!method || !mb || mb->destroyed) return true;
    Il2CppObject* self = managed::wrapper_of(mb);
    if (!self) return true;
    profile::Scope timed(prof);  // a no-op without RADICAL_PROFILE (the counter is null then)
    report::note_message_begin(slot);
    const bool as_coroutine = coroutine_name && returns_enumerator(method);
    const int32_t mb_id = mb->instance_id;
    Il2CppObject* ret = nullptr;
    bool ok = managed::invoke(method, self, args, report::message_slot_name(slot), as_coroutine ? &ret : nullptr);
    report::note_message(slot, ok);
    if (ok && as_coroutine) start_message_coroutine(mb_id, ret, coroutine_name);
    return ok;
}

inline MonoBehaviour* resolve_mb_fast(MonoBehaviour* mb, int32_t id, uint64_t epoch0) {
    if (graveyard_flush_epoch() != epoch0) return live_mono_behaviour(id);
    return (mb && !mb->destroyed) ? mb : nullptr;
}

inline GameObject* resolve_go_fast(GameObject* go, int32_t id, uint64_t epoch0) {
    if (graveyard_flush_epoch() != epoch0) return live_game_object(id);
    return (go && !go->destroyed) ? go : nullptr;
}

inline PlayableDirector* resolve_director_fast(PlayableDirector* pd, int32_t id, uint64_t epoch0) {
    if (graveyard_flush_epoch() != epoch0) return live_director(id);
    return (pd && !pd->destroyed) ? pd : nullptr;
}

void awake_and_enable(MonoBehaviour* mb) {
    if (!mb || mb->destroying || mb->persistent_asset || !mb->game_object || mb->game_object->persistent_asset ||
        mb->game_object->destroying)
        return;
    if (!active_in_hierarchy(mb->game_object)) return;
    const Messages& m = messages_of(mb->managed_class);
    const bool run_awake = !mb->did_awake && m.awake != nullptr;
    if (!mb->did_awake && !m.awake) mb->did_awake = true;
    const bool can_enable = mb->enabled && !mb->enabled_active;
    if (!run_awake && (!can_enable || !m.on_enable)) {
        if (can_enable) {
            mb->enabled_active = true;
            mb->enable_seq = ++g_enable_seq;
            note_tick_active(mb);
            enqueue_pending_start(mb);
        }
        return;
    }
    const int32_t mb_id = mb->instance_id;
    const uint64_t epoch0 = graveyard_flush_epoch();
    // Restores the phase afterwards: AddComponent/SetActive/Instantiate from inside another message lands here.
    icalls::PhaseScope guard;
    if (run_awake) {
        mb->did_awake = true;
        const char* phase_name = report::message_slot_name(m.awake_slot);
        icalls::set_phase(phase_name, std::strlen(phase_name));
        send_slot(mb, m.awake, m.awake_slot, nullptr, nullptr, m.awake_prof);
        // Awake might have destroyed this object or disabled it.
        mb = resolve_mb_fast(mb, mb_id, epoch0);
        if (!mb || mb->destroying) return;
    }
    if (mb->enabled && !mb->enabled_active && mb->game_object && !mb->game_object->destroying &&
        active_in_hierarchy(mb->game_object)) {
        mb->enabled_active = true;
        mb->enable_seq = ++g_enable_seq;
        note_tick_active(mb);
        if (m.on_enable) {
            const char* phase_name = report::message_slot_name(m.on_enable_slot);
            icalls::set_phase(phase_name, std::strlen(phase_name));
            send_slot(mb, m.on_enable, m.on_enable_slot, nullptr, nullptr, m.on_enable_prof);
            mb = resolve_mb_fast(mb, mb_id, epoch0);
            if (!mb || mb->destroying) return;
        }
        if (mb->enabled_active) enqueue_pending_start(mb);
    }
}

void send_disable(MonoBehaviour* mb) {
    if (!mb || !mb->enabled_active) return;
    mb->enabled_active = false;
    mb->start_pending = false;
    note_tick_inactive(mb);
    const Messages& m = messages_of(mb->managed_class);
    if (!m.on_disable) return;
    const char* phase_name = report::message_slot_name(m.on_disable_slot);
    icalls::PhaseScope guard(phase_name, std::strlen(phase_name));
    send_slot(mb, m.on_disable, m.on_disable_slot, nullptr, nullptr, m.on_disable_prof);
}

}  // namespace

// MonoBehaviour.RaiseCancellation: cancels destroyCancellationToken's source, once, as the script is destroyed.
// Counted and phased as the script's message, so an exception from a cancel callback is reported under it.
void raise_cancellation(MonoBehaviour* mb) {
    if (!mb) return;
    mb->cancellation_raised.store(true);
    if (!mb->cancellation_token_created.exchange(false)) return;
    static const MethodInfo* raise = nullptr;
    static Il2CppClass* raise_cls = nullptr;
    if (managed::classes.mono_behaviour && raise_cls != managed::classes.mono_behaviour) {
        raise_cls = managed::classes.mono_behaviour;
        raise = il2cpp::il2cpp_class_get_method_from_name(raise_cls, "RaiseCancellation", 0);
    }
    if (!raise || !mb->managed_class.load()) return;
    struct PhaseGuard {
        std::string saved = icalls::current_phase();
        ~PhaseGuard() { icalls::set_phase(saved); }
    } guard;
    icalls::set_phase(managed::class_full_name(mb->managed_class) + ".RaiseCancellation");
    send(mb, raise, "RaiseCancellation");
}

void note_cancellation_token_created(MonoBehaviour* mb) {
    if (!mb) return;
    mb->cancellation_token_created.store(true);
    // First asked for once the destroy has raised it (in OnDestroy, in a cancel callback): cancelled at once.
    if (mb->destroying && mb->cancellation_raised.load() && profile::on_main()) raise_cancellation(mb);
}

namespace {

// OnDestroy goes to each awoken script exactly once, even when a nested destroy reaches it again.
void send_destroy(MonoBehaviour* mb) {
    if (!mb || mb->destroyed || mb->on_destroy_sent) return;
    raise_cancellation(mb);
    if (mb->destroyed || mb->on_destroy_sent) return;
    if (!mb->did_awake) return;
    mb->on_destroy_sent = true;
    const Messages& m = messages_of(mb->managed_class);
    if (!m.on_destroy) return;
    struct PhaseGuard {
        std::string saved = icalls::current_phase();
        ~PhaseGuard() { icalls::set_phase(saved); }
    } guard;
    icalls::set_phase(managed::class_full_name(mb->managed_class) + ".OnDestroy");
    send(mb, m.on_destroy, "OnDestroy");
}

// Object.Destroy's queue (destroy-timing conformance probe). A plain Destroy disables the object's scripts at once
// (OnDisable, `enabled` reads false; the GameObject stays active and its coroutines run on) and destroys it at Unity's
// next destroy point: after a FixedUpdate step's delayed calls, after Update's (its Starts, Invokes and yield-null
// coroutines), and after LateUpdate. A point after a pass of delayed calls takes only what was queued before that pass
// began (`seq`); one queued during it waits for the next point. A timed Destroy does nothing until it is due, then
// disables and destroys together.
struct PendingDestroy {
    int32_t instance_id = 0;
    double when = 0.0;
    uint64_t seq = 0;
    bool timed = false;
};
std::vector<PendingDestroy> g_pending_destroys;
uint64_t g_destroy_seq = 0;

// --- AsyncOperation & deferred scene loading ---------------------------------------------

// Unity's scene operations run one at a time in request order: a load held at 0.9 by
// allowSceneActivation = false blocks every operation queued after it. SceneManager.LoadScene
// (mustCompleteNextFrame) forces the operations before it, and itself, to finish on the next frame.
// Each one finishes at the start of a frame, before the Start pass, as in Unity (the async-op conformance probe): the
// scene's Awake/OnEnable and sceneLoaded (or its OnDisable/OnDestroy and sceneUnloaded), then the coroutines that yielded
// the operation, then AsyncOperation.completed, before the next operation runs.
enum class SceneOpKind { None, Load, Unload };

struct AsyncOpState {
    intptr_t id = 0;
    bool done = true;
    float progress = 1.0f;
    int32_t priority = 0;
    bool allow_scene_activation = true;
    void* managed_handle = nullptr;  // weak GC handle; freed only on the player thread
    // Strong GC handle held from async_op_set_managed until `completed` has been sent: with the fire-and-forget
    // `SceneManager.LoadSceneAsync(...).completed += OnLoaded;` nothing else keeps the operation alive.
    void* strong_handle = nullptr;
    SceneOpKind kind = SceneOpKind::None;
    bool reached_head = false;        // has been the head of the queue for a frame (a load is at 0.9)
    std::string scene_name_or_path;
    int32_t scene_build_index = -1;
    int32_t scene_load_mode = 0;
    int32_t scene_handle = 0;  // Unload: the scene
    bool must_complete_next_frame = false;
};

std::mutex g_async_ops_mutex;
intptr_t g_next_async_op_id = 1;
std::unordered_map<intptr_t, std::shared_ptr<AsyncOpState>> g_async_ops;
std::vector<void*> g_async_op_handles_to_free;
std::vector<std::shared_ptr<AsyncOpState>> g_pending_scene_ops;   // request order

void drain_async_op_handles() {
    std::vector<void*> to_free;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        to_free.swap(g_async_op_handles_to_free);
    }
    for (void* h : to_free)
        if (h) il2cpp::il2cpp_gchandle_free(h);
}

void invoke_dn2cpp_action1(Il2CppObject* del, Il2CppObject* arg);
void resume_coroutines_waiting_on(Il2CppObject* op_obj, const std::string& where);
FieldInfo* find_field_hier(Il2CppClass* klass, const char* name);
template <class T>
bool read_field_val(Il2CppObject* obj, const char* name, T* out);

void fire_async_op_completed(const std::shared_ptr<AsyncOpState>& op) {
    void* weak_h = nullptr;
    void* strong_h = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        weak_h = op->managed_handle;
        strong_h = op->strong_handle;
        op->strong_handle = nullptr;
    }
    // The strong handle keeps the wrapper alive until `completed` has run; dropped right after, so the weak handle
    // (and the finalizer's async_op_destroy) take over from then on.
    struct StrongRelease {
        void* h;
        ~StrongRelease() {
            if (h) il2cpp::il2cpp_gchandle_free(h);
        }
    } strong_release{strong_h};
    Il2CppObject* self = strong_h ? il2cpp::il2cpp_gchandle_get_target(strong_h)
                         : weak_h ? il2cpp::il2cpp_gchandle_get_target(weak_h)
                                  : nullptr;
    if (!self) return;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(self);
    std::string saved = icalls::current_phase();
    icalls::set_phase("AsyncOperation.InvokeCompletionEvent");
    if (il2cpp::il2cpp_array_data_ptr) {
        // dn2cpp: what AsyncOperation.InvokeCompletionEvent does: call m_completeCallback, then clear it.
        if (FieldInfo* f = find_field_hier(k, "m_completeCallback")) {
            auto* slot = reinterpret_cast<uint8_t*>(self) + il2cpp::il2cpp_field_get_offset(f);
            Il2CppObject* del = *reinterpret_cast<Il2CppObject**>(slot);
            if (del) {
                try {
                    invoke_dn2cpp_action1(del, self);
                } catch (...) {
                    RERROR("scene", "exception while invoking AsyncOperation.completed");
                }
                managed::store_ref(self, slot, nullptr);
            }
        }
    } else if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, "InvokeCompletionEvent", 0)) {
        managed::invoke(m, self, nullptr, "AsyncOperation.InvokeCompletionEvent");
    }
    icalls::set_phase(saved);
}

// A scene operation that has just finished: the coroutines that yielded it resume, then `completed` is sent.
void finish_scene_op(const std::shared_ptr<AsyncOpState>& op, const std::string& where) {
    void* h = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        h = op->strong_handle ? op->strong_handle : op->managed_handle;
    }
    if (Il2CppObject* self = h ? il2cpp::il2cpp_gchandle_get_target(h) : nullptr)
        resume_coroutines_waiting_on(self, where);
    fire_async_op_completed(op);
}

void tick_async_scene_ops(const std::string& where) {
    drain_async_op_handles();
    if (g_pending_scene_ops.empty()) return;
    // Only operations requested before this tick run now: ones queued by the Awake/sceneLoaded of a
    // load below wait for the next frame. A mustCompleteNextFrame operation forces itself and every
    // operation before it through, past allowSceneActivation.
    const size_t requested = g_pending_scene_ops.size();
    size_t forced = 0;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        for (size_t i = 0; i < requested; i++)
            if (g_pending_scene_ops[i]->must_complete_next_frame) forced = i + 1;
    }
    for (size_t processed = 0; processed < requested && !g_pending_scene_ops.empty(); processed++) {
        std::shared_ptr<AsyncOpState> op = g_pending_scene_ops.front();
        const bool force = processed < forced;
        SceneOpKind kind;
        std::string name_or_path;
        int32_t build_index, load_mode, handle;
        {
            std::lock_guard<std::mutex> lock(g_async_ops_mutex);
            if (op->kind == SceneOpKind::Load && !force) {
                if (!op->reached_head) {
                    op->reached_head = true;
                    op->progress = 0.9f;
                }
                if (!op->allow_scene_activation) break;  // held at 0.9: blocks every later operation
            }
            kind = op->kind;
            name_or_path = op->scene_name_or_path;
            build_index = op->scene_build_index;
            load_mode = op->scene_load_mode;
            handle = op->scene_handle;
        }
        g_pending_scene_ops.erase(g_pending_scene_ops.begin());
        if (kind == SceneOpKind::Load) load_scene_runtime(name_or_path, build_index, load_mode);
        else if (kind == SceneOpKind::Unload) unload_scene_runtime(handle);
        {
            std::lock_guard<std::mutex> lock(g_async_ops_mutex);
            op->progress = 1.0f;
            op->done = true;
        }
        finish_scene_op(op, where);
    }
}

// --- Scene tracking ----------------------------------------------------------------------

std::vector<SceneRecord> g_scenes;
int32_t g_active_scene_handle = 0;
// The active scene SceneManager.activeSceneChanged last reported (the boot scene counts as reported). Scene
// operations change g_active_scene_handle freely and notify_active_scene_changed() reports the net change once.
int32_t g_reported_active_scene = 0;
// Nesting of Single scene loads: activeSceneChanged waits until the outermost one has unloaded the old scenes and run
// the new scene's Awake/OnEnable, so the intermediate old -> 0 is never reported; it then reports old -> new once,
// before sceneLoaded (Unity's order: Awake/OnEnable, activeSceneChanged, sceneLoaded, Start). Additive loads don't
// defer: a SetActiveScene in their Awake or sceneLoaded reports at once.
int g_active_scene_defer = 0;
int32_t g_next_scene_handle = 0;
// Scenes being unloaded: a nested unload of one of them (from OnDisable/OnDestroy) does nothing.
std::unordered_set<int32_t> g_unloading_scenes;
// Instance ids of the objects a scene's file made besides GameObjects and components (meshes,
// materials, settings objects): the scene's unload reclaims them unless something outside still
// references them.
std::unordered_map<int32_t, std::vector<int32_t>> g_scene_standalone_ids;
// Nesting of load_scene_runtime/unload_scene_runtime: the graveyard is freed when the outermost one
// ends outside any managed callback.
int g_scene_op_depth = 0;

struct SceneOpScope {
    SceneOpScope() { g_scene_op_depth++; }
    ~SceneOpScope() {
        if (--g_scene_op_depth == 0 && managed::dispatch_depth() == 0) flush_graveyard_and_prune_ticks();
    }
};

void fire_active_scene_changed_event(int32_t prev_handle, int32_t next_handle);

bool scene_is_loaded(int32_t handle) {
    if (handle <= 0 || g_unloading_scenes.count(handle)) return false;
    for (const SceneRecord& s : g_scenes)
        if (s.handle == handle) return true;
    return false;
}

// Sends activeSceneChanged(last reported -> current) once the active scene settles on a loaded scene other than
// the last one reported. Never reports handle 0 or a scene being unloaded.
void notify_active_scene_changed() {
    if (g_active_scene_defer > 0) return;
    const int32_t next = g_active_scene_handle;
    if (next == g_reported_active_scene || !scene_is_loaded(next)) return;
    const int32_t prev = g_reported_active_scene;
    g_reported_active_scene = next;
    fire_active_scene_changed_event(prev, next);
}

struct DeferActiveSceneChanged {
    bool held;
    explicit DeferActiveSceneChanged(bool hold) : held(hold) {
        if (held) g_active_scene_defer++;
    }
    ~DeferActiveSceneChanged() { release(); }
    void release() {
        if (held) g_active_scene_defer--;
        held = false;
    }
};

void record_scene_standalone(int32_t handle, const std::vector<Object*>& objects) {
    if (objects.empty()) return;
    std::vector<int32_t>& ids = g_scene_standalone_ids[handle];
    ids.reserve(ids.size() + objects.size());
    for (Object* o : objects)
        if (o && !o->destroyed) ids.push_back(o->instance_id);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string scene_name_from_path(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.size() > 6 && base.compare(base.size() - 6, 6, ".unity") == 0) base.resize(base.size() - 6);
    return base;
}

int32_t resolve_build_index(const std::string& name_or_path, int32_t build_index) {
    if (!assets::is_open()) return build_index;
    const auto& scenes = assets::settings().scenes;
    if (build_index >= 0 && size_t(build_index) < scenes.size()) return build_index;
    if (name_or_path.empty()) return -1;
    std::string want = to_lower_ascii(name_or_path);
    for (char& c : want)
        if (c == '\\') c = '/';
    for (size_t i = 0; i < scenes.size(); i++) {
        std::string sp = to_lower_ascii(scenes[i]);
        std::string sn = to_lower_ascii(scene_name_from_path(scenes[i]));
        if (sp == want || sn == want) return int32_t(i);
        // Also match path without "Assets/" prefix or ".unity" suffix.
        std::string no_ext = sp.size() > 6 && sp.compare(sp.size() - 6, 6, ".unity") == 0 ? sp.substr(0, sp.size() - 6) : sp;
        if (no_ext == want) return int32_t(i);
        if (no_ext.size() > 7 && no_ext.compare(0, 7, "assets/") == 0 && no_ext.substr(7) == want) return int32_t(i);
    }
    return -1;
}

// dn2cpp delegates are called straight through their method pointer, so they count as managed
// dispatch here (managed::DispatchScope) as managed::invoke does.
// A dn2cpp delegate's method always takes the target first: an instance method's `this`, or, for a static method,
// the null target its generated adapter (dgadap_*) drops before calling the method.
void invoke_dn2cpp_scene_cb1(Il2CppObject* del, int32_t a) {
    if (!del) return;
    managed::DispatchScope dispatch;
    size_t hdr = managed::object_header_size();
    auto* base = reinterpret_cast<uint8_t*>(del);
    void* target = *reinterpret_cast<void**>(base + hdr);
    void* method = *reinterpret_cast<void**>(base + hdr + sizeof(void*));
    auto* prev = *reinterpret_cast<Il2CppObject**>(base + hdr + 2 * sizeof(void*));
    if (prev) invoke_dn2cpp_scene_cb1(prev, a);
    if (!method) return;
    reinterpret_cast<void (*)(void*, int32_t)>(method)(target, a);
}

void invoke_dn2cpp_scene_cb2(Il2CppObject* del, int32_t a, int32_t b) {
    if (!del) return;
    managed::DispatchScope dispatch;
    size_t hdr = managed::object_header_size();
    auto* base = reinterpret_cast<uint8_t*>(del);
    void* target = *reinterpret_cast<void**>(base + hdr);
    void* method = *reinterpret_cast<void**>(base + hdr + sizeof(void*));
    auto* prev = *reinterpret_cast<Il2CppObject**>(base + hdr + 2 * sizeof(void*));
    if (prev) invoke_dn2cpp_scene_cb2(prev, a, b);
    if (!method) return;
    reinterpret_cast<void (*)(void*, int32_t, int32_t)>(method)(target, a, b);
}

SceneLoadedObserver g_scene_loaded_observer = nullptr;

void fire_scene_loaded_event(int32_t scene_handle, int32_t load_mode) {
    if (g_scene_loaded_observer) g_scene_loaded_observer(scene_handle);
    Il2CppClass* sm = managed::find_class("UnityEngine.SceneManagement", "SceneManager");
    if (!sm) return;
    if (il2cpp::il2cpp_array_data_ptr != nullptr) {
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(sm, "sceneLoaded")) {
            Il2CppObject* del = nullptr;
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (del) {
                try {
                    invoke_dn2cpp_scene_cb2(del, scene_handle, load_mode);
                } catch (...) {
                    RERROR("scene", "exception while invoking SceneManager.sceneLoaded");
                }
            }
            return;
        }
    }
    if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(sm, "Internal_SceneLoaded", 2)) {
        void* args[2] = {&scene_handle, &load_mode};
        managed::invoke(m, nullptr, args, "SceneManager.Internal_SceneLoaded");
    }
}

void fire_scene_unloaded_event(int32_t scene_handle) {
    Il2CppClass* sm = managed::find_class("UnityEngine.SceneManagement", "SceneManager");
    if (!sm) return;
    if (il2cpp::il2cpp_array_data_ptr != nullptr) {
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(sm, "sceneUnloaded")) {
            Il2CppObject* del = nullptr;
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (del) {
                try {
                    invoke_dn2cpp_scene_cb1(del, scene_handle);
                } catch (...) {
                    RERROR("scene", "exception while invoking SceneManager.sceneUnloaded");
                }
            }
            return;
        }
    }
    if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(sm, "Internal_SceneUnloaded", 1)) {
        void* args[1] = {&scene_handle};
        managed::invoke(m, nullptr, args, "SceneManager.Internal_SceneUnloaded");
    }
}

ActiveSceneChangedObserver g_active_scene_changed_observer = nullptr;

void fire_active_scene_changed_event(int32_t prev_handle, int32_t next_handle) {
    if (prev_handle == next_handle) return;
    if (g_active_scene_changed_observer) g_active_scene_changed_observer(prev_handle, next_handle);
    Il2CppClass* sm = managed::find_class("UnityEngine.SceneManagement", "SceneManager");
    if (!sm) return;
    if (il2cpp::il2cpp_array_data_ptr != nullptr) {
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(sm, "activeSceneChanged")) {
            Il2CppObject* del = nullptr;
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (del) {
                try {
                    invoke_dn2cpp_scene_cb2(del, prev_handle, next_handle);
                } catch (...) {
                    RERROR("scene", "exception while invoking SceneManager.activeSceneChanged");
                }
            }
            return;
        }
    }
    if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(sm, "Internal_ActiveSceneChanged", 2)) {
        void* args[2] = {&prev_handle, &next_handle};
        managed::invoke(m, nullptr, args, "SceneManager.Internal_ActiveSceneChanged");
    }
}

// --- Coroutines & Invoke -----------------------------------------------------------------

enum class WaitKind { NextFrame, Time, FixedUpdate, EndOfFrame, AsyncOp, Coroutine, CustomYield };

struct CoroutineFrame {
    Il2CppObject* enumerator = nullptr;
    void* gc_handle = nullptr;
};

struct CoroutineState {
    intptr_t id = 0;
    int32_t owner_id = 0;
    std::string method_name;
    std::vector<CoroutineFrame> stack;
    Il2CppObject* yielded = nullptr;
    void* yielded_handle = nullptr;
    WaitKind wait_kind = WaitKind::NextFrame;
    double resume_at = 0.0;
    int64_t resume_frame = 0;
    intptr_t wait_coroutine_id = 0;
    bool done = false;
};

intptr_t g_next_coro_id = 1;
std::unordered_map<intptr_t, std::unique_ptr<CoroutineState>> g_coroutines_by_id;
std::vector<intptr_t> g_coroutine_order;
int g_coro_tick_depth = 0;
std::deque<std::vector<intptr_t>> g_coro_snapshots;  // one scratch list per tick depth, reused (a deque: a nested
                                                      // tick adding one keeps the outer ticks' lists in place)
int64_t g_coro_frame = -1;  // -1 during initial scene Awake/OnEnable, then 0, 1, 2, ... per frame

// Finalizers on IL2CPP's GC thread only enqueue released coroutine ids here; drained on the player thread.
std::mutex g_coro_release_mutex;
std::vector<intptr_t> g_released_coro_ids;

CoroutineState* find_coroutine(intptr_t id) {
    auto it = g_coroutines_by_id.find(id);
    return it == g_coroutines_by_id.end() ? nullptr : it->second.get();
}

void drain_released_coroutines() {
    std::vector<intptr_t> released;
    {
        std::lock_guard<std::mutex> lock(g_coro_release_mutex);
        if (g_released_coro_ids.empty()) return;
        released.swap(g_released_coro_ids);
    }
    // Completed coroutines are already freed on the player thread without relying on finalizers.
    (void)released;
}

// Coroutines finished since the last prune: none, and there is nothing to prune (only finish_coroutine marks one done,
// and only a prune takes one out), so a tick or a stop that finished none skips the pass over every coroutine.
size_t g_coro_finished_unpruned = 0;

void prune_finished_coroutines() {
    if (g_coro_tick_depth > 0 || g_coro_finished_unpruned == 0) return;
    g_coro_finished_unpruned = 0;
    g_coroutine_order.erase(std::remove_if(g_coroutine_order.begin(), g_coroutine_order.end(),
                                           [](intptr_t id) {
                                               auto it = g_coroutines_by_id.find(id);
                                               if (it == g_coroutines_by_id.end()) return true;
                                               if (!it->second->done) return false;
                                               g_coroutines_by_id.erase(it);
                                               return true;
                                           }),
                            g_coroutine_order.end());
}

void free_coroutine_handles(CoroutineState* c) {
    for (auto& f : c->stack) {
        if (f.gc_handle) il2cpp::il2cpp_gchandle_free(f.gc_handle);
    }
    c->stack.clear();
    if (c->yielded_handle) {
        il2cpp::il2cpp_gchandle_free(c->yielded_handle);
        c->yielded_handle = nullptr;
    }
    c->yielded = nullptr;
}

void set_coroutine_yielded(CoroutineState* c, Il2CppObject* obj) {
    if (c->yielded_handle) {
        il2cpp::il2cpp_gchandle_free(c->yielded_handle);
        c->yielded_handle = nullptr;
    }
    c->yielded = obj;
    if (obj) c->yielded_handle = il2cpp::il2cpp_gchandle_new(obj, false);
}

FieldInfo* find_field_hier(Il2CppClass* klass, const char* name);

const MethodInfo* find_method_hier(Il2CppClass* klass, const char* name, uint32_t argc) {
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, name, int(argc))) return m;
    }
    return nullptr;
}

// An enumerator class's MoveNext and Current, found by name once per class (a coroutine steps its enumerator every
// frame, and every FixedUpdate step while it waits for one: the name walks and labels were most of a step's cost).
// Each is found the first time it's needed, so a class's lookups happen at the same moments as without the cache.
struct EnumeratorMethods {
    bool move_next_found = false, current_found = false;
    const MethodInfo* move_next = nullptr;
    const MethodInfo* current = nullptr;
    std::string move_next_what, current_what;  // the labels an exception is reported under
};
std::unordered_map<Il2CppClass*, EnumeratorMethods> g_enumerator_methods;

bool call_enumerator_move_next(Il2CppObject* en) {
    if (!en) return false;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(en);
    EnumeratorMethods& e = g_enumerator_methods[k];
    if (!e.move_next_found) {
        e.move_next_found = true;
        e.move_next = find_method_hier(k, "MoveNext", 0);
        if (!e.move_next) e.move_next = find_method_hier(k, "System.Collections.IEnumerator.MoveNext", 0);
        if (e.move_next) e.move_next_what = managed::class_full_name(k) + ".MoveNext";
    }
    const MethodInfo* m = e.move_next;
    if (!m) return false;
    Il2CppObject* res = nullptr;
    if (!managed::invoke(m, en, nullptr, e.move_next_what.c_str(), &res)) return false;
    if (!res) return false;
    return *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(res) + managed::object_header_size()) != 0;
}

Il2CppObject* call_enumerator_current(Il2CppObject* en) {
    if (!en) return nullptr;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(en);
    EnumeratorMethods& e = g_enumerator_methods[k];
    if (!e.current_found) {
        e.current_found = true;
        e.current = find_method_hier(k, "System.Collections.IEnumerator.get_Current", 0);
        if (!e.current) e.current = find_method_hier(k, "get_Current", 0);
        if (!e.current) e.current = find_method_hier(k, "System.Collections.Generic.IEnumerator<System.Object>.get_Current", 0);
        if (e.current) e.current_what = managed::class_full_name(k) + ".get_Current";
    }
    const MethodInfo* m = e.current;
    if (!m) return nullptr;
    Il2CppObject* res = nullptr;
    managed::invoke(m, en, nullptr, e.current_what.c_str(), &res);
    return res;
}

}  // namespace

bool async_op_wrapper_is_done(Il2CppObject* op_obj) {
    if (!op_obj) return true;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(op_obj);
    // AsyncOperation.isDone is an icall over the native operation m_Ptr names (no AOT build can invoke an icall by
    // reflection): ask that operation directly. Managed get_isDone only for a wrapper without one.
    if (FieldInfo* f = find_field_hier(k, "m_Ptr")) {
        intptr_t ptr = 0;
        il2cpp::il2cpp_field_get_value(op_obj, f, &ptr);
        if (ptr) return async_op_is_done(ptr);
    }
    const MethodInfo* m = find_method_hier(k, "get_isDone", 0);
    if (!m) return true;
    Il2CppObject* res = nullptr;
    if (!managed::invoke(m, op_obj, nullptr, "AsyncOperation.get_isDone", &res) || !res) return true;
    return *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(res) + managed::object_header_size()) != 0;
}

namespace {

struct CoroutineClasses {
    bool ready = false;
    Il2CppClass* coroutine = nullptr;
    Il2CppClass* wait_for_seconds = nullptr;
    Il2CppClass* wait_for_fixed = nullptr;
    Il2CppClass* wait_for_eof = nullptr;
    Il2CppClass* async_operation = nullptr;
    Il2CppClass* custom_yield = nullptr;
    Il2CppClass* ienumerator = nullptr;
};
CoroutineClasses g_coro_cls;

void init_coro_classes() {
    if (g_coro_cls.ready) return;
    g_coro_cls.ready = true;
    g_coro_cls.coroutine = managed::find_class("UnityEngine", "Coroutine");
    g_coro_cls.wait_for_seconds = managed::find_class("UnityEngine", "WaitForSeconds");
    g_coro_cls.wait_for_fixed = managed::find_class("UnityEngine", "WaitForFixedUpdate");
    g_coro_cls.wait_for_eof = managed::find_class("UnityEngine", "WaitForEndOfFrame");
    g_coro_cls.async_operation = managed::find_class("UnityEngine", "AsyncOperation");
    g_coro_cls.custom_yield = managed::find_class("UnityEngine", "CustomYieldInstruction");
    g_coro_cls.ienumerator = managed::find_class("System.Collections", "IEnumerator");
}

// Whether objects of `k` are IEnumerators. dn2cpp's class for IEnumerator in a game's signatures isn't always the
// one find_class returns, so a class that implements none we know of still counts when it has MoveNext (an iterator
// method's compiler-made class implements it explicitly).
bool is_enumerator_class(Il2CppClass* k) {
    if (!k) return false;
    return (g_coro_cls.ienumerator && managed::is_subclass(k, g_coro_cls.ienumerator)) ||
           find_method_hier(k, "MoveNext", 0) != nullptr ||
           find_method_hier(k, "System.Collections.IEnumerator.MoveNext", 0) != nullptr;
}

void finish_coroutine(CoroutineState* c) {
    if (!c || c->done) return;
    c->done = true;
    g_coro_finished_unpruned++;
    free_coroutine_handles(c);
}

// What a yielded object's class asks a coroutine to wait for: the first of step_coroutine's tests it passes. A class's
// answer never changes, so it is worked out once per class (the subclass tests and the MoveNext name lookups each yield
// used to repeat).
enum class YieldKind : uint8_t { Seconds, Fixed, EndOfFrame, AsyncOp, Coroutine, Custom, Enumerator, Other };
std::unordered_map<Il2CppClass*, YieldKind> g_yield_kinds;

YieldKind yield_kind(Il2CppClass* ck) {
    auto it = g_yield_kinds.find(ck);
    if (it != g_yield_kinds.end()) return it->second;
    YieldKind k = YieldKind::Other;
    if (g_coro_cls.wait_for_seconds && managed::is_subclass(ck, g_coro_cls.wait_for_seconds)) k = YieldKind::Seconds;
    else if (g_coro_cls.wait_for_fixed && managed::is_subclass(ck, g_coro_cls.wait_for_fixed)) k = YieldKind::Fixed;
    else if (g_coro_cls.wait_for_eof && managed::is_subclass(ck, g_coro_cls.wait_for_eof)) k = YieldKind::EndOfFrame;
    else if (g_coro_cls.async_operation && managed::is_subclass(ck, g_coro_cls.async_operation)) k = YieldKind::AsyncOp;
    else if (g_coro_cls.coroutine && managed::is_subclass(ck, g_coro_cls.coroutine)) k = YieldKind::Coroutine;
    else if (g_coro_cls.custom_yield && managed::is_subclass(ck, g_coro_cls.custom_yield)) k = YieldKind::Custom;
    else if (is_enumerator_class(ck)) k = YieldKind::Enumerator;
    g_yield_kinds.emplace(ck, k);
    return k;
}

void step_coroutine(intptr_t coro_id) {
    init_coro_classes();
    for (int depth = 0; depth < 64; depth++) {
        CoroutineState* c = find_coroutine(coro_id);
        if (!c || c->done) return;
        MonoBehaviour* owner = live_mono_behaviour(c->owner_id);
        if (!owner || owner->destroying || !owner->game_object || owner->game_object->destroying ||
            !active_in_hierarchy(owner->game_object)) {
            finish_coroutine(c);
            return;
        }
        if (c->stack.empty()) {
            finish_coroutine(c);
            return;
        }
        Il2CppObject* top = c->stack.back().enumerator;
        bool moved = call_enumerator_move_next(top);
        c = find_coroutine(coro_id);
        if (!c || c->done) return;
        if (!moved) {
            if (c->stack.back().gc_handle) il2cpp::il2cpp_gchandle_free(c->stack.back().gc_handle);
            c->stack.pop_back();
            if (c->stack.empty()) {
                finish_coroutine(c);
                return;
            }
            continue;
        }
        Il2CppObject* cur = call_enumerator_current(top);
        c = find_coroutine(coro_id);
        if (!c || c->done) return;
        set_coroutine_yielded(c, nullptr);
        c->wait_coroutine_id = 0;
        if (!cur) {
            c->wait_kind = WaitKind::NextFrame;
            c->resume_frame = g_coro_frame + 1;
            return;
        }
        Il2CppClass* ck = il2cpp::il2cpp_object_get_class(cur);
        const YieldKind yk = yield_kind(ck);
        if (yk == YieldKind::Seconds) {
            float secs = 0.0f;
            if (FieldInfo* f = find_field_hier(ck, "m_Seconds"))
                std::memcpy(&secs, reinterpret_cast<const uint8_t*>(cur) + il2cpp::il2cpp_field_get_offset(f),
                            sizeof secs);
            c->wait_kind = WaitKind::Time;
            c->resume_at = state.time + double(secs);
            c->resume_frame = g_coro_frame + 1;
            return;
        }
        if (yk == YieldKind::Fixed) {
            c->wait_kind = WaitKind::FixedUpdate;
            return;
        }
        if (yk == YieldKind::EndOfFrame) {
            c->wait_kind = WaitKind::EndOfFrame;
            return;
        }
        if (yk == YieldKind::AsyncOp) {
            set_coroutine_yielded(c, cur);
            c->wait_kind = WaitKind::AsyncOp;
            c->resume_frame = g_coro_frame + 1;
            return;
        }
        if (yk == YieldKind::Coroutine) {
            intptr_t child_id = 0;
            if (FieldInfo* f = find_field_hier(ck, "m_Ptr"))
                std::memcpy(&child_id, reinterpret_cast<const uint8_t*>(cur) + il2cpp::il2cpp_field_get_offset(f),
                            sizeof child_id);
            CoroutineState* child = find_coroutine(child_id);
            if (!child || child->done) {
                c->wait_kind = WaitKind::NextFrame;
                c->resume_frame = g_coro_frame + 1;
                return;
            }
            c->wait_kind = WaitKind::Coroutine;
            c->wait_coroutine_id = child_id;
            c->resume_frame = g_coro_frame + 1;
            return;
        }
        if (yk == YieldKind::Custom) {
            set_coroutine_yielded(c, cur);
            c->wait_kind = WaitKind::CustomYield;
            c->resume_frame = g_coro_frame + 1;
            return;
        }
        if (yk == YieldKind::Enumerator) {
            c->stack.push_back({cur, il2cpp::il2cpp_gchandle_new(cur, false)});
            continue;
        }
        c->wait_kind = WaitKind::NextFrame;
        c->resume_frame = g_coro_frame + 1;
        return;
    }
}

void tick_coroutines(WaitKind phase, const std::string& where) {
    drain_released_coroutines();
    if (g_coroutine_order.empty()) return;
    struct TickGuard {
        TickGuard() { g_coro_tick_depth++; }
        ~TickGuard() {
            g_coro_tick_depth--;
            prune_finished_coroutines();
        }
    } guard;
    while (g_coro_snapshots.size() < size_t(g_coro_tick_depth)) g_coro_snapshots.emplace_back();
    std::vector<intptr_t>& snap = g_coro_snapshots[size_t(g_coro_tick_depth - 1)];
    snap.assign(g_coroutine_order.begin(), g_coroutine_order.end());
    std::string phase_name;  // where + " Coroutine", made for the first coroutine resumed
    for (intptr_t id : snap) {
        CoroutineState* c = find_coroutine(id);
        if (!c || c->done) continue;
        MonoBehaviour* owner = live_mono_behaviour(c->owner_id);
        if (!owner || owner->destroying || !owner->game_object || owner->game_object->destroying ||
            !active_in_hierarchy(owner->game_object)) {
            finish_coroutine(c);
            continue;
        }
        bool ready = false;
        if (phase == WaitKind::FixedUpdate) {
            ready = (c->wait_kind == WaitKind::FixedUpdate);
        } else if (phase == WaitKind::EndOfFrame) {
            ready = (c->wait_kind == WaitKind::EndOfFrame);
        } else {
            if (g_coro_frame < c->resume_frame) continue;
            switch (c->wait_kind) {
                case WaitKind::NextFrame:
                    ready = true;
                    break;
                case WaitKind::Time:
                    ready = state.time >= c->resume_at - 1e-9;
                    break;
                case WaitKind::AsyncOp:
                    ready = async_op_wrapper_is_done(c->yielded);
                    break;
                case WaitKind::Coroutine: {
                    CoroutineState* child = find_coroutine(c->wait_coroutine_id);
                    ready = !child || child->done;
                    break;
                }
                case WaitKind::CustomYield:
                    ready = !c->yielded || !call_enumerator_move_next(c->yielded);
                    break;
                case WaitKind::FixedUpdate:
                case WaitKind::EndOfFrame:
                    ready = false;
                    break;
            }
        }
        c = find_coroutine(id);
        if (ready && c && !c->done) {
            if (phase_name.empty()) phase_name = where + " Coroutine";
            icalls::set_phase(phase_name);
            step_coroutine(id);
        }
    }
}

// The coroutines waiting on an operation that has just finished resume at once, in the order they were started, before
// its `completed` (Unity resumes them in the frame-start pass that finished it, not in the next coroutine pass).
void resume_coroutines_waiting_on(Il2CppObject* op_obj, const std::string& where) {
    if (!op_obj || g_coroutine_order.empty()) return;
    std::vector<intptr_t> waiting;
    for (intptr_t id : g_coroutine_order) {
        const CoroutineState* c = find_coroutine(id);
        if (c && !c->done && c->wait_kind == WaitKind::AsyncOp && c->yielded == op_obj) waiting.push_back(id);
    }
    if (waiting.empty()) return;
    icalls::PhaseScope guard;
    for (intptr_t id : waiting) {
        CoroutineState* c = find_coroutine(id);
        if (!c || c->done || c->wait_kind != WaitKind::AsyncOp || c->yielded != op_obj) continue;
        MonoBehaviour* owner = live_mono_behaviour(c->owner_id);
        if (!owner || owner->destroying || !owner->game_object || owner->game_object->destroying ||
            !active_in_hierarchy(owner->game_object)) {
            finish_coroutine(c);
            continue;
        }
        icalls::set_phase(where + " Coroutine");
        step_coroutine(id);
    }
    prune_finished_coroutines();
}

struct PendingInvoke {
    int32_t owner_id = 0;
    std::string method_name;
    double next_time = 0.0;
    double repeat_rate = 0.0;
    bool cancelled = false;
};
std::vector<PendingInvoke> g_invokes;
std::vector<std::vector<PendingInvoke>*> g_active_invoke_batches;

void tick_invokes(const std::string& where) {
    if (g_invokes.empty()) return;
    std::vector<PendingInvoke> ready;
    std::vector<PendingInvoke> keep;
    for (PendingInvoke& pi : g_invokes) {
        MonoBehaviour* owner = live_mono_behaviour(pi.owner_id);
        if (!owner || owner->destroying) continue;
        if (pi.next_time <= state.time + 1e-9) {
            ready.push_back(pi);
            if (pi.repeat_rate > 0.0) {
                pi.next_time += pi.repeat_rate;
                keep.push_back(pi);
            }
        } else {
            keep.push_back(pi);
        }
    }
    g_invokes.swap(keep);
    struct BatchGuard {
        BatchGuard(std::vector<PendingInvoke>* b) { g_active_invoke_batches.push_back(b); }
        ~BatchGuard() { g_active_invoke_batches.pop_back(); }
    } batch_guard(&ready);
    for (PendingInvoke& pi : ready) {
        if (pi.cancelled) continue;
        MonoBehaviour* owner = live_mono_behaviour(pi.owner_id);
        if (!owner || owner->destroying) continue;
        pi.cancelled = true;
        Il2CppClass* k = owner->managed_class.load(std::memory_order_acquire);
        const MethodInfo* m = k ? find_method_hier(k, pi.method_name.c_str(), 0) : nullptr;
        if (m) {
            icalls::set_phase(where + " Invoke");
            send(owner, m, pi.method_name.c_str());
        }
    }
}

void collect_hierarchy(GameObject* root, std::vector<GameObject*>& out);

// Time.time as a script sees it now: the step's fixedTime during a FixedUpdate step.
double script_time() { return state.in_fixed_update ? state.fixed_time : state.time; }

// The scripts a Destroy disables: every enabled one on the object (a GameObject: its whole tree, parents first; a
// timed Destroy as it goes: children first), with OnDisable, leaving `enabled` false.
void disable_scripts_for_destroy(Object* obj, bool children_first) {
    std::vector<int32_t> ids;
    if (obj->class_id == ClassID::GameObject) {
        std::vector<GameObject*> tree;
        collect_hierarchy(static_cast<GameObject*>(obj), tree);
        if (children_first) std::reverse(tree.begin(), tree.end());
        for (GameObject* g : tree)
            if (g && !g->destroying)
                for (Component* c : g->components)
                    if (c && !c->destroying && c->class_id == ClassID::MonoBehaviour) ids.push_back(c->instance_id);
    } else if (obj->class_id == ClassID::MonoBehaviour) {
        ids.push_back(obj->instance_id);
    }
    for (int32_t id : ids) {
        MonoBehaviour* mb = live_mono_behaviour(id);
        if (mb && !mb->destroying && mb->enabled && mb->enabled_active) set_behaviour_enabled(mb, false);
    }
}

// Destroys what is due of the queue, queued before `before_seq` (the start of the pass of delayed calls this point
// ends; by default everything).
void flush_pending_destroys(uint64_t before_seq = UINT64_MAX) {
    if (g_pending_destroys.empty()) return;
    const double now = script_time();
    std::vector<PendingDestroy> ready;
    std::vector<PendingDestroy> keep;
    for (const PendingDestroy& pd : g_pending_destroys) {
        Object* o = find_object(pd.instance_id);
        if (!o || o->destroying) continue;
        if (pd.seq < before_seq && pd.when <= now + 1e-9) ready.push_back(pd);
        else keep.push_back(pd);
    }
    g_pending_destroys.swap(keep);
    for (const PendingDestroy& pd : ready) {
        if (pd.timed)
            if (Object* o = find_object(pd.instance_id); o && !o->destroying) disable_scripts_for_destroy(o, true);
        if (Object* o = find_object(pd.instance_id); o && !o->destroying) destroy_immediate(o);
    }
}

void collect_hierarchy(GameObject* root, std::vector<GameObject*>& out) {
    if (!root) return;
    out.push_back(root);
    if (Transform* t = root->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object) collect_hierarchy(ch->game_object, out);
    }
}

FieldInfo* find_field_hier(Il2CppClass* klass, const char* name) {
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k))
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(k, name)) return f;
    return nullptr;
}

template <class T>
bool read_field_val(Il2CppObject* obj, const char* name, T* out) {
    if (!obj) return false;
    FieldInfo* f = find_field_hier(il2cpp::il2cpp_object_get_class(obj), name);
    if (!f) return false;
    std::memcpy(out, reinterpret_cast<const uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(f), sizeof(T));
    return true;
}

std::vector<Il2CppObject*> read_list_refs(Il2CppObject* list_obj) {
    std::vector<Il2CppObject*> out;
    if (!list_obj) return out;
    Il2CppClass* lk = il2cpp::il2cpp_object_get_class(list_obj);
    FieldInfo* items_f = find_field_hier(lk, "_items");
    FieldInfo* size_f = find_field_hier(lk, "_size");
    if (!items_f || !size_f) return out;
    auto* lb = reinterpret_cast<const uint8_t*>(list_obj);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray* const*>(lb + il2cpp::il2cpp_field_get_offset(items_f));
    int32_t sz = 0;
    std::memcpy(&sz, lb + il2cpp::il2cpp_field_get_offset(size_f), sizeof sz);
    if (!arr || sz <= 0) return out;
    uintptr_t len = il2cpp::il2cpp_array_length(arr);
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (int32_t i = 0; i < sz && uintptr_t(i) < len; i++)
        if (slots[i]) out.push_back(slots[i]);
    return out;
}

void invoke_dn2cpp_action1(Il2CppObject* del, Il2CppObject* arg) {
    if (!del) return;
    managed::DispatchScope dispatch;
    size_t hdr = managed::object_header_size();
    auto* base = reinterpret_cast<uint8_t*>(del);
    void* target = *reinterpret_cast<void**>(base + hdr);
    void* method = *reinterpret_cast<void**>(base + hdr + sizeof(void*));
    auto* prev = *reinterpret_cast<Il2CppObject**>(base + hdr + 2 * sizeof(void*));
    if (prev) invoke_dn2cpp_action1(prev, arg);
    if (!method) return;
    // The target goes first even when null (a static handler's adapter), as invoke_dn2cpp_scene_cb1 says.
    reinterpret_cast<void (*)(void*, void*)>(method)(target, arg);
}

void send_director_event(PlayableDirector* pd, const char* method_name, const char* field_name) {
    if (!pd) return;
    Il2CppObject* w = managed::wrapper_of(pd);
    if (!w) return;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(w);
    std::string what = std::string("PlayableDirector.") + method_name;
    std::string saved = icalls::current_phase();
    icalls::set_phase(what);
    if (il2cpp::il2cpp_array_data_ptr) {
        // dn2cpp backend: SendOnPlayableDirector* may not be rooted in older builds; invoke the delegate field directly.
        Il2CppObject* del = nullptr;
        if (read_field_val(w, field_name, &del) && del) {
            try {
                invoke_dn2cpp_action1(del, w);
            } catch (...) {
                RERROR("director", "exception while invoking PlayableDirector.%s", field_name);
            }
        }
    } else if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, method_name, 0)) {
        managed::invoke(m, w, nullptr, what.c_str());
    }
    icalls::set_phase(saved);
}

bool track_is(Il2CppObject* track_obj, const char* name) {
    const char* tname = track_obj ? il2cpp::il2cpp_class_get_name(il2cpp::il2cpp_object_get_class(track_obj)) : nullptr;
    return tname && std::strcmp(tname, name) == 0;
}

// What a track is bound to in the director's scene bindings (null when unbound or destroyed).
Object* track_binding(const PlayableDirector* pd, Il2CppObject* track_obj) {
    Object* track_native = object_from_ptr(managed::cached_ptr(track_obj));
    if (!track_native) return nullptr;
    for (const auto& b : pd->scene_bindings) {
        if (b.key_id != track_native->instance_id) continue;
        // Bindings hold instance ids: a destroyed (or replaced) value no longer resolves.
        Object* value = b.value_id ? find_object(b.value_id) : nullptr;
        return value && !value->destroying ? value : nullptr;
    }
    return nullptr;
}

int32_t native_id(Il2CppObject* obj) {
    Object* o = obj ? object_from_ptr(managed::cached_ptr(obj)) : nullptr;
    return o ? o->instance_id : 0;
}

// An AnimationTrack's clips (AnimationPlayableAssets) or, with none, its recorded infinite clip: one layer.
// Where an AnimationTrack's root transform offsets come from (anim::TrackOffsetSource): its top-level track's offset
// mode and transform, read from Timeline 1.8's serialized fields (rotations as m_EulerAngles).
anim::TrackOffsetSource read_offset_source(Il2CppObject* top_track, const Animator* animator) {
    anim::TrackOffsetSource src;
    read_field_val(top_track, "m_TrackOffset", &src.track_offset);
    read_field_val(top_track, "m_Position", &src.position);
    read_field_val(top_track, "m_EulerAngles", &src.euler);
    src.has_controller = animator && animator->controller;
    return src;
}

// One AnimationTrack's clips (the track itself or one of its override tracks), with the root offsets from `offsets`
// (the top-level track's source) over each clip's own.
std::vector<PlayableDirector::AnimationClipState> parse_animation_layer(Il2CppObject* track_obj, double& max_end,
                                                                        const anim::TrackOffsetSource& offsets) {
    std::vector<PlayableDirector::AnimationClipState> out;
    auto compose = [&](PlayableDirector::AnimationClipState& c, const Vector3& clip_pos, const Vector3& clip_euler) {
        c.root_offset = anim::timeline_root_offset(offsets, clip_pos, clip_euler, c.offset_pos, c.offset_rot);
    };
    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    for (Il2CppObject* clip_obj : read_list_refs(clips_list)) {
        PlayableDirector::AnimationClipState c;
        double dur = 0.0, ease_in = 0.0, ease_out = 0.0, blend_in = 0.0, blend_out = 0.0;
        read_field_val(clip_obj, "m_Start", &c.start);
        read_field_val(clip_obj, "m_Duration", &dur);
        read_field_val(clip_obj, "m_ClipIn", &c.clip_in);
        read_field_val(clip_obj, "m_TimeScale", &c.time_scale);
        read_field_val(clip_obj, "m_PreExtrapolationMode", &c.pre_mode);
        read_field_val(clip_obj, "m_PostExtrapolationMode", &c.post_mode);
        read_field_val(clip_obj, "m_PreExtrapolationTime", &c.pre_time);
        read_field_val(clip_obj, "m_PostExtrapolationTime", &c.post_time);
        read_field_val(clip_obj, "m_EaseInDuration", &ease_in);
        read_field_val(clip_obj, "m_EaseOutDuration", &ease_out);
        read_field_val(clip_obj, "m_BlendInDuration", &blend_in);
        read_field_val(clip_obj, "m_BlendOutDuration", &blend_out);
        // TimelineClip.mixInDuration: the blend with the clip before when there is one, else the ease.
        c.mix_in = blend_in > 0.0 ? blend_in : ease_in;
        c.mix_out = blend_out > 0.0 ? blend_out : ease_out;
        // TimelineClip.mixInCurve / mixOutCurve: the authored curve when it has two keys or more.
        auto authored = [&](const char* field) -> std::shared_ptr<NativeAnimationCurve> {
            Il2CppObject* curve = nullptr;
            intptr_t ptr = 0;
            if (!read_field_val(clip_obj, field, &curve) || !curve || !read_field_val(curve, "m_Ptr", &ptr) || !ptr)
                return nullptr;
            std::shared_ptr<NativeAnimationCurve> native = acquire_animation_curve(ptr);
            if (!native) return nullptr;
            std::lock_guard<NativeAnimationCurve::Mutex> lock(native->mutex);
            return native->keys.size() >= 2 ? native : nullptr;
        };
        c.mix_in_curve = authored("m_MixInCurve");
        c.mix_out_curve = authored("m_MixOutCurve");
        c.end = c.start + dur;
        if (c.end > max_end) max_end = c.end;
        Il2CppObject* asset = nullptr;
        read_field_val(clip_obj, "m_Asset", &asset);
        if (!asset || !track_is(asset, "AnimationPlayableAsset")) continue;
        Il2CppObject* anim_clip = nullptr;
        read_field_val(asset, "m_Clip", &anim_clip);
        read_field_val(asset, "m_Loop", &c.loop);
        {
            Vector3 pos{0, 0, 0}, euler{0, 0, 0};
            uint8_t remove_start = 1;
            read_field_val(asset, "m_Position", &pos);
            read_field_val(asset, "m_EulerAngles", &euler);
            read_field_val(asset, "m_RemoveStartOffset", &remove_start);
            compose(c, pos, euler);
            c.remove_start = remove_start != 0;
        }
        c.clip_id = native_id(anim_clip);
        if (c.clip_id && dur > 0.0) out.push_back(c);
    }
    if (out.empty()) {
        Il2CppObject* infinite = nullptr;
        read_field_val(track_obj, "m_InfiniteClip", &infinite);
        auto* clip = dynamic_cast<AnimationClip*>(object_from_ptr(managed::cached_ptr(infinite)));
        if (clip && clip->length > 0.0f) {
            // Unity's InfiniteRuntimeClip: the recorded clip plays at timeline time (less the offset) over the
            // whole timeline, held at its ends by the clip's own sampling.
            PlayableDirector::AnimationClipState c;
            read_field_val(track_obj, "m_InfiniteClipTimeOffset", &c.start);
            c.end = c.start + double(clip->length);
            c.infinite = true;
            c.pre_time = c.post_time = std::numeric_limits<double>::infinity();
            c.clip_id = clip->instance_id;
            c.loop = 2;
            {  // this track's recorded clip offsets, without removing its start (AnimationTrack's infinite playable)
                Vector3 pos{0, 0, 0}, euler{0, 0, 0};
                read_field_val(track_obj, "m_InfiniteClipOffsetPosition", &pos);
                read_field_val(track_obj, "m_InfiniteClipOffsetEulerAngles", &euler);
                compose(c, pos, euler);
            }
            if (c.end > max_end) max_end = c.end;
            out.push_back(c);
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const PlayableDirector::AnimationClipState& a,
                                                const PlayableDirector::AnimationClipState& b) {
        return a.reach() < b.reach();
    });
    return out;
}

// An AnimationTrack bound to an Animator (or a GameObject with one): its layer, then its override tracks'.
void parse_animation_track(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end) {
    PlayableDirector::AnimationTrackState st;
    Object* bound = track_binding(pd, track_obj);
    Animator* animator = dynamic_cast<Animator*>(bound);
    if (auto* go = dynamic_cast<GameObject*>(bound))
        for (Component* c : go->components)
            if (c && c->class_id == ClassID::Animator && !c->destroying) {
                animator = static_cast<Animator*>(c);
                break;
            }
    const anim::TrackOffsetSource offsets = read_offset_source(track_obj, animator);
    st.layers.push_back(parse_animation_layer(track_obj, max_end, offsets));
    std::vector<Il2CppObject*> pending;
    Il2CppObject* children_list = nullptr;
    read_field_val(track_obj, "m_Children", &children_list);
    pending = read_list_refs(children_list);
    for (size_t i = 0; i < pending.size(); i++) {
        Il2CppObject* child = pending[i];
        uint8_t muted = 0;
        read_field_val(child, "m_Muted", &muted);
        if (muted || !track_is(child, "AnimationTrack")) continue;
        st.layers.push_back(parse_animation_layer(child, max_end, offsets));  // the parent's mode and transform
    }
    if (animator && !animator->destroying) {
        st.animator_id = animator->instance_id;
        pd->animation_tracks.push_back(std::move(st));
    }
}

// The pose of each Animator the director's AnimationTracks drive at time t: every track bound to it, in track
// order, each over the ones before it where it animates something (a track in a gap gives nothing). `sync`
// (PlayableDirector.Evaluate): applied now, so the script that called it sees the result.
void evaluate_animation_tracks(PlayableDirector* pd, double t, bool sync) {
    const int32_t pd_id = pd->instance_id;
    const bool at_end = pd->duration > 0.0 && t >= pd->duration;
    std::vector<std::pair<int32_t, std::vector<std::vector<anim::TimelineSample>>>> poses;
    for (const auto& tr : pd->animation_tracks) {
        auto it = std::find_if(poses.begin(), poses.end(), [&](const auto& p) { return p.first == tr.animator_id; });
        if (it == poses.end()) it = poses.insert(poses.end(), {tr.animator_id, {}});
        for (const auto& layer : tr.layers) {
            std::vector<anim::TimelineSample> samples;
            for (const auto& c : layer) {
                if (c.reach() > t) break;  // sorted by reach(): no later clip contributes yet
                double local = 0.0;
                float w = 1.0f;
                if (!anim::timeline_clip_at(c, t, at_end, local, w) || w <= 0.0f) continue;
                auto* clip = dynamic_cast<AnimationClip*>(find_object(c.clip_id));
                if (!clip || clip->length <= 0.0f) continue;
                const double len = clip->length;
                // AnimationPlayableAsset.loop: the clip's own Loop Time unless the asset says otherwise.
                const bool loops = c.loop == 1 || (c.loop == 0 && clip->loop_time);
                if (loops) {
                    local = std::fmod(local, len);
                    if (local < 0) local += len;
                } else {
                    local = std::clamp(local, 0.0, len);
                }
                anim::TimelineSample smp{c.clip_id, float(local), w};
                smp.root_offset = c.root_offset;
                smp.remove_start = c.remove_start;
                smp.offset_pos = c.offset_pos;
                smp.offset_rot = c.offset_rot;
                samples.push_back(smp);
            }
            it->second.push_back(std::move(samples));
        }
    }
    for (auto& [animator_id, layers] : poses) {
        auto* a = dynamic_cast<Animator*>(find_object(animator_id));
        if (!a || a->destroying) continue;
        anim::set_timeline_pose(a, pd_id, std::move(layers));
        if (sync) anim::apply_timeline_now(a);
        // Applying (and replacing another director's pose) writes to the scene, which may run scripts.
        if (!live_director(pd_id)) return;
    }
}

// The director let go of what its AnimationTracks drove (stopped, re-parsed or rebound): those Animators keep their
// last pose, and one with a controller hands back to it (anim::release_timeline).
void release_animation_tracks(PlayableDirector* pd) {
    const int32_t pd_id = pd->instance_id;
    std::vector<int32_t> animators;
    for (const auto& tr : pd->animation_tracks) animators.push_back(tr.animator_id);
    for (int32_t aid : animators) {
        anim::release_timeline(dynamic_cast<Animator*>(find_object(aid)), pd_id);
        if (!live_director(pd_id)) return;
    }
}

void parse_track_recursive(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end) {
    if (!track_obj) return;
    uint8_t muted = 0;
    read_field_val(track_obj, "m_Muted", &muted);
    Il2CppClass* tk = il2cpp::il2cpp_object_get_class(track_obj);
    const char* tname = il2cpp::il2cpp_class_get_name(tk);
    if (tname && std::strcmp(tname, "AnimationTrack") == 0) {
        if (!muted) parse_animation_track(pd, track_obj, max_end);
        return;
    }
    bool is_activation = tname && std::strcmp(tname, "ActivationTrack") == 0;
    // Any ActivationTrack, bound or not, changes when wrap mode None stops (director_advance).
    if (is_activation && !muted) pd->has_activation_track = true;

    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    std::vector<Il2CppObject*> clips = read_list_refs(clips_list);

    PlayableDirector::ActivationTrackState act_state;
    if (is_activation && !muted) {
        Object* track_native = object_from_ptr(managed::cached_ptr(track_obj));
        if (track_native) {
            for (const auto& b : pd->scene_bindings) {
                if (b.key_id != track_native->instance_id) continue;
                // Bindings hold instance ids: a destroyed (or replaced) value no longer resolves.
                Object* value = b.value_id ? find_object(b.value_id) : nullptr;
                GameObject* target = nullptr;
                if (value && value->class_id == ClassID::GameObject) target = static_cast<GameObject*>(value);
                else if (auto* c = dynamic_cast<Component*>(value)) target = c->game_object;
                if (target && !target->destroyed) act_state.target_id = target->instance_id;
                break;
            }
        }
        int32_t post = 2;
        read_field_val(track_obj, "m_PostPlaybackState", &post);
        act_state.post_playback_state = post;
    }

    for (Il2CppObject* clip_obj : clips) {
        double start = 0.0, dur = 0.0;
        read_field_val(clip_obj, "m_Start", &start);
        read_field_val(clip_obj, "m_Duration", &dur);
        double end = start + dur;
        if (!muted && end > max_end) max_end = end;
        if (is_activation && !muted && act_state.target_id) act_state.clips.push_back({start, end});
    }

    if (is_activation && !muted && act_state.target_id) pd->activation_tracks.push_back(std::move(act_state));

    Il2CppObject* children_list = nullptr;
    read_field_val(track_obj, "m_Children", &children_list);
    for (Il2CppObject* child : read_list_refs(children_list)) parse_track_recursive(pd, child, max_end);
}

void ensure_director_parsed(PlayableDirector* pd) {
    if (!pd || pd->tracks_parsed) return;
    pd->tracks_parsed = true;
    // A new asset or new bindings: the old tracks let go of their Animators first.
    const int32_t pd_id = pd->instance_id;
    release_animation_tracks(pd);
    if (live_director(pd_id) != pd) return;
    pd->activation_tracks.clear();
    pd->has_activation_track = false;
    pd->animation_tracks.clear();
    pd->duration = 0.0;
    Object* playable_asset = pd->playable_asset();
    if (!playable_asset) return;
    Il2CppObject* asset = managed::wrapper_of(playable_asset);
    if (!asset) return;

    double max_end = 0.0;
    Il2CppObject* tracks_list = nullptr;
    read_field_val(asset, "m_Tracks", &tracks_list);
    for (Il2CppObject* tr : read_list_refs(tracks_list)) parse_track_recursive(pd, tr, max_end);

    int32_t dur_mode = 0;
    double fixed_dur = 0.0;
    read_field_val(asset, "m_DurationMode", &dur_mode);
    read_field_val(asset, "m_FixedDuration", &fixed_dur);
    pd->duration = timeline_asset_duration(dur_mode, fixed_dur, max_end);
    RLOG("director", "PlayableDirector on '%s': asset '%s', duration %.3fs, %zu activation tracks, %zu animation tracks",
         pd->game_object ? pd->game_object->name.c_str() : "?", playable_asset->name.c_str(), pd->duration,
         pd->activation_tracks.size(), pd->animation_tracks.size());
}

void evaluate_director_interval(PlayableDirector* pd, double prev_time, double cur_time, bool sync = false) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    for (size_t i = 0; i < pd->activation_tracks.size(); i++) {
        auto& tr = pd->activation_tracks[i];
        GameObject* target = live_game_object(tr.target_id);
        if (!target || target->destroying) continue;
        if (!tr.captured_initial) {
            tr.initial_active = target->active_self();
            tr.captured_initial = true;
        }
        // A clip is on for start <= t < end. A timeline whose duration is based on its clips ends one tick before
        // its last clip does (timeline_asset_duration), so at its end, where Hold stays and where None evaluates
        // once more before it stops, that clip is still on; with LeaveAsIs its object stays active after the stop.
        bool active = false;
        for (const auto& clip : tr.clips) {
            if (cur_time >= clip.start && cur_time < clip.end) {
                active = true;
                break;
            }
            // Also catch short trigger clips fully traversed during (prev_time, cur_time].
            if (prev_time >= 0.0 && clip.start > prev_time && clip.start <= cur_time) {
                active = true;
                break;
            }
        }
        set_active(target, active);
        pd = live_director(pd_id);
        if (!pd || pd->destroying) return;
    }
    evaluate_animation_tracks(pd, cur_time, sync);
}

// Normal and UnscaledTime Animators (animation/animation.h); AnimatePhysics ones step in FixedUpdate.
void update_animators() { anim::update(state.delta_time, state.unscaled_delta_time, state.time_scale); }

namespace {
int64_t g_director_pass = 0;  // update_directors passes so far (the current one, while it runs)
}  // namespace

void update_directors(const std::string& where) {
    ++g_director_pass;
    std::vector<PlayableDirector*> dirs = objects_of_class<PlayableDirector>(ClassID::PlayableDirector);
    dirs.erase(std::remove_if(dirs.begin(), dirs.end(),
                              [](const PlayableDirector* pd) {
                                  return pd->persistent_asset || pd->destroying || !pd->game_object ||
                                         pd->game_object->persistent_asset || pd->game_object->destroying;
                              }),
               dirs.end());
    std::sort(dirs.begin(), dirs.end(),
              [](const PlayableDirector* a, const PlayableDirector* b) { return a->creation < b->creation; });
    std::vector<int32_t> dir_ids;
    dir_ids.reserve(dirs.size());
    for (PlayableDirector* pd : dirs) dir_ids.push_back(pd->instance_id);
    for (int32_t id : dir_ids) {
        PlayableDirector* pd = live_director(id);
        if (!pd || pd->destroying) continue;
        if (!pd->enabled || !pd->game_object || pd->game_object->destroying || !active_in_hierarchy(pd->game_object))
            continue;
        if (!pd->started_initial) {
            pd->started_initial = true;
            if (pd->initial_state == 1) {
                director_play(pd);
                // As if played when it was activated, just before this pass: it holds on this pass only.
                if (PlayableDirector* p = live_director(id)) p->hold_pass = g_director_pass;
            }
        }
        pd = live_director(id);
        // DirectorUpdateMode.Manual: only the game's Evaluate() moves it; the pass leaves its pose alone.
        if (!pd || pd->destroying || pd->play_state != 1 || pd->update_mode == 3) continue;
        if (pd->eval_pending && pd->hold_pass <= g_director_pass) {
            // Its first pass since Play(): the graph's first evaluation, at its start time (director_play).
            pd->eval_pending = false;
            icalls::set_phase(where + " PlayableDirector");
            evaluate_director_interval(pd, -1.0, pd->time);
            pd = live_director(id);
            if (!pd || pd->destroying || pd->play_state != 1) continue;
        }
        // The first pass after Play() holds its start time, as Unity's (a 16.5 s Timeline played on frame N at 50 fps
        // stops on frame N + 826, not N + 825; director_play).
        if (pd->hold_pass >= g_director_pass) continue;
        double dt = 0.0;
        if (pd->update_mode == 0 || pd->update_mode == 1) dt = double(state.delta_time);
        else if (pd->update_mode == 2) dt = double(state.unscaled_delta_time);
        icalls::set_phase(where + " PlayableDirector");
        director_advance(pd, dt);
    }
}

// Sends a pending script its Start (from a Start pass, or from the first FixedUpdate, Update or LateUpdate pass that
// reaches it before one: send_all_impl). The caller checked it is alive, enabled and start_pending.
void start_script(MonoBehaviour* mb, const char* where) {
    mb->start_pending = false;
    mb->did_start = true;
    note_tick_started(mb);
    const Messages& m = messages_of(mb->managed_class);
    if (!m.start) return;
    char phase_buf[256];
    const int n = std::snprintf(phase_buf, sizeof phase_buf, "%s %s", where, report::message_slot_name(m.start_slot));
    const size_t len = n > 0 ? std::min<size_t>(size_t(n), sizeof(phase_buf) - 1) : 0;
    icalls::PhaseScope start_phase(phase_buf, len);
    // `IEnumerator Start` runs as a coroutine.
    send_slot(mb, m.start, m.start_slot, nullptr, "Start", m.start_prof);
}

void run_pending_starts(const std::string& where) {
    if (g_pending_starts.empty()) return;
    // Unity's delayed calls run in the order they were queued: a script's Start runs where it was first enabled,
    // whatever its execution order (tests/conformance exec-order-enable: scripts enabled one by one start in the order
    // enabled; exec-order-add: scripts added by AddComponent in the order added). A load or an activation enables its
    // scripts in execution order, so theirs start in it. A script's Start can queue more (Instantiate, SetActive,
    // AddComponent): they start in this pass too, after the ones already queued, as Unity's delayed calls run what is
    // added during the pass.
    struct PendingStart {
        MonoBehaviour* mb;
        int32_t id;
    };
    static std::vector<PendingStart> s_batch;  // scratch, reused between passes
    static bool s_running = false;
    if (s_running) return;  // a Start doesn't run the delayed-call pass itself
    s_running = true;
    size_t next = 0;
    while (next < g_pending_starts.size()) {
        s_batch.clear();
        for (size_t i = next; i < g_pending_starts.size(); ++i) {
            const int32_t id = g_pending_starts[i];
            MonoBehaviour* mb = live_mono_behaviour(id);
            if (!mb || !listed_alive(mb) || !mb->start_pending) continue;
            s_batch.push_back({mb, id});
        }
        next = g_pending_starts.size();
        // One disabled and enabled again before its Start keeps its first place (tests/conformance
        // start-order-reenable-unstarted), though its Update moves to the end: a script queued twice
        // (enqueue_pending_start after a disable) runs once, at its first place (start_pending is cleared there).
        const uint64_t epoch0 = graveyard_flush_epoch();
        for (const PendingStart& c : s_batch) {
            MonoBehaviour* mb = resolve_mb_fast(c.mb, c.id, epoch0);
            if (!mb || !listed_alive(mb) || !mb->start_pending || !active_and_enabled(mb)) continue;
            start_script(mb, where.c_str());
        }
    }
    s_running = false;
    // Keep only what is still waiting (a script queued while inactive in hierarchy keeps start_pending: none today,
    // since disabling clears it, but the queue must not lose one).
    g_pending_starts.erase(
        std::remove_if(g_pending_starts.begin(), g_pending_starts.end(), [](int32_t id) {
            MonoBehaviour* mb = live_mono_behaviour(id);
            return !mb || !listed_alive(mb) || !mb->start_pending;
        }),
        g_pending_starts.end());
}

template <bool Profiled>
void send_all_impl(const MethodInfo* Messages::*which, const char* message, const std::string& where) {
    profile::Counter* dc = nullptr;
    if constexpr (Profiled) {
        static profile::Counter* const c_fixed = profile::counter("player: FixedUpdate dispatch");
        static profile::Counter* const c_update = profile::counter("player: Update dispatch");
        static profile::Counter* const c_late = profile::counter("player: LateUpdate dispatch");
        if (which == &Messages::fixed_update) dc = c_fixed;
        else if (which == &Messages::update) dc = c_update;
        else if (which == &Messages::late_update) dc = c_late;
    }
    std::optional<profile::Scope> dispatch_profile_scope;
    if constexpr (Profiled) dispatch_profile_scope.emplace(dc);

    ActiveTickList* tick = active_tick_list_for(which);
    uint32_t snap_rebind_gen = 0;
    DispatchList list = tick ? tick->get_snapshot(snap_rebind_gen) : scripts_with(which, message);
    if (!list || list->empty()) return;

    // One DispatchScope for the whole pass: raw MonoBehaviour* pointers in *list stay valid
    // across all callbacks (graveyard cannot flush until the pass ends) without per-callback on_main().
    managed::DispatchScope dispatch_scope;

    char phase_buf[96];
    const int n = std::snprintf(phase_buf, sizeof phase_buf, "%s %s", where.c_str(), message);
    const size_t phase_len = n > 0 ? std::min<size_t>(size_t(n), sizeof(phase_buf) - 1) : 0;
    bool phase_set = false;
    uint64_t phase_gen = 0;

    auto invoke_direct = il2cpp::radical_invoke_direct_void0;
    auto direct_lookup = il2cpp::radical_method_direct_void0;
    const bool from_tick = (tick != nullptr);
    // A script enabled again during this pass (disabled and enabled, or its GameObject deactivated and activated)
    // waits for the next one, as in Unity: it left the list and joins it at the end.
    const uint64_t pass_enable_seq = g_enable_seq;

    for (const DispatchEntry& e : *list) {
        MonoBehaviour* mb = e.mb;
        if (from_tick) {
            if (!mb->enabled_active || mb->destroying || mb->destroyed || mb->enable_seq > pass_enable_seq)
                [[unlikely]] continue;
            // Enabled since the last Start pass (from a WaitForFixedUpdate coroutine, a coroutine after Update, a
            // PlayerLoop system): Unity starts it here, just before its first message of this pass.
            if (!mb->did_start) [[unlikely]] {
                if (!mb->start_pending || !active_and_enabled(mb)) continue;
                start_script(mb, where.c_str());
                if (!mb->enabled_active || mb->destroying || mb->destroyed) continue;
                phase_gen = icalls::set_phase(phase_buf, phase_len);
                phase_set = true;
            }
        } else {
            if (!listed_alive(mb) || !mb->enabled || !mb->did_start || !active_and_enabled(mb)) continue;
        }

        void* direct_fn = e.direct_fn;
        const MethodInfo* method = e.method;
        report::MessageSlot* slot = e.slot;
        profile::Counter* sc = nullptr;
        if constexpr (Profiled) sc = e.prof_counter;

        if (!method) [[unlikely]] {
            Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
            if (!klass) continue;
            const Messages& m = messages_of(klass);
            method = m.*which;
            if (!method) continue;
            slot = report::message_slot(m.full_name + "." + message);
            if constexpr (Profiled) {
                if (!sc)
                    sc = profile::script_counter(klass, class_assembly_name(klass), m.full_name.c_str(), message);
            }
            if (direct_lookup) direct_fn = direct_lookup(method);
        } else if constexpr (Profiled) {
            if (!sc) [[unlikely]] {
                if (Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire)) {
                    sc = profile::script_counter(klass, class_assembly_name(klass),
                                                 messages_of(klass).full_name.c_str(), message);
                }
            }
        }

        Il2CppObject* self = e.wrapper;
        if (!self || managed::wrapper_rebind_generation() != snap_rebind_gen) [[unlikely]] {
            self = managed::wrapper_of(mb);
            if (!self) continue;
        }

        if (!phase_set) [[unlikely]] {
            phase_gen = icalls::set_phase(phase_buf, phase_len);
            phase_set = true;
        }

        report::note_message_begin(slot);
        Il2CppException* exc = nullptr;
        if (direct_fn && invoke_direct) [[likely]] {
            if constexpr (Profiled) {
                profile::Scope timed(sc);
                exc = invoke_direct(direct_fn, self);
            } else {
                exc = invoke_direct(direct_fn, self);
            }
        } else {
            if constexpr (Profiled) {
                profile::Scope timed(sc);
                il2cpp::il2cpp_runtime_invoke(method, self, nullptr, &exc);
            } else {
                il2cpp::il2cpp_runtime_invoke(method, self, nullptr, &exc);
            }
            if (!exc && tick && direct_lookup && direct_lookup(method)) {
                tick->mark_dirty();
            }
        }
        const bool ok = (exc == nullptr);
        report::note_message(slot, ok);
        if (!ok) [[unlikely]] {
            managed::log_invoke_exception(method, exc, report::message_slot_name(slot));
        }
        if (icalls::phase_generation() != phase_gen) [[unlikely]] {
            phase_gen = icalls::set_phase(phase_buf, phase_len);
        }
    }
}

void send_all_plain(const MethodInfo* Messages::*which, const char* message, const std::string& where) {
    send_all_impl<false>(which, message, where);
}

void send_all_profiled(const MethodInfo* Messages::*which, const char* message, const std::string& where) {
    send_all_impl<true>(which, message, where);
}

struct CameraCallbackCache {
    bool ready = false;
    Il2CppClass* cam_cls = nullptr;
    FieldInfo* on_pre_cull = nullptr;
    FieldInfo* on_pre_render = nullptr;
    FieldInfo* on_post_render = nullptr;
    const MethodInfo* fire_pre_cull = nullptr;
    const MethodInfo* fire_pre_render = nullptr;
    const MethodInfo* fire_post_render = nullptr;
};
CameraCallbackCache g_camera_cbs;

void init_camera_callbacks() {
    if (g_camera_cbs.ready) return;
    g_camera_cbs.ready = true;
    Il2CppClass* c = managed::find_class("UnityEngine", "Camera");
    g_camera_cbs.cam_cls = c;
    if (!c) return;
    if (il2cpp::il2cpp_class_get_field_from_name) {
        g_camera_cbs.on_pre_cull = il2cpp::il2cpp_class_get_field_from_name(c, "onPreCull");
        g_camera_cbs.on_pre_render = il2cpp::il2cpp_class_get_field_from_name(c, "onPreRender");
        g_camera_cbs.on_post_render = il2cpp::il2cpp_class_get_field_from_name(c, "onPostRender");
    }
    if (il2cpp::il2cpp_class_get_method_from_name) {
        g_camera_cbs.fire_pre_cull = il2cpp::il2cpp_class_get_method_from_name(c, "FireOnPreCull", 1);
        g_camera_cbs.fire_pre_render = il2cpp::il2cpp_class_get_method_from_name(c, "FireOnPreRender", 1);
        g_camera_cbs.fire_post_render = il2cpp::il2cpp_class_get_method_from_name(c, "FireOnPostRender", 1);
    }
}

// OnBecameVisible / OnBecameInvisible (render/visibility.h) to every script on `go`, enabled or not, as Unity sends
// them; one returning IEnumerator runs as a coroutine.
void send_visibility_message(GameObject* go, render::VisibilityMessage which) {
    const bool visible = which == render::VisibilityMessage::BecameVisible;
    const MethodInfo* Messages::*member = visible ? &Messages::on_became_visible : &Messages::on_became_invisible;
    const char* name = visible ? "OnBecameVisible" : "OnBecameInvisible";
    if (!go || go->is_destroyed()) return;
    int32_t ids[16];
    std::vector<int32_t> more;
    size_t n = 0;
    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroyed) continue;
        auto* mb = static_cast<MonoBehaviour*>(c);
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass || !(messages_of(klass).*member)) continue;
        if (n < 16) ids[n++] = mb->instance_id;
        else more.push_back(mb->instance_id);
    }
    if (n == 0) return;
    const std::string saved = icalls::current_phase();
    auto deliver = [&](int32_t id) {
        MonoBehaviour* mb = live_mono_behaviour(id);
        if (!mb || mb->destroyed) return;
        const MethodInfo* m = messages_of(mb->managed_class).*member;
        if (!m) return;
        icalls::set_phase(managed::class_full_name(mb->managed_class.load()) + "." + name);
        send(mb, m, name, nullptr, true);
    };
    for (size_t i = 0; i < n; i++) deliver(ids[i]);
    for (int32_t id : more) deliver(id);
    icalls::set_phase(saved);
}

void render_cameras(const std::string& where) {
    // Rendering is runtime/render's (render::render_frame): cameras that render into a texture
    // first, then the rest, each group by depth. Per camera it calls back here for Unity's
    // messages, in Unity's order: OnPreCull, OnPreRender, (scene), OnRenderObject on every script,
    // OnPostRender, then the OnRenderImage chain; camera messages go to scripts on the camera's
    // GameObject.
    init_camera_callbacks();
    std::vector<Camera*> cams;
    for (Camera* c : cameras())
        if (c->enabled && c->game_object && !c->destroying && !c->game_object->destroying &&
            active_in_hierarchy(c->game_object))
            cams.push_back(c);
    // A script may destroy the camera (DestroyImmediate(GetComponent<Camera>()) clears game_object) or its
    // GameObject mid-loop: the camera's remaining messages are then dropped, as Unity stops rendering that camera.
    auto camera_gone = [](Camera* cam) {
        return !cam || cam->is_destroyed() || !cam->game_object || cam->game_object->is_destroyed();
    };
    auto label = [&](Camera* cam) {
        return where + " camera '" + (cam && cam->game_object ? cam->game_object->name : std::string()) + "'";
    };
    auto fire_camera_callback = [&](Camera* cam, FieldInfo* f, const MethodInfo* m, const char* field_name,
                                    const char* invoke_name) {
        if (camera_gone(cam) || !g_camera_cbs.cam_cls) return;
        Il2CppObject* del = nullptr;
        if (f && il2cpp::il2cpp_field_static_get_value) {
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (!del) return;
        }
        if (il2cpp::il2cpp_array_data_ptr != nullptr) {
            if (!del) return;
            Il2CppObject* w = managed::wrapper_of(cam);
            if (!w) return;
            icalls::set_phase(label(cam) + " Camera." + field_name);
            try {
                invoke_dn2cpp_action1(del, w);
            } catch (...) {
                RERROR("render", "exception while invoking Camera.%s", field_name);
            }
            return;
        }
        if (m) {
            Il2CppObject* w = managed::wrapper_of(cam);
            if (!w) return;
            void* args[1] = {w};
            icalls::set_phase(label(cam) + " Camera." + field_name);
            managed::invoke(m, nullptr, args, invoke_name);
        }
    };
    std::vector<int32_t> cam_mb_ids;
    auto dispatch_camera_message = [&](Camera* cam, const MethodInfo* Messages::*msg, const char* msg_name) {
        if (camera_gone(cam)) return;
        cam_mb_ids.clear();
        for (Component* c : cam->game_object->components) {
            if (c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (active_and_enabled(mb) && mb->did_start && (messages_of(mb->managed_class).*msg) != nullptr)
                cam_mb_ids.push_back(mb->instance_id);
        }
        if (cam_mb_ids.empty()) return;
        const std::string phase = label(cam) + " " + msg_name;
        for (int32_t id : cam_mb_ids) {
            if (camera_gone(cam)) return;
            MonoBehaviour* mb = live_mono_behaviour(id);
            if (!mb || !active_and_enabled(mb)) continue;
            const MethodInfo* m = messages_of(mb->managed_class).*msg;
            if (!m) continue;
            icalls::set_phase(phase);
            send(mb, m, msg_name);
        }
    };
    render::CameraHooks hooks;
    hooks.pre_cull = [&](Camera* cam) {
        fire_camera_callback(cam, g_camera_cbs.on_pre_cull, g_camera_cbs.fire_pre_cull, "onPreCull",
                             "Camera.FireOnPreCull");
        dispatch_camera_message(cam, &Messages::on_pre_cull, "OnPreCull");
    };
    hooks.pre_render = [&](Camera* cam) {
        fire_camera_callback(cam, g_camera_cbs.on_pre_render, g_camera_cbs.fire_pre_render, "onPreRender",
                             "Camera.FireOnPreRender");
        dispatch_camera_message(cam, &Messages::on_pre_render, "OnPreRender");
    };
    hooks.render_object = [&](Camera* cam) {
        if (camera_gone(cam)) return;
        // Every script gets OnRenderObject (send_all's rules), until one of them destroys the camera.
        uint32_t snap_rebind_gen = 0;
        DispatchList list = g_tick_lists.on_render_object.get_snapshot(snap_rebind_gen);
        if (!list || list->empty()) return;
        managed::DispatchScope dispatch_scope;
        std::string phase;
        bool phase_set = false;
        uint64_t phase_gen = 0;
        auto invoke_direct = il2cpp::radical_invoke_direct_void0;
        auto direct_lookup = il2cpp::radical_method_direct_void0;
        for (const DispatchEntry& e : *list) {
            if (camera_gone(cam)) return;
            MonoBehaviour* mb = e.mb;
            if (!mb->enabled_active || mb->destroying || mb->destroyed) [[unlikely]] continue;
            void* direct_fn = e.direct_fn;
            const MethodInfo* method = e.method;
            report::MessageSlot* slot = e.slot;
            if (!method) [[unlikely]] {
                Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
                if (!klass) continue;
                const Messages& m = messages_of(klass);
                method = m.on_render_object;
                if (!method) continue;
                slot = report::message_slot(m.full_name + ".OnRenderObject");
                if (direct_lookup) direct_fn = direct_lookup(method);
            }
            Il2CppObject* self = e.wrapper;
            if (!self || managed::wrapper_rebind_generation() != snap_rebind_gen) [[unlikely]] {
                self = managed::wrapper_of(mb);
                if (!self) continue;
            }
            if (!phase_set) [[unlikely]] {
                phase = label(cam) + " OnRenderObject";
                phase_gen = icalls::set_phase(phase);
                phase_set = true;
            }
            report::note_message_begin(slot);
            Il2CppException* exc = nullptr;
            if (direct_fn && invoke_direct) [[likely]] {
                exc = invoke_direct(direct_fn, self);
            } else {
                il2cpp::il2cpp_runtime_invoke(method, self, nullptr, &exc);
                if (!exc && direct_lookup && direct_lookup(method)) {
                    g_tick_lists.on_render_object.mark_dirty();
                }
            }
            const bool ok = (exc == nullptr);
            report::note_message(slot, ok);
            if (!ok) [[unlikely]] {
                managed::log_invoke_exception(method, exc, report::message_slot_name(slot));
            }
            if (icalls::phase_generation() != phase_gen) [[unlikely]] {
                phase_gen = icalls::set_phase(phase);
            }
        }
    };
    hooks.post_render = [&](Camera* cam) {
        fire_camera_callback(cam, g_camera_cbs.on_post_render, g_camera_cbs.fire_post_render, "onPostRender",
                             "Camera.FireOnPostRender");
        dispatch_camera_message(cam, &Messages::on_post_render, "OnPostRender");
    };
    hooks.image_effect_count = [&](Camera* cam) {
        if (camera_gone(cam)) return 0;
        int n = 0;
        for (Component* c : cam->game_object->components) {
            if (c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (active_and_enabled(mb) && mb->did_start && messages_of(mb->managed_class).on_render_image) n++;
        }
        return n;
    };
    hooks.image_effect = [&](Camera* cam, int index, render::RenderTexture* src, render::RenderTexture* dst) {
        if (camera_gone(cam)) return;
        int n = 0;
        MonoBehaviour* target = nullptr;
        const MethodInfo* method = nullptr;
        for (Component* c : cam->game_object->components) {
            if (c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (!active_and_enabled(mb) || !mb->did_start) continue;
            const MethodInfo* m = messages_of(mb->managed_class).on_render_image;
            if (!m) continue;
            if (n++ == index) {
                target = mb;
                method = m;
                break;
            }
        }
        if (!target) return;
        // Destination null: the screen.
        void* args[2] = {managed::wrapper_of(src), managed::wrapper_of(dst)};
        icalls::set_phase(label(cam) + " OnRenderImage");
        send(target, method, "OnRenderImage", args);
    };
    render::render_frame(cams, hooks, where);
}

void probe_progress(const std::string& when) { report::probe(when); }

// OnApplicationFocus / OnApplicationPause to every active script, as the player's message pump
// sends them between frames.
void send_bool_message(const MethodInfo* Messages::*which, const char* message, bool value, const std::string& where) {
    DispatchList list = scripts_with(which, message);
    if (list->empty()) return;
    std::string phase;
    bool phase_set = false;
    uint64_t phase_gen = 0;
    for (const DispatchEntry& e : *list) {
        MonoBehaviour* mb = e.mb;
        if (!listed_alive(mb) || !active_and_enabled(mb)) continue;
        const MethodInfo* m = e.method;
        report::MessageSlot* slot = e.slot;
        if (!m) {
            Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
            if (!klass) continue;
            m = messages_of(klass).*which;
            if (!m) continue;
            slot = report::message_slot(managed::class_full_name(klass) + "." + message);
        }
        if (!phase_set) {
            phase = where + " " + message;
            phase_gen = icalls::set_phase(phase);
            phase_set = true;
        }
        void* args[1] = {&value};
        send_fast(mb, m, slot, phase, phase_gen, args);
    }
}

// Focus changes, in Unity's order: losing focus sends OnApplicationFocus(false) and then, when
// the player doesn't run in the background, OnApplicationPause(true); getting it back sends
// OnApplicationPause(false) and then OnApplicationFocus(true). The first frame sends
// OnApplicationFocus(true) once the app has focus (at once with a hidden window).
bool runs_in_background();
bool g_focus_sent = false, g_has_focus = false;
void deliver_focus(const std::string& where) {
    bool focused = screen::focused();
    if (!g_focus_sent && !focused) return;  // not focused yet at start: nothing to send
    if (g_focus_sent && focused == g_has_focus) return;
    bool first = !g_focus_sent;
    bool pauses = !runs_in_background();
    g_focus_sent = true;
    g_has_focus = focused;
    if (!first) RLOG("player", "%s: application %s focus", where.c_str(), focused ? "got" : "lost");
    if (!focused) {
        send_bool_message(&Messages::on_application_focus, "OnApplicationFocus", false, where);
        if (pauses) send_bool_message(&Messages::on_application_pause, "OnApplicationPause", true, where);
    } else {
        if (pauses && !first) send_bool_message(&Messages::on_application_pause, "OnApplicationPause", false, where);
        send_bool_message(&Messages::on_application_focus, "OnApplicationFocus", true, where);
    }
}

// PlayerSettings.runInBackground; RADICAL_RUN_IN_BACKGROUND=0|1 overrides it for tests.
bool runs_in_background() {
    static const int forced = [] {
        const char* e = std::getenv("RADICAL_RUN_IN_BACKGROUND");
        return e && (*e == '0' || *e == '1') ? *e - '0' : -1;
    }();
    if (forced >= 0) return forced == 1;
    return assets::is_open() && assets::settings().run_in_background;
}

// Focus is lost and the player doesn't run in the background.
bool suspended() { return g_focus_sent && !g_has_focus && !runs_in_background(); }

// Pumps devices until the app has focus again.
enum class Resume { Resumed, WindowClosed, Stuck };
// Stuck: nothing can give focus back (a hidden window and no later `focus 1` in the input
// script); the run stops with exit code 1.
Resume wait_while_suspended(int next_frame) {
    RLOG("player", "suspended before frame %d: focus lost and runInBackground is off", next_frame);
    double since = state.realtime_since_startup();
    while (!screen::focused()) {
        input::poll_suspended(next_frame);
        if (gfx::Device* dev = gfx::existing_device(); dev && !dev->pump_events()) {
            state.quit_requested = true;
            RLOG("player", "window closed while suspended");
            return Resume::WindowClosed;
        }
        if (screen::focused()) break;
        if (!screen::real_focus_matters()) {
            RERROR("player", "suspended with a window that never takes focus and no later 'focus 1' in the input "
                             "script: stopping the run (exit code 1)");
            return Resume::Stuck;
        }
        platform::wait_for_events(50);
    }
    timing::resume();
    RLOG("player", "resumed after %.2f s suspended", state.realtime_since_startup() - since);
    return Resume::Resumed;
}

bool window_closed() {
    gfx::Device* dev = gfx::existing_device();
    return dev && !dev->pump_events();
}

}  // namespace

double timeline_asset_duration(int32_t duration_mode, double fixed_duration, double clips_end) {
    if (duration_mode == 1) return fixed_duration > 0.0 ? fixed_duration : clips_end;  // FixedLength
    // BasedOnClips: Unity's TimelineAsset.duration is the clips' end one DiscreteTime tick (1e-12 s) before it, so
    // that the last clip is still evaluated at the end, in Timeline's own arithmetic: the end rounded to ticks
    // (DiscreteTime.DoubleToDiscreteTime, time / 1e-12 + 0.5 truncated), one tick off, times 1e-12 (ToDouble).
    // A 59/60 s clip (float) ends at 0.983333349227, not 0.9833333492269 (tests/conformance timeline-chain-odd).
    if (clips_end <= 0.0) return 0.0;
    const double ticks = clips_end / 1e-12 + 0.5;
    if (!(ticks < 9.2233720368547758e18)) return clips_end;
    return double(int64_t(ticks) - 1) * 1e-12;
}

namespace {

struct MessageReceiver {
    const MethodInfo* method = nullptr;
    bool with_arg = false;   // pass the value
    bool value_type = false; // the parameter is a value type: pass the unboxed value
};

// The script's method for SendMessage(name, value), by class level from the most derived up to MonoBehaviour, as
// Unity looks it up: the first level with a method of that name decides. With a value, a one-parameter method the
// value fits, else a parameterless one at that level. A null value means no argument: only a parameterless method;
// a one-parameter one is skipped with Unity's error, once per name. Cached per (class, name, the value's class).
const MessageReceiver& message_receiver(Il2CppClass* klass, const std::string& name, Il2CppClass* value_class) {
    using Key = std::tuple<Il2CppClass*, std::string, Il2CppClass*>;
    static std::map<Key, MessageReceiver> cache;
    const Key key{klass, name, value_class};
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    struct Found {
        const MethodInfo *none = nullptr, *fitting = nullptr;
    };
    std::vector<MessageLevel> levels;
    std::vector<Found> found;
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        MessageLevel l;
        Found f;
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (!il2cpp::il2cpp_method_is_instance(m) || name != il2cpp::il2cpp_method_get_name(m) || managed::takes_byref(m))
                continue;
            const uint32_t argc = il2cpp::il2cpp_method_get_param_count(m);
            if (argc == 0) {
                l.parameterless = true;
                if (!f.none) f.none = m;
            } else if (argc == 1) {
                l.one_parameter = true;
                Il2CppClass* p = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_param(m, 0));
                if (value_class && p && !f.fitting && managed::is_subclass(value_class, p)) {
                    l.one_parameter_fits = true;
                    f.fitting = m;
                }
            }
        }
        levels.push_back(l);
        found.push_back(f);
    }
    MessageReceiver r;
    MessagePick pick = MessagePick::None;
    const int level = pick_message_receiver(levels, value_class != nullptr, &pick);
    if (pick == MessagePick::WithValue) {
        r.method = found[size_t(level)].fitting;
        r.with_arg = true;
        r.value_type = il2cpp::il2cpp_class_is_valuetype(
            il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_param(r.method, 0)));
    } else if (pick == MessagePick::Parameterless) {
        r.method = found[size_t(level)].none;
    } else if (pick == MessagePick::RequiresOne) {
        RERROR_ONCE_KEY("Debug", name.c_str(),
                        "Failed to call function %s of class %s\nCalling function %s with no parameters but the "
                        "function requires 1.",
                        name.c_str(), managed::class_full_name(klass).c_str(), name.c_str());
    }
    return cache.emplace(key, r).first->second;
}

}  // namespace

int pick_message_receiver(const std::vector<MessageLevel>& levels, bool has_value, MessagePick* pick) {
    *pick = MessagePick::None;
    for (size_t i = 0; i < levels.size(); i++) {
        const MessageLevel& l = levels[i];
        if (!l.parameterless && !l.one_parameter) continue;  // nothing of that name here: look further up
        if (has_value && l.one_parameter_fits) *pick = MessagePick::WithValue;
        else if (l.parameterless) *pick = MessagePick::Parameterless;
        else if (!has_value) *pick = MessagePick::RequiresOne;  // null: no argument, and the method needs one
        return int(i);  // this level decides, whether it calls anything or not
    }
    return -1;
}

void log_no_receiver(const std::string& name) {
    // Unity's error, every time, on the Debug channel the game's own errors use.
    RERROR("Debug", "SendMessage %s has no receiver!", name.c_str());
}

bool send_message(GameObject* go, const std::string& name, Il2CppObject* value, int32_t options) {
    if (name.empty()) return false;
    // A prefab asset (a scene script's reference to it) is in no hierarchy: its scripts never woke, and Unity sends them
    // nothing, without RequireReceiver's error (asset-object conformance probe).
    if (go && go->persistent_asset) return false;
    bool received = false;
    if (go && !go->destroying && active_in_hierarchy(go)) {
        std::vector<int32_t> scripts;
        for (Component* c : go->components)
            if (c && c->class_id == ClassID::MonoBehaviour) scripts.push_back(c->instance_id);
        Il2CppClass* value_class = value ? il2cpp::il2cpp_object_get_class(value) : nullptr;
        for (int32_t id : scripts) {
            auto* mb = dynamic_cast<MonoBehaviour*>(find_object(id));
            if (!mb || mb->destroying || !mb->managed_class.load()) continue;
            const MessageReceiver& r = message_receiver(mb->managed_class.load(), name, value_class);
            if (!r.method) continue;
            received = true;
            void* args[1] = {r.value_type ? il2cpp::il2cpp_object_unbox(value) : value};
            struct PhaseGuard {
                std::string saved = icalls::current_phase();
                ~PhaseGuard() { icalls::set_phase(saved); }
            } guard;
            icalls::set_phase(managed::class_full_name(mb->managed_class.load()) + "." + name);
            send(mb, r.method, name.c_str(), r.with_arg ? args : nullptr, true);
        }
    }
    if (!received && options == 0) log_no_receiver(name);
    return received;
}

namespace {
// GameObject.Find's index: every GameObject with a name, by the name's hash and then creation, and those without one
// (named after they were indexed: checked by name at each call). Valid while no GameObject is made or destroyed
// (class_generation) and no object renamed (compact_name_rename_epoch); entries are filtered for being alive, active
// and in a scene at each call, so activation and prefab finishing need no rebuild.
struct FindEntry {
    size_t hash;
    uint32_t creation;
    GameObject* go;
};
struct FindIndex {
    std::vector<FindEntry> named;
    std::vector<GameObject*> unnamed;
    uint64_t class_gen = 0, rename_epoch = 0;
    bool valid = false;
};
FindIndex g_find;

void refresh_find_index() {
    const uint64_t gen = class_generation(ClassID::GameObject);
    const uint64_t renames = compact_name_rename_epoch();
    if (g_find.valid && g_find.class_gen == gen && g_find.rename_epoch == renames) return;
    g_find.class_gen = gen;
    g_find.rename_epoch = renames;
    g_find.valid = true;
    g_find.named.clear();
    g_find.unnamed.clear();
    ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
    for (Object* o : gos) {
        auto* go = static_cast<GameObject*>(o);
        if (go->name.empty()) g_find.unnamed.push_back(go);
        else g_find.named.push_back({std::hash<std::string_view>()(go->name.view()), go->creation, go});
    }
    std::sort(g_find.named.begin(), g_find.named.end(), [](const FindEntry& a, const FindEntry& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.creation < b.creation;
    });
}

// `go` is a live, active scene object whose parents' names are `parents` ('/'-separated, nearest last), and a root
// when `rooted`.
bool find_matches(GameObject* go, std::string_view parents, bool has_parents, bool rooted) {
    if (go->destroyed || go->destroying || go->persistent_asset || !active_in_hierarchy(go)) return false;
    Transform* t = go->transform();
    if (!t) return false;
    while (has_parents) {
        const size_t slash = parents.rfind('/');
        const std::string_view part = slash == std::string_view::npos ? parents : parents.substr(slash + 1);
        t = t->parent;
        if (!t || !t->game_object || t->game_object->name != part) return false;
        if (slash == std::string_view::npos) break;
        parents = parents.substr(0, slash);
    }
    return !rooted || !t->parent;
}

// Unity's order among matches: its active-object list, in the order objects became active.
bool find_before(GameObject* a, GameObject* b) {
    if (a->activation_seq != b->activation_seq) return a->activation_seq < b->activation_seq;
    return a->creation < b->creation;
}
}  // namespace

GameObject* find_game_object(std::string_view path) {
    const bool rooted = !path.empty() && path[0] == '/';
    if (rooted) path.remove_prefix(1);
    const size_t slash = path.rfind('/');
    const bool has_parents = slash != std::string_view::npos;
    const std::string_view name = has_parents ? path.substr(slash + 1) : path;
    const std::string_view parents = has_parents ? path.substr(0, slash) : std::string_view{};
    refresh_find_index();
    GameObject* best = nullptr;
    const size_t h = std::hash<std::string_view>()(name);
    auto it = std::lower_bound(g_find.named.begin(), g_find.named.end(), h,
                               [](const FindEntry& e, size_t v) { return e.hash < v; });
    for (; it != g_find.named.end() && it->hash == h; ++it)
        if (it->go->name == name && (!best || find_before(it->go, best)) &&
            find_matches(it->go, parents, has_parents, rooted))
            best = it->go;
    for (GameObject* go : g_find.unnamed)
        if (go->name == name && (!best || find_before(go, best)) && find_matches(go, parents, has_parents, rooted))
            best = go;
    return best;
}

std::vector<GameObject*> game_objects_with_tag(const std::string& tag) {
    std::vector<GameObject*> out;
    const int32_t want = find_tag_id(tag);
    if (want < 0) return out;
    for (Object* o : all_objects()) {
        auto* go = o->class_id == ClassID::GameObject && !o->destroying ? static_cast<GameObject*>(o) : nullptr;
        if (go && !go->persistent_asset && int32_t(go->tag_id) == want && active_in_hierarchy(go)) out.push_back(go);
    }
    std::stable_sort(out.begin(), out.end(), [](GameObject* a, GameObject* b) { return a->instance_id < b->instance_id; });
    return out;
}

namespace {
struct PhysicsMessage {
    const MethodInfo* method = nullptr;
    bool with_arg = false;
};

constexpr const char* kPhysics2DMessageNames[6] = {
    "OnTriggerEnter2D", "OnTriggerStay2D", "OnTriggerExit2D",
    "OnCollisionEnter2D", "OnCollisionStay2D", "OnCollisionExit2D",
};

int physics2d_message_index(const char* message) {
    if (!message || message[0] != 'O' || message[1] != 'n') return -1;
    for (int i = 0; i < 6; i++)
        if (std::strcmp(message, kPhysics2DMessageNames[i]) == 0) return i;
    return -1;
}

struct ClassPhysics2DMessages {
    PhysicsMessage msg[6];
    uint8_t mask = 0;
};

const ClassPhysics2DMessages& class_physics2d_messages(Il2CppClass* klass) {
    static std::unordered_map<Il2CppClass*, ClassPhysics2DMessages> cache;
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    ClassPhysics2DMessages entry;
    for (int i = 0; i < 6; i++) {
        PhysicsMessage& f = entry.msg[i];
        if ((f.method = find_message(klass, kPhysics2DMessageNames[i], 1))) f.with_arg = true;
        else f.method = find_message(klass, kPhysics2DMessageNames[i], 0);
        if (f.method) entry.mask |= uint8_t(1u << i);
    }
    return cache.emplace(klass, entry).first->second;
}

// A physics message's overload on a class: one parameter first, else none (cached).
const PhysicsMessage& physics_message(Il2CppClass* klass, const char* message) {
    const int idx = physics2d_message_index(message);
    if (idx >= 0) return class_physics2d_messages(klass).msg[idx];
    static std::map<std::pair<Il2CppClass*, std::string>, PhysicsMessage> cache;
    auto key = std::make_pair(klass, std::string(message));
    auto it = cache.find(key);
    if (it == cache.end()) {
        PhysicsMessage f;
        if ((f.method = find_message(klass, message, 1))) f.with_arg = true;
        else f.method = find_message(klass, message, 0);
        it = cache.emplace(key, f).first;
    }
    return it->second;
}

// A class's physics message mask (class_physics2d_messages, which never changes once made) through a small
// direct-mapped table on the main thread: Physics2D reads it for colliders' GameObjects on every step and every
// message, and the map lookup per MonoBehaviour was most of the cost.
uint8_t class_physics2d_mask(Il2CppClass* klass) {
    struct Slot {
        Il2CppClass* klass = nullptr;
        uint8_t mask = 0;
    };
    static Slot slots[256];
    const uintptr_t k = reinterpret_cast<uintptr_t>(klass);
    Slot& s = slots[((k >> 4) ^ (k >> 12)) & 255u];
    if (s.klass != klass) {
        s.mask = class_physics2d_messages(klass).mask;
        s.klass = klass;
    }
    return s.mask;
}
}  // namespace

// An inactive GameObject's scripts count (send_physics_message).
uint8_t physics_message_mask(const GameObject* go) {
    if (!go || go->destroyed || go->destroying || go->persistent_asset) return 0;
    uint8_t mask = 0;
    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroying) continue;
        if (Il2CppClass* klass = c->managed_class.load(std::memory_order_acquire)) mask |= class_physics2d_mask(klass);
    }
    return mask;
}

bool has_physics_message(const GameObject* go, const char* message) {
    const int idx = physics2d_message_index(message);
    if (idx >= 0) return (physics_message_mask(go) & uint8_t(1u << idx)) != 0;
    if (!go || go->destroyed || go->destroying || go->persistent_asset) return false;
    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroying) continue;
        if (Il2CppClass* klass = c->managed_class.load(std::memory_order_acquire))
            if (physics_message(klass, message).method) return true;
    }
    return false;
}

// Physics messages reach scripts on an inactive GameObject too: a deactivation's Exits, and the rest of an Enter one
// side's handler deactivated the other side in (Unity, conformance probe physics2d-exit). Only colliders in the world
// make messages, so no other message finds its GameObject inactive.
void send_physics_message(GameObject* go, const char* message, Il2CppObject* arg) {
    if (!go || go->destroyed || go->destroying || go->persistent_asset) return;
    std::vector<int32_t> ids;
    for (Component* c : go->components)
        if (c && c->class_id == ClassID::MonoBehaviour) ids.push_back(c->instance_id);
    for (int32_t id : ids) {
        MonoBehaviour* mb = live_mono_behaviour(id);
        if (!mb || mb->destroying || !mb->did_awake || !mb->game_object) continue;
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) continue;
        const PhysicsMessage& m = physics_message(klass, message);
        if (!m.method) continue;
        struct PhaseGuard {
            std::string saved = icalls::current_phase();
            ~PhaseGuard() { icalls::set_phase(saved); }
        } guard;
        icalls::set_phase(managed::class_full_name(klass) + "." + message);
        void* args[1] = {arg};
        send(mb, m.method, message, m.with_arg ? args : nullptr, true);
    }
}

namespace detail {
HierarchyMessageObserver g_hierarchy_observer = nullptr;
}  // namespace detail

namespace {
struct HierarchyMethodEntry {
    const MethodInfo* method = nullptr;
    std::string phase;
};

// Per-message cache of (MethodInfo*, pre-formatted phase label), keyed directly by Il2CppClass* for well-known
// hierarchy messages so steady-state dispatch does zero string allocations.
std::unordered_map<Il2CppClass*, HierarchyMethodEntry>& hierarchy_method_map(const char* message) {
    if (std::strcmp(message, "OnCanvasGroupChanged") == 0) {
        static std::unordered_map<Il2CppClass*, HierarchyMethodEntry> m;
        return m;
    }
    if (std::strcmp(message, "OnTransformParentChanged") == 0) {
        static std::unordered_map<Il2CppClass*, HierarchyMethodEntry> m;
        return m;
    }
    if (std::strcmp(message, "OnRectTransformDimensionsChange") == 0) {
        static std::unordered_map<Il2CppClass*, HierarchyMethodEntry> m;
        return m;
    }
    if (std::strcmp(message, "OnCanvasHierarchyChanged") == 0) {
        static std::unordered_map<Il2CppClass*, HierarchyMethodEntry> m;
        return m;
    }
    static std::unordered_map<std::string, std::unordered_map<Il2CppClass*, HierarchyMethodEntry>> other;
    return other[message];
}

const HierarchyMethodEntry& hierarchy_method_entry(std::unordered_map<Il2CppClass*, HierarchyMethodEntry>& map,
                                                   Il2CppClass* klass, const char* message) {
    auto it = map.find(klass);
    if (it != map.end()) return it->second;
    HierarchyMethodEntry entry;
    entry.method = find_message(klass, message, 0);
    if (entry.method) entry.phase = managed::class_full_name(klass) + "." + message;
    return map.emplace(klass, std::move(entry)).first->second;
}

std::vector<std::vector<int32_t>>& hierarchy_id_scratch_pool() {
    static std::vector<std::vector<int32_t>> pool;
    return pool;
}

struct HierarchyIdScratchScope {
    std::vector<int32_t> ids;
    HierarchyIdScratchScope() {
        auto& pool = hierarchy_id_scratch_pool();
        if (!pool.empty()) {
            ids = std::move(pool.back());
            pool.pop_back();
            ids.clear();
        }
    }
    ~HierarchyIdScratchScope() {
        ids.clear();
        auto& pool = hierarchy_id_scratch_pool();
        if (pool.size() < 8) pool.push_back(std::move(ids));
    }
};

// Every script in the tree (inactive subtrees too: a handler may activate one mid-delivery, and delivery re-checks
// each script then), less those whose class has no handler for `message` (a script's class never changes).
template <bool kObserved>
void collect_hierarchy_mb_ids(GameObject* node, std::unordered_map<Il2CppClass*, HierarchyMethodEntry>& map,
                              const char* message, std::vector<int32_t>& out) {
    if (!node) return;
    for (Component* c : node->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour) continue;
        if constexpr (!kObserved) {
            Il2CppClass* klass = static_cast<MonoBehaviour*>(c)->managed_class.load(std::memory_order_acquire);
            if (klass && !hierarchy_method_entry(map, klass, message).method) continue;
        }
        out.push_back(c->instance_id);
    }
    if (Transform* t = node->transform()) {
        for (Transform* ch : t->children) {
            if (ch && ch->game_object) collect_hierarchy_mb_ids<kObserved>(ch->game_object, map, message, out);
        }
    }
}

// The delivery loop, made twice so a build whose test hook is unset (every build of radical) pays nothing per script.
template <bool kObserved>
void deliver_hierarchy_message(const std::vector<int32_t>& ids,
                               std::unordered_map<Il2CppClass*, HierarchyMethodEntry>& map, const char* message) {
    for (int32_t id : ids) {
        MonoBehaviour* mb = live_mono_behaviour(id);
        // Like SendMessage: disabled scripts get it too, scripts on inactive objects don't.
        if (!mb || mb->destroying || !mb->did_awake || !mb->game_object || mb->game_object->destroying ||
            !active_in_hierarchy(mb->game_object))
            continue;
        if constexpr (kObserved) detail::g_hierarchy_observer(id, message);
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) continue;
        const HierarchyMethodEntry& entry = hierarchy_method_entry(map, klass, message);
        if (!entry.method) continue;
        icalls::set_phase(entry.phase);
        send(mb, entry.method, message);
    }
}
}  // namespace

void send_hierarchy_message(GameObject* root, const char* message) {
    if (!root || root->destroyed || root->destroying || root->persistent_asset || !active_in_hierarchy(root)) return;
    auto& map = hierarchy_method_map(message);
    HierarchyIdScratchScope scratch;
    if (detail::g_hierarchy_observer) collect_hierarchy_mb_ids<true>(root, map, message, scratch.ids);
    else collect_hierarchy_mb_ids<false>(root, map, message, scratch.ids);
    if (scratch.ids.empty()) return;
    struct PhaseGuard {
        std::string saved = icalls::current_phase();
        ~PhaseGuard() { icalls::set_phase(saved); }
    } guard;
    if (detail::g_hierarchy_observer) deliver_hierarchy_message<true>(scratch.ids, map, message);
    else deliver_hierarchy_message<false>(scratch.ids, map, message);
}

void apply_settings() {
    if (!assets::is_open()) return;
    const assets::Settings& s = assets::settings();
    if (s.fixed_delta_time >= 0.0001) timing::set_fixed_delta_time(s.fixed_delta_time);
    state.fixed_step_delta_time = state.fixed_delta_time;
    state.maximum_delta_time = s.maximum_delta_time;
    state.time_scale = s.time_scale;
    state.vsync_count = s.vsync_count;
    state.active_color_space = s.active_color_space;
    state.screen_width = s.default_screen_width;
    state.screen_height = s.default_screen_height;
    state.company_name = s.company_name;
    state.product_name = s.product_name;
}

double State::realtime_since_startup() const { return timing::realtime_since_startup(); }

int present_interval() { return timing::present_interval(); }

GameObject* create_game_object(const std::string& name, Il2CppObject* managed_self) {
    auto* go = new GameObject();
    go->name = name;
    go->scene_handle = g_active_scene_handle;
    go->managed_class = managed::classes.game_object;
    auto* t = new Transform();
    t->managed_class = managed::classes.transform;
    go->add_component(t);
    if (managed_self) managed::bind_wrapper(go, managed_self);
    return go;
}

MonoBehaviour* create_script(GameObject* go, Il2CppClass* script_class) {
    auto* mb = new MonoBehaviour();
    // Unity's AddComponent takes the order the class's MonoScript has, or its [DefaultExecutionOrder].
    mb->execution_order = assets::script_execution_order(script_class);
    go->add_component(mb);
    // Unity constructs script wrappers (field initialisers run), unlike wrappers of engine objects.
    Il2CppObject* obj = il2cpp::il2cpp_object_new(script_class);
    managed::bind_wrapper(mb, obj);
    if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(script_class, ".ctor", 0)) {
        std::string what = managed::class_full_name(script_class) + "..ctor";
        std::string phase_before = icalls::current_phase();
        icalls::set_phase(what);
        report::note_message_begin(what);
        bool ok = managed::invoke(ctor, obj, nullptr, what.c_str());
        report::note_message(what, ok);
        icalls::set_phase(phase_before);
    }
    return mb;
}

struct ComponentFactoryEntry {
    ComponentMaker make = nullptr;
    ComponentCloner clone = nullptr;
    ComponentAdded added = nullptr;
};

std::map<std::string, ComponentFactoryEntry>& component_makers() {
    static std::map<std::string, ComponentFactoryEntry> makers;
    return makers;
}

std::unordered_map<Il2CppClass*, const ComponentFactoryEntry*>& component_maker_cache() {
    static std::unordered_map<Il2CppClass*, const ComponentFactoryEntry*> cache;
    return cache;
}

const ComponentFactoryEntry* component_maker_for(Il2CppClass* klass) {
    if (!klass) return nullptr;
    auto& cache = component_maker_cache();
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    const auto& makers = component_makers();
    auto mit = makers.find(managed::class_full_name(klass));
    const ComponentFactoryEntry* entry = mit != makers.end() ? &mit->second : nullptr;
    cache.emplace(klass, entry);
    return entry;
}

void register_component_maker(const char* class_full_name, ComponentMaker make, ComponentCloner clone,
                              ComponentAdded added) {
    component_makers()[class_full_name] = {make, clone, added};
    component_maker_cache().clear();
}

namespace {

// Director bindings name objects by instance id; an object replaced in place (Transform upgraded
// to RectTransform) hands its bindings to its replacement.
void remap_director_bindings(int32_t from_id, int32_t to_id) {
    if (!from_id) return;
    // Parsed activation tracks target the GameObject, which stays the same, so they need no re-parse.
    for (PlayableDirector* pd : objects_of_class<PlayableDirector>(ClassID::PlayableDirector)) {
        for (auto& b : pd->scene_bindings) {
            if (b.key_id == from_id) b.key_id = to_id;
            if (b.value_id == from_id) b.value_id = to_id;
        }
        for (auto& e : pd->exposed_references)
            if (e.value_id == from_id) e.value_id = to_id;
    }
}

// libil2cpp's path to a class's [RequireComponent] types. Its attribute exports construct every attribute a class has,
// running unrelated constructors, and the icall behind Type.GetCustomAttributes(Type) is registered only when the game
// uses it. Unity's own AttributeHelperEngine.GetRequiredComponents(Type), which native AddComponent calls (so builds
// keep it), asks for RequireComponent alone and walks the parents itself. It returns null when there are none.
managed::AttrLookup engine_required_components(Il2CppClass* klass, const std::function<void(Il2CppClass*)>& add) {
    static const MethodInfo* get_required = [] {
        Il2CppClass* helper = managed::find_class("UnityEngine", "AttributeHelperEngine");
        return helper ? il2cpp::il2cpp_class_get_method_from_name(helper, "GetRequiredComponents", 1) : nullptr;
    }();
    if (!get_required) return managed::AttrLookup::unsupported;
    Il2CppObject* type = il2cpp::il2cpp_type_get_object(il2cpp::il2cpp_class_get_type(klass));
    void* args[1] = {type};
    Il2CppObject* result = nullptr;
    if (!type || !managed::invoke(get_required, nullptr, args, "AttributeHelperEngine.GetRequiredComponents", &result))
        return managed::AttrLookup::failed;
    if (!result) return managed::AttrLookup::ok;
    auto* types = reinterpret_cast<Il2CppArray*>(result);
    auto** items = static_cast<Il2CppReflectionType**>(managed::array_data(types));
    for (uint32_t i = 0, n = il2cpp::il2cpp_array_length(types); i < n; ++i)
        if (items[i]) add(il2cpp::il2cpp_class_from_system_type(items[i]));
    Il2CppArray* volatile keep = types;  // the array's only root until the loop is done
    (void)keep;
    return managed::AttrLookup::ok;
}

// The component classes a class names in [RequireComponent] on itself or a parent (the attribute is inherited). Unity
// enforces them in AddComponent; saved scenes and prefabs already hold them. Reading them constructs RequireComponent
// instances, so it runs with no lock held, and only a complete answer is cached: a failed lookup is logged once and
// tried again on the next AddComponent of that class.
std::vector<Il2CppClass*> required_components(Il2CppClass* klass) {
    static std::mutex mu;
    static std::unordered_map<Il2CppClass*, std::vector<Il2CppClass*>> cache;
    static std::unordered_set<Il2CppClass*> failed;
    {
        std::lock_guard<std::mutex> lock(mu);
        auto it = cache.find(klass);
        if (it != cache.end()) return it->second;
    }
    static Il2CppClass* require = managed::find_class("UnityEngine", "RequireComponent");
    static FieldInfo* type_fields[3] = {
        require ? il2cpp::il2cpp_class_get_field_from_name(require, "m_Type0") : nullptr,
        require ? il2cpp::il2cpp_class_get_field_from_name(require, "m_Type1") : nullptr,
        require ? il2cpp::il2cpp_class_get_field_from_name(require, "m_Type2") : nullptr,
    };
    std::vector<Il2CppClass*> out;
    auto add = [&](Il2CppClass* req) {
        if (req && std::find(out.begin(), out.end(), req) == out.end()) out.push_back(req);
    };
    Il2CppClass* failed_at = nullptr;
    // dn2cpp: the bridge's filtered lookup, one class at a time up to Component.
    managed::AttrLookup result = managed::AttrLookup::ok;
    for (Il2CppClass* k = klass; require && k && k != managed::classes.component; k = il2cpp::il2cpp_class_get_parent(k)) {
        result = managed::for_each_class_attribute(k, require, [&](Il2CppObject* attr) {
            for (FieldInfo* f : type_fields) {
                if (!f) continue;
                Il2CppReflectionType* type = nullptr;
                il2cpp::il2cpp_field_get_value(attr, f, &type);
                if (type) add(il2cpp::il2cpp_class_from_system_type(type));
            }
        });
        if (result == managed::AttrLookup::unsupported) break;
        if (result == managed::AttrLookup::failed && !failed_at) failed_at = k;
    }
    // A dn2cpp build (it exports il2cpp_array_data_ptr) without the filtered lookup predates it: its
    // GetRequiredComponents has no invoker and answers null as if nothing were required. Fail, so it's
    // logged and not cached, rather than trust that.
    if (result == managed::AttrLookup::unsupported && require &&
        (il2cpp::il2cpp_array_data_ptr || engine_required_components(klass, add) == managed::AttrLookup::failed))
        failed_at = klass;
    if (failed_at) {
        std::lock_guard<std::mutex> lock(mu);
        if (failed.insert(klass).second)
            RWARN("player", "can't read the [RequireComponent] attributes of %s; AddComponent<%s> adds only the ones"
                  " it could read%s", managed::class_full_name(failed_at).c_str(), managed::class_full_name(klass).c_str(),
                  il2cpp::il2cpp_array_data_ptr && !il2cpp::radical_custom_attrs_of_type
                      ? " (this dn2cpp build predates radical_custom_attrs_of_type: rebuild it)" : "");
        return out;
    }
    std::lock_guard<std::mutex> lock(mu);
    if (cache.try_emplace(klass, out).second && !out.empty()) {
        std::string names;
        for (Il2CppClass* r : out) names += (names.empty() ? "" : ", ") + managed::class_full_name(r);
        RLOG("player", "%s requires %s", managed::class_full_name(klass).c_str(), names.c_str());
    }
    return out;
}

}  // namespace

Component* add_component(GameObject* go, Il2CppClass* klass) {
    if (!go || go->destroyed || !klass || !managed::is_subclass(klass, managed::classes.component)) return nullptr;
    // Like Unity, add each missing [RequireComponent] first, so Awake and Start find them. A requirement already being
    // added to the same GameObject further up this thread's stack is skipped, which ends a cycle of requirements; the
    // same class added to another GameObject (from an Awake, say) still gets its own requirements.
    static thread_local std::vector<std::pair<GameObject*, Il2CppClass*>> adding;
    const std::vector<Il2CppClass*> required = required_components(klass);
    if (!required.empty()) {
        adding.emplace_back(go, klass);
        for (Il2CppClass* req : required) {
            if (req == klass || get_component(go, req) ||
                std::find(adding.begin(), adding.end(), std::make_pair(go, req)) != adding.end())
                continue;
            if (il2cpp::il2cpp_class_is_abstract(req) || !managed::is_subclass(req, managed::classes.component)) {
                RLOG("player", "AddComponent<%s> on '%s': can't add the required %s", managed::class_full_name(klass).c_str(),
                     go->name.c_str(), managed::class_full_name(req).c_str());
                continue;
            }
            add_component(go, req);
            if (go->destroyed) break;
        }
        adding.pop_back();
        if (go->destroyed) return nullptr;
    }
    if (managed::is_subclass(klass, managed::classes.mono_behaviour)) {
        MonoBehaviour* mb = create_script(go, klass);
        awake_and_enable(mb);
        // Awake/OnEnable may destroy the new script (the duplicate-singleton pattern) or its GameObject: AddComponent
        // then returns null, like Instantiate does for a clone destroyed in Awake.
        return mb->destroyed || go->destroyed ? nullptr : mb;
    }
    Component* c = nullptr;
    if (klass == managed::classes.camera) {
        c = new Camera();
    } else if (klass == managed::classes.transform) {
        return go->transform();  // a GameObject has exactly one Transform
    } else if (managed::classes.rect_transform && klass == managed::classes.rect_transform) {
        if (auto* existing = dynamic_cast<RectTransform*>(go->transform())) return existing;
        auto* rt = new RectTransform();
        rt->managed_class = managed::classes.rect_transform;
        if (Transform* old = go->transform()) {
            rt->name = old->name;
            rt->local_position = old->local_position;
            rt->local_rotation = old->local_rotation;
            rt->local_scale = old->local_scale;
            rt->mark_transform_changed();
            if (Transform* p = old->parent) {
                auto it = std::find(p->children.begin(), p->children.end(), old);
                if (it != p->children.end()) *it = rt;
                rt->parent = p;
                old->parent = nullptr;
                bump_transform_reparent_generation();
            }
            rt->children = std::move(old->children);
            if (!rt->children.empty()) bump_transform_reparent_generation();
            for (Transform* ch : rt->children)
                if (ch) ch->parent = rt;
            rt->game_object = go;
            go->components[0] = rt;
            old->game_object = nullptr;
            rt->bump_subtree_structure();
            if (go->has_activity_observer(GameObject::kObserverUi) ||
                (rt->parent && rt->parent->game_object &&
                 rt->parent->game_object->has_activity_observer(GameObject::kObserverUi))) {
                notify_ui_structure_changed_for(go);
            }
            go->refresh_active_in_hierarchy(true);
            assets::replace_object(old, rt);
            remap_director_bindings(old->instance_id, rt->instance_id);
            retire_object(old);  // freed at the next safe point: callers may still hold `old`
        } else {
            rt->game_object = go;
            go->components.insert(go->components.begin(), rt);
            rt->bump_subtree_structure();
            go->refresh_active_in_hierarchy(true);
        }
        return rt;
    } else if (const ComponentFactoryEntry* entry = component_maker_for(klass); entry && entry->make) {
        c = entry->make();
        c->managed_class = klass;
        go->add_component(c);
        if (entry->added) entry->added(c);
        return c;
    } else {
        auto* p = new Placeholder();
        p->component = true;
        c = p;
        RLOG_ONCE_KEY("player", uint64_t(reinterpret_cast<uintptr_t>(klass)),
                      "AddComponent<%s> on '%s': placeholder native component (logged once per class)",
                      managed::class_full_name(klass).c_str(), go->name.c_str());
    }
    c->managed_class = klass;
    go->add_component(c);
    return c;
}

Component* get_component(GameObject* go, Il2CppClass* klass) {
    if (!go || !klass) return nullptr;
    for (Component* c : go->components)
        if (c->managed_class && managed::is_subclass(c->managed_class, klass)) return c;
    return nullptr;
}

Component* get_component_by_name(GameObject* go, const std::string& name) {
    if (!go || name.empty()) return nullptr;
    for (Component* c : go->components) {
        Il2CppClass* k = c->managed_class.load(std::memory_order_acquire);
        if (!k) continue;
        const char* simple = il2cpp::il2cpp_class_get_name(k);
        if ((simple && name == simple) || managed::class_full_name(k) == name) return c;
    }
    return nullptr;
}

namespace {

// GetComponent(s)InChildren without includeInactive: the GameObject it is called on is searched whatever its state
// (active or not, in the hierarchy or not), and below it the search goes into each child that is active itself
// (activeSelf) and stops at one that isn't, as Unity does: a script may fill a child's sprites while the GameObject it
// asks, or that one's parents, are off (Rubinite's TreeRootLine sets its parts' SpriteRenderers before it turns the
// line and its parts back on).
void collect_components_children(GameObject* go, Il2CppClass* klass, bool include_inactive, bool is_root,
                                 std::vector<Component*>& out) {
    if (!go) return;
    if (!is_root && !include_inactive && !go->active_self()) return;
    for (Component* c : go->components)
        if (c->managed_class && managed::is_subclass(c->managed_class, klass)) out.push_back(c);
    if (Transform* t = go->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object)
                collect_components_children(ch->game_object, klass, include_inactive, false, out);
    }
}

Component* find_component_children(GameObject* go, Il2CppClass* klass, bool include_inactive, bool is_root) {
    if (!go) return nullptr;
    if (!is_root && !include_inactive && !go->active_self()) return nullptr;
    for (Component* c : go->components)
        if (c->managed_class && managed::is_subclass(c->managed_class, klass)) return c;
    if (Transform* t = go->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object)
                if (Component* found = find_component_children(ch->game_object, klass, include_inactive, false))
                    return found;
    }
    return nullptr;
}

}  // namespace

Component* get_component_in_children(GameObject* go, Il2CppClass* klass, bool include_inactive) {
    if (!go || !klass) return nullptr;
    return find_component_children(go, klass, include_inactive, true);
}

Component* get_component_in_parent(GameObject* go, Il2CppClass* klass, bool include_inactive) {
    if (!go || !klass) return nullptr;
    for (Transform* t = go->transform(); t; t = t->parent) {
        GameObject* cur = t->game_object;
        if (!cur) continue;
        if (cur != go && !include_inactive && !active_in_hierarchy(cur)) continue;
        if (Component* c = get_component(cur, klass)) return c;
    }
    return nullptr;
}

void get_components(GameObject* go, Il2CppClass* klass, bool recursive, bool include_inactive, bool reverse,
                    std::vector<Component*>& out) {
    if (!go || !klass) return;
    if (!recursive) {
        for (Component* c : go->components)
            if (c->managed_class && managed::is_subclass(c->managed_class, klass)) out.push_back(c);
        return;
    }
    if (!reverse) {
        collect_components_children(go, klass, include_inactive, true, out);
    } else {
        for (Transform* t = go->transform(); t; t = t->parent) {
            GameObject* cur = t->game_object;
            if (!cur) continue;
            if (cur != go && !include_inactive && !active_in_hierarchy(cur)) continue;
            for (Component* c : cur->components)
                if (c->managed_class && managed::is_subclass(c->managed_class, klass)) out.push_back(c);
        }
    }
}

namespace {

struct GoEntry {
    GameObject* go = nullptr;
    int32_t id = 0;
};

struct MbEntry {
    MonoBehaviour* mb = nullptr;
    int32_t id = 0;
};

struct DirectorEntry {
    PlayableDirector* pd = nullptr;
    int32_t id = 0;
};

// Re-entrant main-thread scratch buffers for SetActive / SetParent so steady-state calls allocate zero heap memory
// even across nested Awake/OnEnable/OnDisable re-entry.
struct HierarchyActivityScratch {
    std::vector<GoEntry> tree;
    std::vector<MbEntry> mbs;
    std::vector<particles::ParticleSystem*> particle_systems;
    std::vector<DirectorEntry> directors;

    void clear() {
        tree.clear();
        mbs.clear();
        particle_systems.clear();
        directors.clear();
    }
};

constexpr size_t kMaxPooledActivityScratch = 8;

std::vector<std::unique_ptr<HierarchyActivityScratch>>& activity_scratch_pool() {
    static std::vector<std::unique_ptr<HierarchyActivityScratch>> pool;
    return pool;
}

struct ActivityScratchScope {
    std::unique_ptr<HierarchyActivityScratch> scratch;
    ActivityScratchScope() {
        auto& pool = activity_scratch_pool();
        if (!pool.empty()) {
            scratch = std::move(pool.back());
            pool.pop_back();
            scratch->clear();
        } else {
            scratch = std::make_unique<HierarchyActivityScratch>();
        }
    }
    ~ActivityScratchScope() {
        scratch->clear();
        auto& pool = activity_scratch_pool();
        if (pool.size() < kMaxPooledActivityScratch) pool.push_back(std::move(scratch));
    }
};

// Walks `root` and active-self descendants; when `walk_inactive_for_directors` or
// `walk_inactive_for_unreconciled_ps` is true, also visits inactive branches in exact DFS order so
// PlayableDirector ordering/resets and first-time ParticleSystem sub-emitter classification match main.
void collect_active_changing_hierarchy(GameObject* node, bool in_active_branch, bool activating,
                                       bool walk_inactive_for_unreconciled_ps, bool walk_inactive_for_directors,
                                       HierarchyActivityScratch& sc, bool& has_physics2d, bool& has_directors) {
    if (!node) return;
    if (in_active_branch) {
        sc.tree.push_back({node, node->instance_id});
        for (Component* c : node->components) {
            if (!c || c->destroyed) continue;
            const ClassID cid = c->class_id;
            if (cid == ClassID::MonoBehaviour) {
                auto* mb = static_cast<MonoBehaviour*>(c);
                if (activating) {
                    if (!mb->destroying) sc.mbs.push_back({mb, mb->instance_id});
                } else if (mb->enabled_active || mb->has_coroutines) {
                    sc.mbs.push_back({mb, mb->instance_id});
                }
            } else if (cid == ClassID::ParticleSystem) {
                sc.particle_systems.push_back(static_cast<particles::ParticleSystem*>(c));
            } else if (cid == ClassID::AudioSource) {
                // Play On Awake: an enabled source with it wakes with its GameObject (queued only, played after the
                // frame's scripts: audio::update_frame).
                if (activating) audio::note_awake(static_cast<audio::AudioSourceComponent*>(c));
            } else if (cid == ClassID::PlayableDirector) {
                has_directors = true;
            } else if (cid == ClassID::Rigidbody2D || class_is_collider2d_base(cid)) {
                has_physics2d = true;
            }
        }
    } else {
        if (walk_inactive_for_directors) sc.tree.push_back({node, node->instance_id});
        for (Component* c : node->components) {
            if (!c || c->destroyed) continue;
            if (walk_inactive_for_unreconciled_ps && c->class_id == ClassID::ParticleSystem) {
                auto* ps = static_cast<particles::ParticleSystem*>(c);
                if (!ps->reconciled) sc.particle_systems.push_back(ps);
            } else if (walk_inactive_for_directors && c->class_id == ClassID::PlayableDirector) {
                has_directors = true;
            }
        }
    }
    if (Transform* t = node->transform()) {
        for (Transform* ch : t->children) {
            if (!ch || !ch->game_object) continue;
            const bool child_active = in_active_branch && ch->game_object->active_self();
            if (!child_active && !walk_inactive_for_unreconciled_ps && !walk_inactive_for_directors) continue;
            collect_active_changing_hierarchy(ch->game_object, child_active, activating,
                                              walk_inactive_for_unreconciled_ps, walk_inactive_for_directors, sc,
                                              has_physics2d, has_directors);
        }
    }
}

// True when any PlayableDirector sits under an inactive descendant branch of `root`. Scenes have only a
// handful of PlayableDirectors, so this check is O(1) for leaf GameObjects and avoids walking inactive
// subtrees whenever no inactive-branch directors exist.
bool has_inactive_subtree_director(GameObject* root) {
    Transform* root_t = root ? root->transform() : nullptr;
    if (!root_t || root_t->children.empty()) return false;
    static ClassCache<PlayableDirector> director_cache{ClassID::PlayableDirector};
    const auto dirs = director_cache.get();
    if (!dirs || dirs->empty()) return false;
    for (PlayableDirector* pd : *dirs) {
        if (!pd || pd->destroying || !pd->game_object || pd->game_object->destroying) continue;
        GameObject* dg = pd->game_object;
        if (dg == root) continue;
        Transform* dt = dg->transform();
        if (!dt || !dt->is_child_of(root_t)) continue;
        for (Transform* p = dt; p && p != root_t; p = p->parent) {
            if (!p->game_object || !p->game_object->active_self()) return true;
        }
    }
    return false;
}

void sort_mbs_execution_order(std::vector<MbEntry>& mbs) {
    const size_t n = mbs.size();
    if (n <= 1) return;
    bool sorted = true;
    for (size_t i = 1; i < n; i++) {
        if (activation_order_less(mbs[i].mb, mbs[i - 1].mb)) {
            sorted = false;
            break;
        }
    }
    if (sorted) return;
    if (n <= 16) {
        // In-place stable insertion sort avoids std::stable_sort's temporary heap buffer.
        for (size_t i = 1; i < n; i++) {
            const MbEntry key = mbs[i];
            size_t j = i;
            while (j > 0 && activation_order_less(key.mb, mbs[j - 1].mb)) {
                mbs[j] = mbs[j - 1];
                --j;
            }
            mbs[j] = key;
        }
        return;
    }
    std::stable_sort(mbs.begin(), mbs.end(),
                     [](const MbEntry& a, const MbEntry& b) { return activation_order_less(a.mb, b.mb); });
}

void reset_inactive_directors_in_subtree(GameObject* root);

void dispatch_hierarchy_transition(GameObject* root, int32_t root_id, bool activating, HierarchyActivityScratch& sc,
                                   bool has_directors) {
    // Particle systems play on activation (Play On Awake) and stop and clear on deactivation, before scripts'
    // OnEnable and OnDisable see them.
    for (particles::ParticleSystem* ps : sc.particle_systems) {
        if (ps && !ps->is_destroyed()) particles::reconcile(ps);
    }
    const uint64_t director_gen_before = class_generation(ClassID::PlayableDirector);
    const uint64_t epoch0 = graveyard_flush_epoch();

    if (activating) {
        // Activation pass: scripts that transitioned inactive -> active, in execution order.
        if (!sc.mbs.empty()) {
            sort_mbs_execution_order(sc.mbs);
            for (const MbEntry& e : sc.mbs) {
                if (MonoBehaviour* mb = resolve_mb_fast(e.mb, e.id, epoch0)) awake_and_enable(mb);
            }
        }
    } else {
        // Deactivation pass: scripts that transitioned active -> inactive, re-checking activeInHierarchy per component.
        for (const MbEntry& e : sc.mbs) {
            MonoBehaviour* mb = resolve_mb_fast(e.mb, e.id, epoch0);
            if (!mb || mb->destroying || !mb->game_object || active_in_hierarchy(mb->game_object)) continue;
            stop_all_coroutines(mb);
            send_disable(mb);
        }
    }

    // PlayableDirector activation/deactivation transitions over the original collected GameObject set,
    // resolving each object's directors when its turn comes (handles reparenting and add/remove during OnEnable).
    const bool director_gen_changed = class_generation(ClassID::PlayableDirector) != director_gen_before;
    if (has_directors || director_gen_changed) {
        for (const GoEntry& ge : sc.tree) {
            GameObject* g = resolve_go_fast(ge.go, ge.id, epoch0);
            if (!g || g->destroying) continue;
            const bool now_active = active_in_hierarchy(g);
            sc.directors.clear();
            for (Component* c : g->components) {
                if (c && !c->destroyed && c->class_id == ClassID::PlayableDirector) {
                    auto* pd = static_cast<PlayableDirector*>(c);
                    sc.directors.push_back({pd, pd->instance_id});
                }
            }
            for (const DirectorEntry& de : sc.directors) {
                PlayableDirector* pd = resolve_director_fast(de.pd, de.id, epoch0);
                if (!pd || pd->destroying || !pd->game_object) continue;
                if (now_active && active_in_hierarchy(pd->game_object)) {
                    if (pd->enabled && pd->initial_state == 1 && pd->play_state == 0 && !pd->started_initial) {
                        pd->started_initial = true;
                        director_play(pd);
                    }
                } else if (!now_active && !active_in_hierarchy(pd->game_object)) {
                    pd->play_state = 0;
                    pd->graph_active = false;
                    pd->started_initial = false;
                }
            }
        }
        // If callbacks added a director on an inactive descendant that wasn't in sc.tree, clear it too.
        if (director_gen_changed) {
            if (GameObject* g_root = resolve_go_fast(root, root_id, epoch0)) reset_inactive_directors_in_subtree(g_root);
        }
    }
}

void reconcile_particles_in_subtree(GameObject* node) {
    if (!node || node->is_destroyed()) return;
    for (size_t i = 0; i < node->components.size(); i++) {
        Component* c = node->components[i];
        if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystem)
            particles::reconcile(static_cast<particles::ParticleSystem*>(c));
    }
    if (Transform* t = node->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object) reconcile_particles_in_subtree(ch->game_object);
    }
}

void reset_inactive_directors_in_subtree(GameObject* root) {
    static ClassCache<PlayableDirector> director_cache{ClassID::PlayableDirector};
    const auto dirs = director_cache.get();
    if (!dirs || dirs->empty()) return;
    Transform* root_t = root ? root->transform() : nullptr;
    if (!root_t) return;
    for (PlayableDirector* pd : *dirs) {
        if (!pd || pd->destroying || !pd->game_object) continue;
        if (pd->play_state == 0 && !pd->graph_active && !pd->started_initial) continue;
        Transform* dt = pd->game_object->transform();
        if (!dt) continue;
        if ((dt == root_t || dt->is_child_of(root_t)) && !active_in_hierarchy(pd->game_object)) {
            pd->play_state = 0;
            pd->graph_active = false;
            pd->started_initial = false;
        }
    }
}

}  // namespace

void set_active(GameObject* go, bool active) {
    if (!go || go->active_self() == active || go->destroying) return;
    if (go->persistent_asset) {
        go->set_active_self(active);
        return;
    }
    // If an ancestor is inactive, toggling activeSelf changes no object's activeInHierarchy.
    if (Transform* t = go->transform(); t && t->parent && t->parent->game_object &&
        !active_in_hierarchy(t->parent->game_object)) {
        go->set_active_self(active);
        reset_inactive_directors_in_subtree(go);
        return;
    }
    ActivityScratchScope scratch_scope;
    HierarchyActivityScratch& sc = *scratch_scope.scratch;
    bool has_physics2d = false;
    bool has_directors = false;
    collect_active_changing_hierarchy(go, true, active, particles::has_unreconciled(),
                                      has_inactive_subtree_director(go), sc, has_physics2d, has_directors);
    if (has_physics2d) physics2d::mark_dirty(go);
    const int32_t root_id = go->instance_id;
    go->set_active_self(active);
    // Its colliders' contacts end now, their Exits before the scripts' OnDisable (Unity: in component order).
    if (has_physics2d && !active) {
        physics2d::colliders_leaving(go, false);
        if (!live_game_object(root_id)) return;
    }
    dispatch_hierarchy_transition(go, root_id, active, sc, has_directors);
}

void set_parent(Transform* t, Transform* new_parent, bool world_position_stays) {
    if (!t || new_parent == t || t->parent == new_parent) return;
    if (new_parent && new_parent->is_child_of(t)) return;
    GameObject* go = t->game_object;
    physics2d::mark_dirty(go);
    if (!go || go->persistent_asset || go->destroying) {
        t->set_parent(new_parent, world_position_stays);
        return;
    }
    const bool old_parent_active = !t->parent || !t->parent->game_object || active_in_hierarchy(t->parent->game_object);
    const bool new_parent_active = !new_parent || !new_parent->game_object || active_in_hierarchy(new_parent->game_object);
    const bool activity_may_change = go->active_self() && (old_parent_active != new_parent_active);
    const int32_t root_id = go->instance_id;
    const uint64_t epoch0 = graveyard_flush_epoch();
    auto* rt = dynamic_cast<RectTransform*>(t);
    const Rect rect_before = rt ? rt->rect() : Rect{0, 0, 0, 0};
    if (activity_may_change) {
        ActivityScratchScope scratch_scope;
        HierarchyActivityScratch& sc = *scratch_scope.scratch;
        bool has_physics2d = false;
        bool has_directors = false;
        collect_active_changing_hierarchy(go, true, new_parent_active, particles::has_unreconciled(),
                                          has_inactive_subtree_director(go), sc, has_physics2d, has_directors);
        t->set_parent(new_parent, world_position_stays);
        if (has_physics2d && !new_parent_active) physics2d::colliders_leaving(go, false);
        dispatch_hierarchy_transition(go, root_id, new_parent_active, sc, has_directors);
    } else {
        t->set_parent(new_parent, world_position_stays);
        // Even when activeInHierarchy did not change (e.g. fresh Instantiate then SetParent onto an
        // active parent), unreconciled ParticleSystems must reconcile here so Play On Awake draws
        // seeds from next_auto_seed() in the same order as main.
        if (particles::has_unreconciled()) reconcile_particles_in_subtree(go);
        reset_inactive_directors_in_subtree(go);
    }
    // A new parent can change a stretched RectTransform's size: OnRectTransformDimensionsChange, as from a setter.
    if (rt && !rt->is_destroyed()) render::rect_transform_resized(rt, rect_before);
    // uGUI's Selectable recomputes its CanvasGroups here, Graphic and LayoutGroup re-dirty themselves.
    if (GameObject* moved = resolve_go_fast(go, root_id, epoch0)) send_hierarchy_message(moved, "OnTransformParentChanged");
}

void set_behaviour_enabled(Behaviour* b, bool enabled) {
    if (!b || b->enabled == enabled) return;
    b->enabled = enabled;
    physics2d::behaviour_enabled_changed(b);
    anim::behaviour_enabled_changed(b);
    if (b->class_id == ClassID::Canvas) render::sync_canvas_enable_order(static_cast<render::Canvas*>(b));
    if (b->class_id == ClassID::AudioSource && enabled && b->game_object && active_in_hierarchy(b->game_object))
        audio::note_awake(static_cast<audio::AudioSourceComponent*>(b));
    // Selectables read their parent groups' enabled state (CanvasGroup.OnEnable/OnDisable notify them).
    if (b->class_id == ClassID::CanvasGroup && b->game_object && !b->persistent_asset)
        send_hierarchy_message(b->game_object, "OnCanvasGroupChanged");
    if (b->class_id != ClassID::MonoBehaviour || b->persistent_asset) return;
    auto* mb = static_cast<MonoBehaviour*>(b);
    if (!mb->game_object || mb->game_object->persistent_asset) return;
    if (enabled) {
        if (active_in_hierarchy(mb->game_object)) awake_and_enable(mb);
    } else {
        send_disable(mb);
    }
}

Object* instantiate(Object* original, Transform* parent, bool world_position_stays, const Vector3* pos,
                    const Quaternion* rot) {
    // Constructors and ISerializationCallbackReceiver run below and may destroy sources, clones or
    // the parent. Their memory stays valid until the next safe point (core/object.h), so every
    // pointer here is checked with `destroyed` after a callback rather than dereferenced blindly.
    if (!original || original->destroyed) return nullptr;
    if (parent && parent->destroyed) parent = nullptr;
    // frames.tsv's instantiated column, and the profile's counter (its total takes in the clones' Awake and OnEnable).
    frame_counts::add(frame_counts::Instantiated);
    static profile::Counter* const c_instantiate = profile::counter("player: Instantiate");
    profile::Scope timed(profile::enabled() ? c_instantiate : nullptr);
    GameObject* root_go = nullptr;
    if (original->class_id == ClassID::GameObject) {
        root_go = static_cast<GameObject*>(original);
    } else if (auto* comp = dynamic_cast<Component*>(original); comp && comp->game_object) {
        root_go = comp->game_object;
    }

    // Single non-GameObject clone (e.g. ScriptableObject asset).
    if (!root_go) {
        if (original->class_id == ClassID::MonoBehaviour) {
            auto* src_mb = static_cast<MonoBehaviour*>(original);
            Il2CppClass* klass = src_mb->managed_class.load(std::memory_order_acquire);
            if (!klass) return nullptr;
            auto* dst_mb = new MonoBehaviour();
            dst_mb->name = src_mb->name + "(Clone)";
            dst_mb->enabled = src_mb->enabled;
            dst_mb->execution_order = src_mb->execution_order;
            Il2CppObject* dst_obj = il2cpp::il2cpp_object_new(klass);
            managed::bind_wrapper(dst_mb, dst_obj);
            if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0))
                managed::invoke(ctor, dst_obj, nullptr, (managed::class_full_name(klass) + "..ctor").c_str());
            if (Il2CppObject* src_obj = !src_mb->destroyed ? managed::bound_wrapper(src_mb) : nullptr;
                src_obj && !dst_mb->destroyed) {
                assets::ObjectRemap remap;
                remap.scene_objects_only = false;
                remap.insert(original, dst_mb);
                assets::clone_managed_fields(src_obj, dst_obj, klass, remap);
            }
            return dst_mb->destroyed ? nullptr : dst_mb;
        }
        RWARN("objects", "Instantiate(%s '%s'): non-GameObject clone not implemented", class_id_name(original->class_id),
              original->name.c_str());
        return nullptr;
    }

    // Capture the source root's world pose before script constructors run in Pass 1: if the original is a scene child,
    // Instantiate(orig) (no parent) and Instantiate(orig, parent, worldPositionStays=true) keep its world pose.
    bool src_has_parent = false;
    Vector3 src_world_pos{};
    Quaternion src_world_rot{0.0f, 0.0f, 0.0f, 1.0f};
    Vector3 src_world_scale{1.0f, 1.0f, 1.0f};
    if (Transform* src_root_t = root_go->transform(); src_root_t && src_root_t->parent) {
        src_has_parent = true;
        src_world_pos = src_root_t->position();
        src_world_rot = src_root_t->rotation();
        src_world_scale = src_root_t->lossy_scale();
    }

    // Pass 1: collect original hierarchy and create cloned GameObjects + Components.
    std::vector<GameObject*> orig_gos;
    collect_hierarchy(root_go, orig_gos);
    assets::ObjectRemap clone_map;
    clone_map.scene_objects_only = true;
    clone_map.reserve(orig_gos.size() * 4);
    std::vector<std::pair<MonoBehaviour*, MonoBehaviour*>> mb_pairs;
    mb_pairs.reserve(orig_gos.size());

    int32_t target_scene = (parent && parent->game_object) ? parent->game_object->scene_handle : g_active_scene_handle;
    std::vector<Component*> src_components;
    for (size_t gi = 0; gi < orig_gos.size(); gi++) {
        GameObject* src_go = orig_gos[gi];
        auto* dst_go = new GameObject();
        dst_go->name = gi == 0 ? (src_go->name + "(Clone)") : src_go->name;
        dst_go->layer = src_go->layer;
        dst_go->tag_id = src_go->tag_id;
        dst_go->set_active_self(src_go->active_self());
        dst_go->scene_handle = target_scene;
        dst_go->hide_flags = src_go->hide_flags;
        dst_go->managed_class = src_go->managed_class.load(std::memory_order_acquire);
        clone_map.insert(src_go, dst_go);

        // Reuse one scratch copy: script constructors below may add or destroy components of the source.
        src_components.assign(src_go->components.begin(), src_go->components.end());
        if (!src_components.empty()) dst_go->components.reserve(src_components.size());
        for (Component* src_c : src_components) {
            if (!src_c || src_c->destroyed) continue;
            Component* dst_c = nullptr;
            Il2CppClass* klass = src_c->managed_class.load(std::memory_order_acquire);
            switch (src_c->class_id) {
                case ClassID::RectTransform: {
                    auto* srt = static_cast<RectTransform*>(src_c);
                    auto* drt = new RectTransform();
                    drt->local_position = srt->local_position;
                    drt->local_rotation = srt->local_rotation;
                    drt->local_scale = srt->local_scale;
                    drt->anchor_min = srt->anchor_min;
                    drt->anchor_max = srt->anchor_max;
                    drt->anchored_position = srt->anchored_position;
                    drt->size_delta = srt->size_delta;
                    drt->pivot = srt->pivot;
                    dst_c = drt;
                    break;
                }
                case ClassID::Transform: {
                    auto* st = static_cast<Transform*>(src_c);
                    auto* dt = new Transform();
                    dt->local_position = st->local_position;
                    dt->local_rotation = st->local_rotation;
                    dt->local_scale = st->local_scale;
                    dst_c = dt;
                    break;
                }
                case ClassID::Camera: {
                    auto* sc = static_cast<Camera*>(src_c);
                    auto* dc = new Camera();
                    dc->enabled = sc->enabled;
                    dc->depth = sc->depth;
                    dc->orthographic_size = sc->orthographic_size;
                    dc->orthographic = sc->orthographic;
                    dc->near_clip = sc->near_clip;
                    dc->far_clip = sc->far_clip;
                    dc->clear_flags = sc->clear_flags;
                    dc->culling_mask = sc->culling_mask;
                    dc->allow_hdr = sc->allow_hdr;
                    dc->field_of_view = sc->field_of_view;
                    dc->aspect = sc->aspect;
                    dc->use_physical_properties = sc->use_physical_properties;
                    dc->lens_shift = sc->lens_shift;
                    dc->background = sc->background;
                    dc->rect = sc->rect;
                    dc->target_texture = sc->target_texture;
                    dst_c = dc;
                    break;
                }
                case ClassID::AudioListener: {
                    auto* sb = static_cast<Behaviour*>(src_c);
                    auto* db = new Behaviour(ClassID::AudioListener);
                    db->enabled = sb->enabled;
                    dst_c = db;
                    break;
                }
                case ClassID::Animator: {
                    auto* sa = static_cast<Animator*>(src_c);
                    auto* da = new Animator();
                    da->enabled = sa->enabled;
                    da->controller = sa->controller;
                    da->avatar_id = sa->avatar_id;
                    da->culling_mode = sa->culling_mode;
                    da->update_mode = sa->update_mode;
                    da->speed = sa->speed;
                    da->apply_root_motion = sa->apply_root_motion;
                    da->keep_state_on_disable = sa->keep_state_on_disable;
                    da->write_defaults_on_disable = sa->write_defaults_on_disable;
                    da->fire_events = sa->fire_events;
                    da->log_warnings = sa->log_warnings;
                    da->ensure_initialized();
                    dst_c = da;
                    break;
                }
                case ClassID::PlayableDirector: {
                    auto* spd = static_cast<PlayableDirector*>(src_c);
                    auto* dpd = new PlayableDirector();
                    dpd->enabled = spd->enabled;
                    dpd->playable_asset_id = spd->playable_asset_id;
                    dpd->initial_state = spd->initial_state;
                    dpd->wrap_mode = spd->wrap_mode;
                    dpd->update_mode = spd->update_mode;
                    dpd->initial_time = spd->initial_time;
                    dpd->time = spd->initial_time;
                    dpd->scene_bindings = spd->scene_bindings;
                    dpd->exposed_references = spd->exposed_references;
                    dst_c = dpd;
                    break;
                }
                case ClassID::MonoBehaviour: {
                    auto* smb = static_cast<MonoBehaviour*>(src_c);
                    auto* dmb = new MonoBehaviour();
                    dmb->enabled = smb->enabled;
                    dmb->execution_order = smb->execution_order;
                    dst_c = dmb;
                    if (klass) {
                        Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
                        managed::bind_wrapper(dmb, obj);
                        const Messages& m = messages_of(klass);
                        if (m.default_ctor) {
                            const char* what = report::message_slot_name(m.ctor_slot);
                            icalls::PhaseScope phase_guard(what, std::strlen(what));
                            report::note_message_begin(m.ctor_slot);
                            bool ok = managed::invoke(m.default_ctor, obj, nullptr, what);
                            report::note_message(m.ctor_slot, ok);
                        }
                    }
                    mb_pairs.push_back({smb, dmb});
                    break;
                }
                case ClassID::Placeholder: {
                    auto* sp = static_cast<Placeholder*>(src_c);
                    auto* dp = new Placeholder();
                    dp->component = sp->component;
                    dp->enabled = sp->enabled;  // a Behaviour keeps its enabled state, as in Unity's Instantiate
                    dp->serialized_class_id = sp->serialized_class_id;
                    dst_c = dp;
                    break;
                }
                default: {
                    if (const ComponentFactoryEntry* entry = component_maker_for(klass)) {
                        if (entry->clone) dst_c = entry->clone(src_c);
                        else if (entry->make) dst_c = entry->make();
                    }
                    if (!dst_c) {
                        auto* dp = new Placeholder();
                        dp->component = true;
                        dst_c = dp;
                    }
                    break;
                }
            }
            if (klass && !dst_c->managed_class.load(std::memory_order_acquire)) dst_c->managed_class = klass;
            dst_go->add_component(dst_c, false);
            clone_map.insert(src_c, dst_c);
        }
    }

    // Pass 2: link internal Transform hierarchy and apply requested parent / pose on the root.
    for (GameObject* src_go : orig_gos) {
        Transform* src_t = src_go->destroyed ? nullptr : src_go->transform();
        if (!src_t) continue;
        auto* dst_t = static_cast<Transform*>(clone_map.find_or_null(src_t));
        if (!dst_t) continue;
        if (!src_t->children.empty()) dst_t->children.reserve(src_t->children.size());
        for (Transform* src_ch : src_t->children) {
            auto* dst_ch = static_cast<Transform*>(clone_map.find_or_null(src_ch));
            if (!dst_ch) continue;
            dst_ch->parent = dst_t;
            dst_t->children.push_back(dst_ch);
        }
        if (!dst_t->children.empty()) bump_transform_reparent_generation();
    }

    auto* new_root_go = static_cast<GameObject*>(clone_map.find_or_null(root_go));
    if (parent && parent->destroyed) parent = nullptr;
    if (Transform* new_root_t = new_root_go->destroyed ? nullptr : new_root_go->transform()) {
        if (parent) {
            if (pos && rot) {
                new_root_t->parent = parent;
                parent->children.push_back(new_root_t);
                parent->bump_subtree_structure();
                bump_transform_reparent_generation();
                if (parent->game_object && parent->game_object->has_activity_observer(GameObject::kObserverUi))
                    notify_ui_structure_changed_for(parent->game_object);
                new_root_t->set_position(*pos);
                new_root_t->set_rotation(*rot);
            } else {
                if (world_position_stays && src_has_parent) {
                    new_root_t->set_local_position(src_world_pos);
                    new_root_t->local_rotation = src_world_rot;
                    new_root_t->local_scale = src_world_scale;
                    new_root_t->mark_transform_changed();
                }
                new_root_t->set_parent(parent, world_position_stays);
            }
        } else if (pos && rot) {
            new_root_t->set_local_position(*pos);
            new_root_t->local_rotation = *rot;
            new_root_t->mark_transform_changed();
        } else if (src_has_parent) {
            new_root_t->set_local_position(src_world_pos);
            new_root_t->local_rotation = src_world_rot;
            new_root_t->local_scale = src_world_scale;
            new_root_t->mark_transform_changed();
        }
    }
    if (!new_root_go->destroyed) new_root_go->refresh_active_in_hierarchy(true);

    // Pass 3: deep-clone managed fields of all MonoBehaviours with internal PPtr remapping.
    // OnBeforeSerialize of one source may destroy a later source or clone: those are skipped.
    for (const auto& [src_mb, dst_mb] : mb_pairs) {
        if (src_mb->destroyed || dst_mb->destroyed) continue;
        Il2CppClass* klass = src_mb->managed_class.load(std::memory_order_acquire);
        Il2CppObject* src_obj = managed::bound_wrapper(src_mb);
        Il2CppObject* dst_obj = managed::bound_wrapper(dst_mb);
        if (klass && src_obj && dst_obj) assets::clone_managed_fields(src_obj, dst_obj, klass, clone_map);
    }
    // Remap internal PlayableDirector bindings and ParticleSystem references (instance ids) inside the cloned subtree
    // directly through find_object() + clone_map (avoids building an O(N) instance_id hash map for the whole prefab).
    auto remap_instance_id = [](int32_t id, void* ctx) -> int32_t {
        if (!id) return 0;
        const auto& map = *static_cast<const assets::ObjectRemap*>(ctx);
        if (Object* src = find_object(id)) {
            if (Object* dst = map.find_or_null(src)) return dst->instance_id;
        }
        return id;
    };
    for (GameObject* src_go : orig_gos) {
        auto* dst_go = static_cast<GameObject*>(clone_map.find_or_null(src_go));
        if (!dst_go || dst_go->destroyed) continue;
        for (Component* c : dst_go->components) {
            if (c->class_id == ClassID::ParticleSystem) {
                particles::remap_references(static_cast<particles::ParticleSystem*>(c), remap_instance_id, &clone_map);
                continue;
            }
            if (c->class_id == ClassID::SpringJoint2D) {
                auto* j = static_cast<physics2d::Joint2D*>(c);
                j->connected_body_id = remap_instance_id(j->connected_body_id, &clone_map);
                j->changed();
                continue;
            }
            if (c->class_id != ClassID::PlayableDirector) continue;
            auto* dpd = static_cast<PlayableDirector*>(c);
            for (auto& b : dpd->scene_bindings) {
                b.key_id = remap_instance_id(b.key_id, &clone_map);
                b.value_id = remap_instance_id(b.value_id, &clone_map);
            }
            for (auto& e : dpd->exposed_references)
                e.value_id = remap_instance_id(e.value_id, &clone_map);
        }
    }

    // Pass 4: Awake and OnEnable active clones synchronously, in activation order (the clones are made at run time:
    // depth first, as made).
    std::vector<MonoBehaviour*> to_wake;
    to_wake.reserve(mb_pairs.size());
    for (const auto& [_, dst_mb] : mb_pairs) to_wake.push_back(dst_mb);
    std::stable_sort(to_wake.begin(), to_wake.end(), activation_order_less);
    std::vector<int32_t> wake_ids;
    wake_ids.reserve(to_wake.size());
    for (MonoBehaviour* mb : to_wake) wake_ids.push_back(mb->instance_id);

    Object* mapped_ret = clone_map.find_or_null(original);
    Object* ret = mapped_ret ? mapped_ret : new_root_go;
    const int32_t ret_id = ret && !ret->destroyed ? ret->instance_id : 0;

    for (int32_t id : wake_ids) {
        if (MonoBehaviour* mb = live_mono_behaviour(id)) awake_and_enable(mb);
    }

    return ret_id ? find_object(ret_id) : nullptr;
}

void destroy(Object* obj, float delay) {
    if (!obj || obj->persistent_asset || obj->destroying) return;
    const bool timed = delay > 0.0f;
    // A plain Destroy is due at its next destroy point, whatever the time (a step's fixedTime is behind the frame's).
    const double when = timed ? script_time() + double(delay) : -std::numeric_limits<double>::infinity();
    const int32_t id = obj->instance_id;
    g_pending_destroys.push_back({id, when, ++g_destroy_seq, timed});
    if (timed) return;
    disable_scripts_for_destroy(obj, false);
    // Its colliders leave the world now, their contacts' Exits after the scripts' OnDisable (destroy_immediate does the
    // rest at the destroy point).
    if (Object* o = find_object(id); o && !o->destroying) physics2d::colliders_leaving(o, true);
}

namespace {

// Logical destruction: the object leaves the registry, its scene and its component list now and
// its memory goes to the graveyard (core/object.h), freed at the next safe point.
void retire(Object* o) {
    if (!o || o->destroyed) return;
    assets::forget_object(o);
    retire_object(o);
}

// OnDisable then OnDestroy for one script, stopping its coroutines and invokes first. OnDestroy is
// sent even when a nested destroy (from OnDisable) already took the script: send_destroy sends it once.
void disable_and_destroy_script(MonoBehaviour* mb) {
    if (!mb || mb->destroyed) return;
    stop_all_coroutines(mb);
    cancel_invoke(mb);
    send_disable(mb);
    send_destroy(mb);
}

}  // namespace

void destroy_immediate(Object* obj) {
    if (!obj || obj->persistent_asset || obj->destroying || obj->destroyed) return;
    // Its colliders leave the world first, and their contacts' Exits reach the scripts on both sides before anything
    // is disabled (Unity, conformance probe physics2d-exit). A handler may destroy it meanwhile.
    if (obj->class_id == ClassID::GameObject || class_is_collider2d_base(obj->class_id)) {
        physics2d::colliders_leaving(obj, true);
        if (obj->destroying || obj->destroyed) return;
    }
    if (obj->class_id == ClassID::GameObject) {
        auto* root = static_cast<GameObject*>(obj);
        std::vector<GameObject*> tree;
        collect_hierarchy(root, tree);
        std::vector<int32_t> tree_ids;
        std::vector<MonoBehaviour*> scripts_in_tree;
        tree_ids.reserve(tree.size());
        // Mark the whole subtree destroying BEFORE any callback runs so re-entrant DestroyImmediate
        // on self, parent, or siblings is a safe no-op and never invalidates iteration. Scripts an
        // outer destroy already marked (its OnDisable destroyed this GameObject) still get their
        // OnDestroy here, once. Raw pointers stay valid: nothing is freed before a safe point.
        for (GameObject* g : tree) {
            if (!g || g->destroying) continue;
            g->destroying = true;
            if (Transform* tr = g->transform()) tr->bump_subtree_structure();
            tree_ids.push_back(g->instance_id);
            for (Component* c : g->components) {
                if (!c || c->destroyed) continue;
                c->destroying = true;
                if (c->class_id == ClassID::MonoBehaviour) scripts_in_tree.push_back(static_cast<MonoBehaviour*>(c));
            }
        }
        for (MonoBehaviour* mb : scripts_in_tree) {
            if (mb->destroyed) continue;
            stop_all_coroutines(mb);
            cancel_invoke(mb);
            send_disable(mb);
        }
        // A visible renderer in the tree turns invisible: OnBecameInvisible to its (now disabled) scripts.
        for (int32_t id : tree_ids)
            if (GameObject* g = live_game_object(id)) render::visibility_game_object_off(g);
        for (MonoBehaviour* mb : scripts_in_tree) send_destroy(mb);
        // Directors' graphs go with them: their post-playback actions run (targets in this tree are skipped).
        for (int32_t id : tree_ids)
            if (GameObject* g = live_game_object(id))
                for (Component* c : std::vector<Component*>(g->components))
                    if (c && !c->destroyed && c->class_id == ClassID::PlayableDirector)
                        director_destroyed(static_cast<PlayableDirector*>(c));
        // Retire components and GameObjects bottom-up.
        for (auto it = tree_ids.rbegin(); it != tree_ids.rend(); ++it) {
            GameObject* g = live_game_object(*it);
            if (!g) continue;
            std::vector<Component*> comps = g->components;
            for (Component* c : comps) {
                if (!c || c->destroyed) continue;
                if (c->class_id == ClassID::MonoBehaviour) send_destroy(static_cast<MonoBehaviour*>(c));
                retire(c);
            }
            retire(g);
        }
        return;
    }
    if (auto* c = dynamic_cast<Component*>(obj)) {
        c->destroying = true;
        if (c->game_object) {
            if (Transform* tr = c->game_object->transform()) tr->bump_subtree_structure();
        }
        if (c->class_id == ClassID::MonoBehaviour) disable_and_destroy_script(static_cast<MonoBehaviour*>(c));
        if (c->class_id == ClassID::PlayableDirector) director_destroyed(static_cast<PlayableDirector*>(c));
        if (auto* r = dynamic_cast<render::Renderer*>(c)) render::visibility_renderer_off(r);
        retire(c);
        return;
    }
    obj->destroying = true;
    retire(obj);
}

Object* create_scriptable_object(Il2CppClass* klass) {
    if (!klass || !managed::classes.scriptable_object) return nullptr;
    if (!managed::is_subclass(klass, managed::classes.scriptable_object) ||
        il2cpp::il2cpp_class_is_abstract(klass) || il2cpp::il2cpp_class_is_valuetype(klass)) {
        RWARN("objects", "ScriptableObject.CreateInstance(%s): type must be a non-abstract ScriptableObject subclass",
              managed::class_full_name(klass).c_str());
        return nullptr;
    }
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    auto* so = new MonoBehaviour();
    so->managed_class = klass;
    const int32_t so_id = so->instance_id;
    managed::bind_wrapper(so, obj);
    if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0))
        managed::invoke(ctor, obj, nullptr, (managed::class_full_name(klass) + "..ctor").c_str());
    const Messages& m = messages_of(klass);
    if (MonoBehaviour* s1 = live_mono_behaviour(so_id); s1 && !s1->destroying && m.awake) send(s1, m.awake, "Awake");
    if (MonoBehaviour* s1 = live_mono_behaviour(so_id)) s1->did_awake = true;
    if (MonoBehaviour* s2 = live_mono_behaviour(so_id); s2 && !s2->destroying) {
        s2->enabled_active = true;
        if (m.on_enable) send(s2, m.on_enable, "OnEnable");
    }
    return find_object(so_id);
}

namespace {

// A new graph for the director (Play() with none, RebuildGraph): a new version, so handles to the old one go invalid,
// and a root playable that plays at speed 1.
void new_graph(PlayableDirector* pd) {
    pd->graph_version++;
    pd->root_speed = 1.0;
    pd->root_paused = false;
    pd->graph_active = true;
}

// The outgoing graph's end (Stop, RebuildGraph or the director's destruction). First, the pose the last evaluation
// set and the animation update hasn't applied yet reaches the Animators: Unity's graph writes its animation output in
// the evaluation itself, so wrap mode None's last evaluation at the end shows the end pose before the director stops,
// whatever the frame rate. Then, as Unity's ActivationMixerPlayable.OnPlayableDestroy does, each ActivationTrack's
// post-playback state (Active, Inactive, Revert; LeaveAsIs does nothing), then its AnimationTracks let go of their
// Animators (anim::release_timeline). Targets being destroyed or in a scene being unloaded are left alone. False when
// the director went away during the callbacks.
bool release_graph(PlayableDirector* pd) {
    const int32_t pd_id = pd->instance_id;
    {
        std::vector<int32_t> animators;
        for (const auto& tr : pd->animation_tracks) animators.push_back(tr.animator_id);
        for (int32_t aid : animators) {
            auto* a = dynamic_cast<Animator*>(find_object(aid));
            if (a && anim::timeline_director(a) == pd_id && a->game_object &&
                !g_unloading_scenes.count(a->game_object->scene_handle))
                anim::apply_timeline_now(a);
            if (live_director(pd_id) != pd) return false;
        }
    }
    // A snapshot: SetActive callbacks may rebuild or clear the tracks (playableAsset = null, Evaluate).
    const std::vector<PlayableDirector::ActivationTrackState> tracks = pd->activation_tracks;
    for (auto& tr : pd->activation_tracks) tr.captured_initial = false;
    for (const auto& tr : tracks) {
        GameObject* target = live_game_object(tr.target_id);
        if (!target || target->destroying || g_unloading_scenes.count(target->scene_handle)) continue;
        if (tr.post_playback_state == 0) set_active(target, true);
        else if (tr.post_playback_state == 1) set_active(target, false);
        else if (tr.post_playback_state == 2 && tr.captured_initial) set_active(target, tr.initial_active);
        if (live_director(pd_id) != pd) return false;
    }
    release_animation_tracks(pd);
    return live_director(pd_id) == pd;
}

}  // namespace

void director_play(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    // Play() makes the graph when there is none; one that exists (paused, or from RebuildGraph) is kept, with its
    // root speed.
    if (!pd->graph_active) new_graph(pd);
    pd->play_state = 1;
    pd->started_initial = true;
    // The next directors' pass holds its start time, as Unity's first update of a played graph: the pass of this frame
    // when it is played before it (Awake, Start, Update), the next frame's when it is played during it (another
    // director's stopped event: tests/conformance timeline-chain) or after it.
    pd->hold_pass = g_director_pass + 1;
    pd->time = pd->initial_time;
    for (auto& tr : pd->activation_tracks) tr.captured_initial = false;
    send_director_event(pd, "SendOnPlayableDirectorPlay", "played");
    pd = live_director(pd_id);
    if (!pd || pd->destroying || pd->play_state != 1) return;
    // Unity applies the played graph in that first pass (update_directors), after the scripts' Update and the Start of
    // scripts enabled with it, not inside Play(): what an activation track turns on wakes there. A Manual director has
    // no update pass and is applied at once.
    if (pd->update_mode == 3) evaluate_director_interval(pd, -1.0, pd->time);
    else pd->eval_pending = true;
}

void director_stop(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    const bool was_active = pd->graph_active || pd->play_state != 0;
    pd->play_state = 0;
    pd->graph_active = false;
    pd->time = 0.0;
    if (!was_active || !release_graph(pd)) return;
    pd = live_director(pd_id);
    if (pd && !pd->destroying) send_director_event(pd, "SendOnPlayableDirectorStop", "stopped");
}

void director_pause(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->play_state == 0) return;
    pd->play_state = 0;
    send_director_event(pd, "SendOnPlayableDirectorPause", "paused");
}

// Resume continues a paused graph. A stopped director has none and Resume doesn't make one (Play does), so the old
// graph's handles stay invalid.
void director_resume(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->play_state == 1 || !pd->graph_active) return;
    ensure_director_parsed(pd);
    pd->play_state = 1;
    send_director_event(pd, "SendOnPlayableDirectorPlay", "played");
}

void director_evaluate(PlayableDirector* pd) {
    if (!pd) return;
    evaluate_director_interval(pd, -1.0, pd->time, true);
}

void director_advance(PlayableDirector* pd, double dt) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    // DirectorWrapMode.None: a timeline that reached its end shows its last time on that frame and stops on the next
    // update, as Unity's (tests/conformance timeline-chain); with an ActivationTrack it stops on the update it gets
    // there (below).
    if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
        if (pd->play_state == 1) director_stop(pd);
        return;
    }
    const double prev = pd->time;
    pd->time += dt * (pd->root_paused ? 0.0 : pd->root_speed);
    const double dur = pd->duration;
    if (dur > 0.0 && pd->wrap_mode == 1) {  // Loop, both ways
        if (pd->time >= dur || pd->time < 0.0) {
            pd->time = std::fmod(pd->time, dur);
            if (pd->time < 0.0) pd->time += dur;
        }
        evaluate_director_interval(pd, prev, pd->time);
        return;
    }
    if (pd->time < 0.0) pd->time = 0.0;  // Hold and None: a negative speed stops at the start
    if (dur > 0.0 && pd->time >= dur) {
        pd->time = dur;  // Hold stays there; None stops on its next update (above)
        evaluate_director_interval(pd, prev, pd->time);
        // Unity stops a None timeline with an ActivationTrack (any: bound or not, muted ones aside) on the update it
        // reaches its end, sending stopped before LateUpdate (tests/conformance timeline-chain-activation; Rubinite's
        // cutscenes in the real game).
        if (pd->wrap_mode == 2 && (pd->has_activation_track || !pd->activation_tracks.empty())) {
            pd = live_director(pd_id);
            if (pd && !pd->destroying && pd->play_state == 1) director_stop(pd);
        }
        return;
    }
    evaluate_director_interval(pd, prev, pd->time);
}

double director_duration(PlayableDirector* pd) {
    if (!pd) return 0.0;
    ensure_director_parsed(pd);
    return pd->duration;
}

// RebuildGraph destroys the graph there is (its post-playback runs) and makes a new one, also before the first Play;
// playback stays as it was (a stopped director stays stopped, with a valid graph).
void director_rebuild_graph(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    if (pd->graph_active && !release_graph(pd)) return;
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    pd->tracks_parsed = false;
    new_graph(pd);
}

void director_destroyed(PlayableDirector* pd) {
    if (!pd || pd->destroyed || !pd->graph_active) return;
    pd->graph_active = false;
    pd->play_state = 0;
    release_graph(pd);
}

PlayableGraphHandle director_graph(const PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->destroyed || !pd->graph_active) return {};
    return {intptr_t(pd->instance_id), pd->graph_version};
}

PlayableDirector* director_of_graph(const PlayableGraphHandle& g) {
    if (!g.handle) return nullptr;
    PlayableDirector* pd = live_director(int32_t(g.handle));
    if (!pd || pd->destroying || !pd->graph_active || pd->graph_version != g.version) return nullptr;
    return pd;
}

// --- Multi-scene & DontDestroyOnLoad -----------------------------------------------------

void dont_destroy_on_load(Object* obj) {
    if (!obj) return;
    GameObject* go = nullptr;
    if (obj->class_id == ClassID::GameObject) go = static_cast<GameObject*>(obj);
    else if (auto* c = dynamic_cast<Component*>(obj)) go = c->game_object;
    if (!go) return;
    if (Transform* t = go->transform(); t && t->parent) {
        RWARN("scene", "DontDestroyOnLoad only works for root GameObjects or components on root GameObjects ('%s')",
              go->name.c_str());
        return;
    }
    std::vector<GameObject*> tree;
    collect_hierarchy(go, tree);
    for (GameObject* g : tree) g->scene_handle = -1;
}

int32_t scene_count() { return int32_t(g_scenes.size()); }

int32_t active_scene_handle() { return g_active_scene_handle; }

// The scenes whose sceneUnloaded is being sent (an unload inside a handler nests): their records are gone from
// g_scenes, but the handler reads the scene's name, path and build index, as in Unity, with isLoaded false.
std::vector<SceneRecord> g_reported_unloads;

const SceneRecord* find_scene(int32_t handle) {
    if (handle == -1) {
        static const SceneRecord ddol{-1, -1, "DontDestroyOnLoad", "DontDestroyOnLoad", true};
        return &ddol;
    }
    for (const SceneRecord& s : g_scenes)
        if (s.handle == handle) return &s;
    for (auto it = g_reported_unloads.rbegin(); it != g_reported_unloads.rend(); ++it)
        if (it->handle == handle) return &*it;
    return nullptr;
}

bool set_active_scene(int32_t handle) {
    if (handle <= 0 || !find_scene(handle) || g_unloading_scenes.count(handle)) return false;
    g_active_scene_handle = handle;
    notify_active_scene_changed();
    return true;
}

int32_t scene_at(int32_t index) {
    if (index < 0 || size_t(index) >= g_scenes.size()) return 0;
    return g_scenes[size_t(index)].handle;
}

int32_t scene_by_name(const std::string& name) {
    std::string want = to_lower_ascii(name);
    for (const SceneRecord& s : g_scenes)
        if (to_lower_ascii(s.name) == want) return s.handle;
    return 0;
}

int32_t scene_by_path(const std::string& path) {
    std::string want = to_lower_ascii(path);
    for (const SceneRecord& s : g_scenes)
        if (to_lower_ascii(s.path) == want) return s.handle;
    return 0;
}

int32_t scene_by_build_index(int32_t build_index) {
    for (const SceneRecord& s : g_scenes)
        if (s.build_index == build_index) return s.handle;
    return 0;
}

std::vector<GameObject*> scene_root_game_objects(int32_t handle) {
    std::vector<GameObject*> out;
    if (handle == 0) return out;
    std::vector<GameObject*> all = objects_of_class<GameObject>(ClassID::GameObject);
    for (GameObject* go : all) {
        if (go->persistent_asset || go->scene_handle != handle) continue;
        Transform* t = go->transform();
        if (!t || !t->parent) out.push_back(go);
    }
    return out;
}

void move_game_object_to_scene(GameObject* go, int32_t handle) {
    if (!go || !find_scene(handle)) return;
    if (Transform* t = go->transform(); t && t->parent) return;  // Unity only moves root GameObjects
    std::vector<GameObject*> tree;
    collect_hierarchy(go, tree);
    for (GameObject* g : tree) g->scene_handle = handle;
}

namespace {

// Calls f(target) for every native object reference `o` holds (targets may be null). The caller only compares
// targets by pointer identity, so a stale pointer is never dereferenced through here.
template <class F>
void for_each_native_ref(Object* o, F&& f) {
    auto by_id = [&](int32_t id) {
        if (id)
            if (Object* r = find_object(id)) f(r);
    };
    auto renderer_refs = [&](render::Renderer* r) {
        f(r->primary_shared_material_);
        if (r->rare_) {
            for (render::Material* m : r->rare_->extra_shared) f(m);
            for (render::Material* m : r->rare_->instanced_materials) f(m);
            if (r->has_property_block) {
                for (const auto& [id, v] : r->rare_->property_block.all())
                    if (render::Texture* t = v.texture()) f(t);
            }
        }
    };
    if (o->is_component()) {
        f(static_cast<Component*>(o)->game_object);
    }
    switch (o->class_id) {
        case ClassID::GameObject: {
            auto* go = static_cast<GameObject*>(o);
            for (Component* c : go->components) f(c);
            if (Transform* tr = go->transform()) {
                f(tr->parent);
                for (Transform* ch : tr->children) f(ch);
            }
            break;
        }
        case ClassID::Transform:
        case ClassID::RectTransform: {
            auto* tr = static_cast<Transform*>(o);
            f(tr->parent);
            for (Transform* ch : tr->children) f(ch);
            break;
        }
        case ClassID::Camera:
            f(static_cast<Camera*>(o)->target_texture);
            break;
        case ClassID::Canvas:
            f(static_cast<render::Canvas*>(o)->world_camera);
            break;
        case ClassID::CanvasRenderer: {
            auto* cr = static_cast<render::CanvasRenderer*>(o);
            if (const auto* d = cr->data()) {
                f(d->source_mesh);
                f(d->texture);
                f(d->alpha_texture);
                for (const auto& st : d->secondary_textures) f(st.texture);
                for (render::Material* m : d->materials) f(m);
                for (render::Material* m : d->pop_materials) f(m);
            }
            break;
        }
        case ClassID::Sprite: {
            auto* sp = static_cast<render::Sprite*>(o);
            f(sp->texture);
            f(sp->alpha_texture);
            for (const auto& st : sp->secondary_textures) f(st.texture);
            break;
        }
        case ClassID::Font:
            static_cast<text::Font*>(o)->for_each_ref(by_id);
            break;
        case ClassID::SpriteRenderer: {
            auto* sr = static_cast<render::SpriteRenderer*>(o);
            renderer_refs(sr);
            f(sr->sprite);
            break;
        }
        case ClassID::SpriteMask: {
            auto* sm = static_cast<render::SpriteMask*>(o);
            renderer_refs(sm);
            f(sm->sprite);
            break;
        }
        case ClassID::SpriteShapeRenderer: {
            auto* ss = static_cast<render::SpriteShapeRenderer*>(o);
            renderer_refs(ss);
            f(ss->fill_texture);
            for (render::Sprite* sp : ss->sprites) f(sp);
            break;
        }
        case ClassID::MeshRenderer:
        case ClassID::TilemapRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
            renderer_refs(static_cast<render::Renderer*>(o));
            break;
        case ClassID::ParticleSystemRenderer: {
            auto* pr = static_cast<particles::ParticleSystemRenderer*>(o);
            renderer_refs(pr);
            by_id(pr->mesh_id);
            break;
        }
        case ClassID::MeshFilter: {
            auto* mf = static_cast<render::MeshFilter*>(o);
            f(mf->shared_mesh);
            f(mf->instanced_mesh);
            break;
        }
        case ClassID::Tilemap: {
            auto* tm = static_cast<render::Tilemap*>(o);
            for (render::Sprite* sp : tm->sprites) f(sp);
            for (const auto& a : tm->anims)
                for (render::Sprite* sp : a.sprites) f(sp);
            for (int32_t id : tm->assets) by_id(id);
            for (int32_t id : tm->objects_to_instantiate) by_id(id);
            break;
        }
        case ClassID::ParticleSystem: {
            auto* ps = static_cast<particles::ParticleSystem*>(o);
            if (ps->config) {
                const particles::SystemConfig& cfg = *ps->config;
                by_id(cfg.main.custom_space_id);
                by_id(cfg.shape.sprite_id);
                by_id(cfg.shape.sprite_renderer_id);
                by_id(cfg.shape.texture_id);
                if (cfg.texture_sheet) {
                    for (int32_t sid : cfg.texture_sheet.raw()->sprite_ids) by_id(sid);
                }
                if (cfg.sub_emitters) {
                    for (const auto& se : cfg.sub_emitters.raw()->emitters) by_id(se.system_id);
                }
            }
            break;
        }
        case ClassID::Animator: {
            auto* a = static_cast<Animator*>(o);
            f(a->controller);
            by_id(a->avatar_id);
            using FnPtr = std::remove_reference_t<decltype(f)>*;
            anim::for_each_saved_asset_id(
                a,
                [](int32_t id, void* ctx) {
                    if (Object* target = find_object(id)) (*static_cast<FnPtr>(ctx))(target);
                },
                &f);
            break;
        }
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController: {
            auto* c = static_cast<RuntimeAnimatorController*>(o);
            f(c->base_controller);
            for (AnimationClip* clip : c->clips) f(clip);
            for (const auto& [from, to] : c->overrides) {
                f(from);
                f(to);
            }
            break;
        }
        case ClassID::AnimationClip: {
            auto* clip = static_cast<AnimationClip*>(o);
            if (clip->data) {
                const anim::ClipData& d = *clip->data;
                std::lock_guard<std::mutex> lock(d.resolve_mutex);
                for (size_t i = 0; i < d.pptrs.size(); i++) {
                    if (i < d.pptr_resolved.size() && d.pptr_resolved[i]) {
                        by_id(d.pptr_ids[i]);
                    } else if (d.file && d.pptrs[i].path_id != 0) {
                        if (Object* loaded = assets::find_loaded(d.file, d.pptrs[i].file_id, d.pptrs[i].path_id))
                            f(loaded);
                    }
                }
                if (d.file) {
                    for (const anim::Event& ev : d.events) {
                        if (ev.object_path_id != 0) {
                            if (Object* loaded = assets::find_loaded(d.file, ev.object_file_id, ev.object_path_id))
                                f(loaded);
                        }
                    }
                }
            }
            break;
        }
        case ClassID::PlayableDirector: {
            auto* pd = static_cast<PlayableDirector*>(o);
            by_id(pd->playable_asset_id);
            for (const PlayableDirector::SceneBinding& b : pd->scene_bindings) {
                by_id(b.key_id);
                by_id(b.value_id);
            }
            for (const PlayableDirector::ExposedReference& e : pd->exposed_references) by_id(e.value_id);
            for (const PlayableDirector::ActivationTrackState& t : pd->activation_tracks) by_id(t.target_id);
            for (const PlayableDirector::AnimationTrackState& t : pd->animation_tracks) {
                by_id(t.animator_id);
                for (const auto& layer : t.layers)
                    for (const auto& clip : layer) by_id(clip.clip_id);
            }
            break;
        }
        case ClassID::AudioSource:
            f(static_cast<audio::AudioSourceComponent*>(o)->clip);
            break;
        case ClassID::Material: {
            auto* m = static_cast<render::Material*>(o);
            f(m->shader);
            for (const auto& [id, v] : m->props.all())
                if (render::Texture* t = v.texture()) f(t);
            break;
        }
        case ClassID::Rigidbody2D:
            by_id(static_cast<physics2d::Rigidbody2D*>(o)->material_id);
            break;
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D:
            by_id(static_cast<physics2d::Collider2D*>(o)->material_id);
            break;
        default:
            break;
    }
}

bool is_unloadable_asset_class(const Object* o) {
    switch (o->class_id) {
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::RenderTexture:
        case ClassID::Sprite:
        case ClassID::Material:
        case ClassID::Mesh:
        case ClassID::AnimationClip:
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
        case ClassID::AudioClip:
        case ClassID::TextAsset:
        case ClassID::Font:
        case ClassID::PhysicsMaterial2D:
            return true;
        case ClassID::Placeholder:
            return !static_cast<const Placeholder*>(o)->component;
        case ClassID::MonoBehaviour:
            return static_cast<const MonoBehaviour*>(o)->game_object == nullptr;
        default:
            return false;
    }
}

int unload_retire_tier(const Object* o) {
    if (o->class_id == ClassID::GameObject ||
        (o->is_component() && !(o->class_id == ClassID::MonoBehaviour && static_cast<const MonoBehaviour*>(o)->game_object == nullptr) &&
         !(o->class_id == ClassID::Placeholder && !static_cast<const Placeholder*>(o)->component)))
        return 0;
    switch (o->class_id) {
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
            return 1;
        case ClassID::AnimationClip:
            return 2;
        case ClassID::Sprite:
            return 3;
        case ClassID::Material:
            return 4;
        default:
            return 5;
    }
}

bool g_unloading_unused = false;

}  // namespace

UnloadUnusedAssetsStats unload_unused_assets(const char* where) {
    UnloadUnusedAssetsStats stats;
    if (!env_switch("RADICAL_UNLOAD_UNUSED_ASSETS", true)) {
        gc::collect_at_transition(where ? where : "UnloadUnusedAssets");
        return stats;
    }
    if (g_unloading_unused) return stats;
    g_unloading_unused = true;
    struct Guard {
        ~Guard() { g_unloading_unused = false; }
    } guard;

    const double t0 = platform::now();

    // Collect standalone object ids still owned by currently loaded scenes so they stay rooted until their scene unloads.
    std::unordered_set<int32_t> loaded_scene_standalones;
    for (const SceneRecord& s : g_scenes) {
        if (auto it = g_scene_standalone_ids.find(s.handle); it != g_scene_standalone_ids.end()) {
            loaded_scene_standalones.insert(it->second.begin(), it->second.end());
        }
    }

    // Snapshot all live objects once and classify into unconditional roots vs unload candidates.
    std::vector<Object*> all;
    {
        ObjectSnapshot snap = all_objects();
        all.reserve(snap.size());
        for (Object* o : snap)
            if (!o->destroying && !o->destroyed) all.push_back(o);
    }

    constexpr uint16_t kDontUnloadUnusedAsset = 32u;  // UnityEngine.HideFlags.DontUnloadUnusedAsset
    std::unordered_set<Object*> live_set;
    live_set.reserve(all.size());
    for (Object* o : all) live_set.insert(o);

    std::unordered_set<Object*> candidates_set;
    std::vector<Object*> candidates;
    std::unordered_set<Object*> alive;
    std::vector<Object*> work;
    candidates.reserve(all.size());
    alive.reserve(all.size());
    work.reserve(all.size());

    auto mark_alive = [&](Object* target) {
        if (!target || target->destroying || target->destroyed) return;
        if (!live_set.count(target)) return;
        if (alive.insert(target).second) work.push_back(target);
    };

    render::RenderTexture* active_rt = render::active_target();
    for (Object* o : all) {
        bool is_root = false;
        if ((o->hide_flags & kDontUnloadUnusedAsset) != 0) {
            is_root = true;
        } else if (o->preload_pinned) {
            is_root = true;  // loaded ahead of its first use (player/first_use.h)
        } else if (o->class_id == ClassID::Shader || o->class_id == ClassID::MonoScript) {
            is_root = true;
        } else if (o == active_rt) {
            is_root = true;
        } else if (loaded_scene_standalones.count(o->instance_id) != 0) {
            is_root = true;
        } else if (o->class_id == ClassID::GameObject) {
            is_root = !o->persistent_asset;
        } else if (o->is_component() && !(o->class_id == ClassID::MonoBehaviour &&
                                          static_cast<const MonoBehaviour*>(o)->game_object == nullptr) &&
                   !(o->class_id == ClassID::Placeholder && !static_cast<const Placeholder*>(o)->component)) {
            GameObject* go = static_cast<Component*>(o)->game_object;
            if (go && !go->persistent_asset) {
                is_root = true;
            } else if (!go && !o->persistent_asset && !o->from_scene_file) {
                is_root = true;
            } else if (o->class_id == ClassID::MonoBehaviour && !assets::handle_of(o)) {
                // Runtime-added MonoBehaviour on a prefab cannot be re-deserialized if its wrapper were collected.
                is_root = true;
            }
        } else if (!o->persistent_asset && !o->from_scene_file && !is_unloadable_asset_class(o)) {
            is_root = true;
        }

        if (is_root) {
            mark_alive(o);
        } else {
            candidates_set.insert(o);
            candidates.push_back(o);
        }
    }

    if (candidates.empty()) {
        gc::collect_at_transition(where ? where : "UnloadUnusedAssets");
        return stats;
    }

    // Engine global native roots (global shader textures, MaterialPropertyBlocks, queued draws).
    for (const auto& [id, v] : render::global_properties().all())
        if (render::Texture* t = v.texture()) mark_alive(t);
    {
        std::vector<Object*> block_textures;
        render::for_each_property_block_texture(
            [](render::Texture* t, void* ctx) { static_cast<std::vector<Object*>*>(ctx)->push_back(t); },
            &block_textures);
        for (Object* t : block_textures) mark_alive(t);
    }
    {
        std::vector<Object*> queued_objs;
        render::for_each_queued_draw_object(
            [](Object* obj, void* ctx) { static_cast<std::vector<Object*>*>(ctx)->push_back(obj); }, &queued_objs);
        for (Object* q : queued_objs) mark_alive(q);
    }

    auto drain_work = [&]() {
        auto visit_fn = [](Object* target, void* ctx) { (*static_cast<decltype(mark_alive)*>(ctx))(target); };
        while (!work.empty()) {
            Object* o = work.back();
            work.pop_back();
            for_each_native_ref(o, mark_alive);
            if (o->class_id == ClassID::MonoBehaviour) {
                auto* mb = static_cast<MonoBehaviour*>(o);
                if (Il2CppObject* w = managed::bound_wrapper(mb)) {
                    if (Il2CppClass* k = mb->managed_class.load(std::memory_order_acquire)) {
                        assets::for_each_managed_object_ref(w, k, visit_fn, &mark_alive);
                    }
                }
            }
        }
    };

    // Pass 1: native + serialized managed reachability from all unconditional roots.
    drain_work();

    // Conservatively keep a serialized prefab hierarchy alive (without demoting its component wrappers) whenever it
    // has a wrapped MonoBehaviour alongside a wrapped GameObject or sibling wrapper in the same prefab tree, so
    // rescuing the prefab from another wrapper never collects or resets a surviving component's managed state.
    {
        auto prefab_root_of = [](GameObject* go) -> GameObject* {
            if (!go || !go->persistent_asset) return nullptr;
            GameObject* cur = go;
            for (int depth = 0; depth < 256; depth++) {
                Transform* t = cur->transform();
                if (!t || !t->parent || !t->parent->game_object || !t->parent->game_object->persistent_asset) break;
                cur = t->parent->game_object;
            }
            return cur;
        };
        struct PrefabWrapInfo {
            size_t wrapped = 0;
            bool has_wrapped_mb = false;
        };
        std::unordered_map<GameObject*, PrefabWrapInfo> prefab_wraps;
        for (Object* o : candidates) {
            if (alive.count(o) || !managed::has_wrapper(o)) continue;
            GameObject* go = nullptr;
            if (o->class_id == ClassID::GameObject && o->persistent_asset) {
                go = static_cast<GameObject*>(o);
            } else if (o->is_component() &&
                       !(o->class_id == ClassID::MonoBehaviour &&
                         static_cast<const MonoBehaviour*>(o)->game_object == nullptr) &&
                       !(o->class_id == ClassID::Placeholder && !static_cast<const Placeholder*>(o)->component)) {
                GameObject* owner = static_cast<Component*>(o)->game_object;
                if (owner && owner->persistent_asset) go = owner;
            }
            if (GameObject* proot = prefab_root_of(go)) {
                PrefabWrapInfo& info = prefab_wraps[proot];
                info.wrapped++;
                if (o->class_id == ClassID::MonoBehaviour) info.has_wrapped_mb = true;
            }
        }
        bool kept_any_prefab = false;
        for (const auto& [proot, info] : prefab_wraps) {
            if (info.has_wrapped_mb && info.wrapped >= 2) {
                mark_alive(proot);
                kept_any_prefab = true;
            }
        }
        if (kept_any_prefab) drain_work();
    }

    // Pass 2: GC weak-handle liveness probe for remaining wrapped candidates.
    std::vector<Object*> wrapped_candidates;
    for (Object* o : candidates) {
        if (alive.count(o)) continue;
        if (managed::has_wrapper(o)) {
            wrapped_candidates.push_back(o);
        }
    }

    bool ran_gc = false;
    if (!wrapped_candidates.empty()) {
        std::vector<Object*> survived;
        if (managed::probe_wrappers_for_unload(wrapped_candidates, survived)) {
            ran_gc = true;
            stats.gc_probed = true;
            for (Object* s : survived) mark_alive(s);
            // Pass 3: transitive native + managed closure from every GC survivor.
            drain_work();
        } else {
            // Managed GC weak-handle API is unavailable or GC is disabled: conservatively keep all wrapped candidates
            // and everything they reach natively/via serialized fields.
            for (Object* o : wrapped_candidates) mark_alive(o);
            drain_work();
        }
    }

    // Pass 4: collect unreachable candidates, retire holders before leaf assets, and flush graveyard when safe.
    std::vector<Object*> dead;
    dead.reserve(candidates.size());
    for (Object* o : candidates) {
        if (!alive.count(o)) {
            dead.push_back(o);
        } else {
            stats.kept++;
        }
    }

    if (!dead.empty()) {
        std::stable_sort(dead.begin(), dead.end(),
                         [](const Object* a, const Object* b) { return unload_retire_tier(a) < unload_retire_tier(b); });
        assets::forget_objects_batch(dead);
        for (Object* o : dead) {
            if (o->destroying || o->destroyed) continue;
            stats.unloaded++;
            switch (o->class_id) {
                case ClassID::Texture:
                case ClassID::Texture2D:
                case ClassID::RenderTexture:
                    stats.textures++;
                    break;
                case ClassID::Sprite:
                    stats.sprites++;
                    break;
                case ClassID::Material:
                    stats.materials++;
                    break;
                case ClassID::Mesh:
                    stats.meshes++;
                    break;
                case ClassID::AnimationClip:
                case ClassID::AnimatorController:
                case ClassID::AnimatorOverrideController:
                    stats.animation_clips++;
                    break;
                case ClassID::AudioClip:
                    stats.audio_clips++;
                    break;
                case ClassID::GameObject:
                    stats.prefabs++;
                    break;
                default:
                    stats.other++;
                    break;
            }
            retire_object(o);
        }
        if (managed::dispatch_depth() == 0) flush_graveyard_and_prune_ticks();
    }

    if (!ran_gc) gc::collect_at_transition(where ? where : "UnloadUnusedAssets");

    const double ms = (platform::now() - t0) * 1000.0;
    RLOG("assets",
         "UnloadUnusedAssets(%s): unloaded %zu assets (%zu tex, %zu sprite, %zu mat, %zu mesh, %zu anim, %zu audio, "
         "%zu prefab, %zu other), kept %zu in %.2f ms%s",
         where ? where : "script", stats.unloaded, stats.textures, stats.sprites, stats.materials, stats.meshes,
         stats.animation_clips, stats.audio_clips, stats.prefabs, stats.other, stats.kept, ms,
         stats.gc_probed ? " [gc]" : "");
    return stats;
}

namespace {
// Bitmask of target object categories reachable via for_each_native_ref(), used by still_referenced_scene_objects()
// to skip live objects that cannot possibly reference any ClassID present in `doomed` (e.g. a settings-only scene
// unload holding only RenderSettings/LightmapSettings/NavMeshSettings skips ~99.5% of live objects).
enum NativeRefMask : uint32_t {
    kRefNone = 0,
    kRefGameObject = 1u << 0,
    kRefComponent = 1u << 1,
    kRefTransform = 1u << 2,
    kRefCamera = 1u << 3,
    kRefTexture = 1u << 4,
    kRefMaterial = 1u << 5,
    kRefShader = 1u << 6,
    kRefSprite = 1u << 7,
    kRefMesh = 1u << 8,
    kRefAnim = 1u << 9,
    kRefAudioClip = 1u << 10,
    kRefPhysMat2D = 1u << 11,
    kRefOther = 1u << 12,
    kRefAll = ~0u,
};

uint32_t object_ref_category(const Object* o) {
    switch (o->class_id) {
        case ClassID::GameObject:
            return kRefGameObject;
        case ClassID::Transform:
        case ClassID::RectTransform:
            return kRefTransform | kRefComponent;
        case ClassID::Camera:
            return kRefCamera | kRefComponent;
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::RenderTexture:
            return kRefTexture;
        case ClassID::Material:
            return kRefMaterial;
        case ClassID::Shader:
            return kRefShader;
        case ClassID::Sprite:
            return kRefSprite;
        case ClassID::Mesh:
            return kRefMesh;
        case ClassID::AnimationClip:
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
            return kRefAnim;
        case ClassID::AudioClip:
            return kRefAudioClip;
        case ClassID::PhysicsMaterial2D:
            return kRefPhysMat2D;
        case ClassID::MonoBehaviour:
            // Standalone ScriptableObjects have game_object == nullptr and aren't in GameObject::components.
            return static_cast<const MonoBehaviour*>(o)->game_object ? kRefComponent : kRefOther;
        case ClassID::Placeholder:
            // Non-component placeholders (RenderSettings, LightmapSettings, NavMeshSettings, Avatar, ...) aren't components.
            return static_cast<const Placeholder*>(o)->component ? (kRefComponent | kRefOther) : kRefOther;
        default:
            return o->is_component() ? (kRefComponent | kRefOther) : kRefOther;
    }
}

// Conservative superset of target categories that for_each_native_ref() can emit for an object of class `id`
// (`component`: whether it is a component, so it references its GameObject).
uint32_t source_ref_mask(ClassID id, bool component) {
    uint32_t mask = component ? kRefGameObject : kRefNone;
    switch (id) {
        case ClassID::GameObject:
            return kRefComponent | kRefTransform | kRefCamera;
        case ClassID::Transform:
        case ClassID::RectTransform:
            return mask | kRefTransform;
        case ClassID::Camera:
            return mask | kRefTexture;
        case ClassID::Canvas:
            return mask | kRefCamera;
        case ClassID::CanvasRenderer:
            return mask | kRefMesh | kRefTexture | kRefMaterial;
        case ClassID::Sprite:
            return kRefTexture;
        case ClassID::SpriteRenderer:
        case ClassID::SpriteMask:
        case ClassID::SpriteShapeRenderer:
            return mask | kRefMaterial | kRefTexture | kRefSprite;
        case ClassID::MeshRenderer:
        case ClassID::TilemapRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
            return mask | kRefMaterial | kRefTexture;
        case ClassID::ParticleSystemRenderer:
            return mask | kRefMaterial | kRefTexture | kRefMesh;
        case ClassID::MeshFilter:
            return mask | kRefMesh;
        case ClassID::ParticleSystem:
            return mask | kRefTransform | kRefSprite | kRefComponent | kRefTexture;
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
            return kRefAnim;
        case ClassID::AudioSource:
            return mask | kRefAudioClip;
        case ClassID::Material:
            return kRefShader | kRefTexture;
        case ClassID::Rigidbody2D:
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D:
            return mask | kRefPhysMat2D;
        case ClassID::Tilemap:
        case ClassID::Animator:
        case ClassID::AnimationClip:
        case ClassID::PlayableDirector:
            // These hold untyped instance IDs / PPtrs that can point to any Object class.
            return kRefAll;
        default:
            return mask;
    }
}

uint32_t source_ref_mask(const Object* o) { return source_ref_mask(o->class_id, o->is_component()); }

// Asset classes whose native references come only from their serialized data, which the engine never rewrites:
// a persistent one can't reach a scene object. (A script that rewires an asset to a scene object has seen it, and a
// seen object is never doomed.)
bool refs_only_serialized(ClassID id) {
    return id == ClassID::AnimationClip || id == ClassID::AnimatorController;
}
}  // namespace

std::unordered_set<Object*> still_referenced_scene_objects(const std::vector<Object*>& doomed) {
    std::unordered_set<Object*> kept;
    if (doomed.empty()) return kept;
    uint32_t doomed_mask = kRefNone;
    for (Object* o : doomed)
        if (o) doomed_mask |= object_ref_category(o);
    if (doomed_mask == kRefNone) return kept;

    const bool small_doomed = doomed.size() <= 16;
    std::unordered_set<Object*> doomed_set;
    if (!small_doomed) doomed_set.insert(doomed.begin(), doomed.end());
    auto is_doomed = [&](Object* target) -> bool {
        if (!target) return false;
        if (small_doomed) {
            for (Object* d : doomed)
                if (d == target) return true;
            return false;
        }
        return doomed_set.count(target) != 0;
    };

    std::vector<Object*> work;
    auto reach = [&](Object* target) {
        if (is_doomed(target) && kept.insert(target).second) work.push_back(target);
    };
    bool doomed_persistent = false;
    for (Object* o : doomed)
        if (o && o->persistent_asset) doomed_persistent = true;
    // Roots: live objects outside the dying set whose native references can match at least one category in `doomed`,
    // taken only from the classes that can hold such a reference (a scene's settings objects need the few classes
    // that hold untyped ids, not every object). Copied out of the snapshot (find_object runs below).
    std::vector<ClassID> source_classes;
    for (ClassID id : live_class_ids())
        if (source_ref_mask(id, true) & doomed_mask) source_classes.push_back(id);
    std::vector<Object*> live;
    {
        ObjectSnapshot snap = objects_of_classes(source_classes);
        for (Object* o : snap) {
            if (o->destroying || o->destroyed || (source_ref_mask(o) & doomed_mask) == 0 || is_doomed(o)) continue;
            if (o->persistent_asset && !doomed_persistent && refs_only_serialized(o->class_id)) continue;
            live.push_back(o);
        }
    }
    for (Object* o : live) for_each_native_ref(o, reach);
    if (doomed_mask & kRefTexture) {
        for (const auto& [id, v] : render::global_properties().all())
            if (render::Texture* t = v.texture()) reach(t);
        // MaterialPropertyBlocks aren't Objects; collected first, as the block registry is locked during the walk.
        std::vector<Object*> block_textures;
        render::for_each_property_block_texture(
            [](render::Texture* t, void* ctx) { static_cast<std::vector<Object*>*>(ctx)->push_back(t); },
            &block_textures);
        for (Object* t : block_textures) reach(t);
    }
    while (!work.empty()) {
        Object* o = work.back();
        work.pop_back();
        for_each_native_ref(o, reach);
    }
    return kept;
}

int32_t add_empty_scene_for_test(const std::string& name, const std::vector<Object*>& standalone) {
    SceneRecord rec{++g_next_scene_handle, -1, name, name, true};
    g_scenes.push_back(rec);
    record_scene_standalone(rec.handle, standalone);
    if (!scene_is_loaded(g_active_scene_handle)) {
        g_active_scene_handle = rec.handle;
        g_reported_active_scene = rec.handle;
    }
    return rec.handle;
}

void set_active_scene_changed_observer_for_test(ActiveSceneChangedObserver observer) {
    g_active_scene_changed_observer = observer;
}

namespace {

// Destroys the standalone objects scene `handle`'s file made (meshes, materials, textures, settings objects, ...) that
// no script has ever seen and nothing outside the scene reaches through native references.
//
// Unity itself doesn't free a scene's assets when the scene unloads; Resources.UnloadUnusedAssets does, after a
// managed-heap reachability pass. Radical has no UnloadUnusedAssets yet, so this reclaims only what is provably
// unreachable without one: an object that has never had a managed wrapper can't be held by managed code, and
// still_referenced_scene_objects() finds the native holders. Anything a script has touched (wrapped), embedded
// ScriptableObjects included, is kept until an UnloadUnusedAssets implementation reclaims it. A component still
// attached to a GameObject (one that survived the unload) is never reclaimed here.
void reclaim_scene_standalone(int32_t handle) {
    static profile::Counter* const c_reclaim = profile::counter("scene: reclaim_standalone");
    profile::Scope prof_reclaim(c_reclaim);
    auto it = g_scene_standalone_ids.find(handle);
    if (it == g_scene_standalone_ids.end()) return;
    std::vector<int32_t> ids = std::move(it->second);
    g_scene_standalone_ids.erase(it);
    std::vector<Object*> doomed;
    size_t wrapped = 0;
    for (int32_t id : ids) {
        Object* o = find_object(id);
        if (!o || o->destroying || o->destroyed || o->persistent_asset) continue;
        if (o->is_component() && static_cast<Component*>(o)->game_object) continue;
        if (managed::has_wrapper(o)) {
            wrapped++;
            continue;
        }
        doomed.push_back(o);
    }
    if (doomed.empty() && !wrapped) return;
    const std::unordered_set<Object*> referenced = still_referenced_scene_objects(doomed);
    std::vector<int32_t> to_destroy;
    to_destroy.reserve(doomed.size());
    for (Object* o : doomed)
        if (!referenced.count(o)) to_destroy.push_back(o->instance_id);
    // Unwrapped objects run no managed code when destroyed; by id all the same.
    for (int32_t id : to_destroy)
        if (Object* o = find_object(id)) destroy_immediate(o);
    RLOG("scene",
         "UnloadScene(%d): reclaimed %zu objects of the scene file, kept %zu still referenced and %zu seen by scripts",
         handle, to_destroy.size(), doomed.size() - to_destroy.size(), wrapped);
}

}  // namespace

std::string scene_load_log_line(int32_t build_index, const std::string& name, int32_t load_mode, int32_t handle,
                                size_t game_objects, size_t scripts, int64_t frame) {
    char head[96];
    std::snprintf(head, sizeof head, "LoadScene(%d '", int(build_index));
    char tail[160];
    std::snprintf(tail, sizeof tail, "', mode=%s) -> handle %d (%zu GameObjects, %zu scripts) ",
                  load_mode == 0 ? "Single" : "Additive", int(handle), game_objects, scripts);
    const std::string at = frame >= 0 ? "[frame " + std::to_string(frame) + "]" : "[before frame 0]";
    return head + name + tail + at;
}

bool unload_scene_runtime(int32_t handle) {
    static profile::Counter* const c_unload = profile::counter("scene: unload");
    profile::Scope prof_unload(c_unload);
    auto it = std::find_if(g_scenes.begin(), g_scenes.end(), [&](const SceneRecord& s) { return s.handle == handle; });
    if (it == g_scenes.end()) return false;
    // Re-entrant unload of the same scene (from its OnDisable/OnDestroy) is a no-op: one sceneUnloaded.
    if (!g_unloading_scenes.insert(handle).second) return false;
    SceneOpScope scope;
    std::string name = it->name;
    RLOG("scene", "UnloadScene(%d '%s')", handle, name.c_str());
    first_use::scene_unloaded(handle);
    std::vector<GameObject*> roots = scene_root_game_objects(handle);
    std::vector<int32_t> root_ids;
    root_ids.reserve(roots.size());
    for (GameObject* root : roots) root_ids.push_back(root->instance_id);
    for (int32_t id : root_ids) {
        if (GameObject* root = live_game_object(id)) destroy_immediate(root);
    }
    // Also clean up any stray non-root objects whose scene_handle matches.
    std::vector<GameObject*> remaining = objects_of_class<GameObject>(ClassID::GameObject);
    std::vector<int32_t> rem_ids;
    for (GameObject* go : remaining) {
        if (!go->persistent_asset && !go->destroying && go->scene_handle == handle) rem_ids.push_back(go->instance_id);
    }
    for (int32_t id : rem_ids) {
        if (GameObject* go = live_game_object(id); go && go->scene_handle == handle) destroy_immediate(go);
    }
    reclaim_scene_standalone(handle);
    SceneRecord reported;
    reported.handle = handle;
    reported.name = name;
    for (const SceneRecord& s : g_scenes)
        if (s.handle == handle) reported = s;
    reported.loaded = false;
    g_scenes.erase(std::remove_if(g_scenes.begin(), g_scenes.end(),
                                  [&](const SceneRecord& s) { return s.handle == handle; }),
                   g_scenes.end());
    if (g_active_scene_handle == handle) {
        // The first loaded scene that isn't itself being unloaded (a Single load empties the list: none).
        int32_t next = 0;
        for (const SceneRecord& s : g_scenes)
            if (scene_is_loaded(s.handle)) {
                next = s.handle;
                break;
            }
        g_active_scene_handle = next;
    }
    g_unloading_scenes.erase(handle);
    notify_active_scene_changed();
    g_reported_unloads.push_back(std::move(reported));
    fire_scene_unloaded_event(handle);
    g_reported_unloads.pop_back();
    return true;
}

bool merge_scenes(int32_t source, int32_t destination) {
    if (!scene_is_loaded(source) || !scene_is_loaded(destination)) return false;
    if (source == destination) return true;  // Unity: nothing happens, and nothing is thrown
    RLOG("scene", "MergeScenes(%d -> %d)", source, destination);
    for (GameObject* root : scene_root_game_objects(source)) move_game_object_to_scene(root, destination);
    // The destination is active before the source goes, so the unload doesn't pick some other loaded scene.
    if (g_active_scene_handle == source) g_active_scene_handle = destination;
    return unload_scene_runtime(source);
}

bool unload_scene_by_name_or_index(const std::string& name_or_path, int32_t build_index) {
    const int32_t h = scene_handle_by_name_or_index(name_or_path, build_index);
    return h ? unload_scene_runtime(h) : false;
}

int32_t scene_handle_by_name_or_index(const std::string& name_or_path, int32_t build_index) {
    int32_t h = 0;
    if (build_index >= 0) h = scene_by_build_index(build_index);
    if (!h && !name_or_path.empty()) {
        h = scene_by_name(name_or_path);
        if (!h) h = scene_by_path(name_or_path);
        if (!h) {
            int32_t idx = resolve_build_index(name_or_path, -1);
            if (idx >= 0) h = scene_by_build_index(idx);
        }
    }
    return h;
}

namespace {

bool g_post_start_shader_warmup = false;
struct PendingPostStartPrewarm {
    int32_t scene_handle = 0;
    std::vector<int32_t> go_ids;
};
std::vector<PendingPostStartPrewarm> g_post_start_prewarms;

void queue_post_start_prewarm(int32_t scene_handle, const std::vector<GameObject*>& gos) {
    if (scene_handle <= 0) return;
    PendingPostStartPrewarm p;
    p.scene_handle = scene_handle;
    p.go_ids.reserve(gos.size());
    for (GameObject* go : gos) {
        if (go && !go->is_destroyed()) p.go_ids.push_back(go->instance_id);
    }
    g_post_start_prewarms.push_back(std::move(p));
}

// A scene load once its build index is known: the Single unload, the scene's objects (`fill`: assets::load_scene, or
// an empty scene for tests), Awake/OnEnable (then `after_awake`, tests only), activeSceneChanged, sceneLoaded.
int32_t run_scene_load(int32_t idx, const std::string& name_or_path, int32_t load_mode,
                       const std::function<bool(assets::LoadedScene&)>& fill,
                       const std::function<void(int32_t)>& after_awake) {
    SceneOpScope scope;
    DeferActiveSceneChanged defer_active(load_mode == 0);
    bool unloaded_single_scenes = false;
    if (load_mode == 0) {
        // LoadSceneMode.Single: unload all currently loaded scenes (DontDestroyOnLoad objects have handle -1).
        std::vector<int32_t> to_unload;
        for (const SceneRecord& s : g_scenes) to_unload.push_back(s.handle);
        for (int32_t h : to_unload) unload_scene_runtime(h);
        unloaded_single_scenes = !to_unload.empty();
    }
    if (idx >= 0 && assets::is_open() && size_t(idx) < assets::settings().scenes.size())
        first_use::scene_load_begin(scene_name_from_path(assets::settings().scenes[size_t(idx)]));
    assets::LoadedScene loaded;
    if (!fill(loaded)) {
        RERROR("scene", "LoadScene(%d '%s'): assets::load_scene failed", idx, name_or_path.c_str());
        if (unloaded_single_scenes) unload_unused_assets("LoadScene(Single)");
        return 0;
    }
    first_use::scene_objects_loaded();
    SceneRecord rec;
    rec.handle = ++g_next_scene_handle;
    rec.build_index = idx;
    rec.path = loaded.path;
    rec.name = scene_name_from_path(loaded.path);
    rec.loaded = true;
    g_scenes.push_back(rec);
    for (GameObject* go : loaded.game_objects) go->scene_handle = rec.handle;
    record_scene_standalone(rec.handle, loaded.standalone_objects);
    if (unloaded_single_scenes) unload_unused_assets("LoadScene(Single)");
    if (load_mode == 0 || !scene_is_loaded(g_active_scene_handle)) g_active_scene_handle = rec.handle;
    // Time.timeSinceLevelLoad (and the shaders' _Time) count from here after a Single load; additive loads leave it.
    if (load_mode == 0) state.level_load_time = state.time;
    RLOG("scene", "%s",
         scene_load_log_line(idx, rec.name, load_mode, rec.handle, loaded.game_objects.size(), loaded.scripts.size(),
                             g_coro_frame)
             .c_str());
    std::vector<int32_t> loaded_script_ids;
    loaded_script_ids.reserve(loaded.scripts.size());
    for (MonoBehaviour* mb : loaded.scripts) loaded_script_ids.push_back(mb->instance_id);
    for (int32_t id : loaded_script_ids) {
        if (MonoBehaviour* mb = live_mono_behaviour(id)) awake_and_enable(mb);
    }
    if (after_awake) after_awake(rec.handle);
    // A Single load (or an additive load into an empty scene list) made this scene active: reported here, after
    // Awake/OnEnable and before sceneLoaded.
    defer_active.release();
    notify_active_scene_changed();
    fire_scene_loaded_event(rec.handle, load_mode);
    render::warmup_scene_shaders();
    render::prewarm_scene_tilemaps();
    render::prewarm_scene_textures(rec.handle, &loaded.game_objects, &loaded.standalone_objects);
    g_post_start_shader_warmup = true;
    queue_post_start_prewarm(rec.handle, loaded.game_objects);
    timing::note_scene_load();
    return rec.handle;
}

}  // namespace

int32_t load_scene_runtime(const std::string& name_or_path, int32_t build_index, int32_t load_mode) {
    int32_t idx = resolve_build_index(name_or_path, build_index);
    if (idx < 0) {
        RWARN("scene", "LoadScene('%s', %d): scene not found in BuildSettings", name_or_path.c_str(), build_index);
        return 0;
    }
    const int32_t handle = run_scene_load(
        idx, name_or_path, load_mode, [&](assets::LoadedScene& loaded) { return assets::load_scene(idx, loaded); }, {});
    // The scene's first-use list (player/first_use.h): loaded now, in the frame that is already the load's hitch.
    if (const SceneRecord* rec = handle > 0 ? find_scene(handle) : nullptr) first_use::scene_load_end(handle, rec->name);
    return handle;
}

int32_t load_empty_scene_for_test(const std::string& name, int32_t load_mode, void (*on_awake)(int32_t handle)) {
    return load_scene_for_test(name, load_mode, {}, on_awake);
}

int32_t load_scene_for_test(const std::string& name, int32_t load_mode,
                            const std::function<void(std::vector<GameObject*>&, std::vector<Object*>&)>& populate,
                            void (*on_awake)(int32_t handle)) {
    return run_scene_load(
        -1, name, load_mode,
        [&](assets::LoadedScene& loaded) {
            loaded.path = name;
            if (populate) populate(loaded.game_objects, loaded.standalone_objects);
            return true;
        },
        [&](int32_t handle) {
            if (on_awake) on_awake(handle);
        });
}

void set_scene_loaded_observer_for_test(SceneLoadedObserver observer) { g_scene_loaded_observer = observer; }

intptr_t create_completed_async_op() {
    auto op = std::make_shared<AsyncOpState>();
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    op->id = g_next_async_op_id++;
    g_async_ops[op->id] = op;
    return op->id;
}

intptr_t queue_load_scene_async(const std::string& name_or_path, int32_t build_index, int32_t load_mode,
                                bool must_complete_next_frame) {
    int32_t idx = resolve_build_index(name_or_path, build_index);
    if (idx < 0) {
        RWARN("scene", "LoadSceneAsync('%s', %d): scene not found in BuildSettings", name_or_path.c_str(), build_index);
        return 0;
    }
    auto op = std::make_shared<AsyncOpState>();
    op->done = false;
    op->progress = 0.0f;
    op->allow_scene_activation = true;
    op->kind = SceneOpKind::Load;
    op->scene_name_or_path = name_or_path;
    op->scene_build_index = idx;
    op->scene_load_mode = load_mode;
    op->must_complete_next_frame = must_complete_next_frame;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        op->id = g_next_async_op_id++;
        g_async_ops[op->id] = op;
    }
    g_pending_scene_ops.push_back(op);
    return op->id;
}

intptr_t queue_unload_scene_async(int32_t handle) {
    if (handle <= 0 || !find_scene(handle)) return 0;
    for (const std::shared_ptr<AsyncOpState>& op : g_pending_scene_ops)
        if (op->kind == SceneOpKind::Unload && op->scene_handle == handle) return 0;  // already queued
    auto op = std::make_shared<AsyncOpState>();
    op->done = false;
    op->progress = 0.0f;
    op->kind = SceneOpKind::Unload;
    op->scene_handle = handle;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        op->id = g_next_async_op_id++;
        g_async_ops[op->id] = op;
    }
    g_pending_scene_ops.push_back(op);
    return op->id;
}

void async_op_set_managed(intptr_t op_id, Il2CppObject* self) {
    void* new_h = self ? il2cpp::il2cpp_gchandle_new_weakref(self, false) : nullptr;
    void* new_strong = self ? il2cpp::il2cpp_gchandle_new(self, false) : nullptr;
    void* old_h = nullptr;
    void* old_strong = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_async_ops_mutex);
        auto it = g_async_ops.find(op_id);
        if (it != g_async_ops.end()) {
            AsyncOpState& op = *it->second;
            old_h = op.managed_handle;
            op.managed_handle = new_h;
            new_h = nullptr;
            // Pending operations only: a finished one has nothing left to send.
            old_strong = op.strong_handle;
            op.strong_handle = nullptr;
            if (!op.done) {
                op.strong_handle = new_strong;
                new_strong = nullptr;
            }
        }
    }
    for (void* h : {old_h, new_h, old_strong, new_strong})
        if (h) il2cpp::il2cpp_gchandle_free(h);
}

void async_op_destroy(intptr_t op_id) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    if (it == g_async_ops.end()) return;
    for (void** h : {&it->second->managed_handle, &it->second->strong_handle}) {
        if (*h) g_async_op_handles_to_free.push_back(*h);
        *h = nullptr;
    }
    g_async_ops.erase(it);
}

bool async_op_is_done(intptr_t op_id) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->done : true;
}

float async_op_progress(intptr_t op_id) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->progress : 1.0f;
}

int32_t async_op_get_priority(intptr_t op_id) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->priority : 0;
}

void async_op_set_priority(intptr_t op_id, int32_t value) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    if (it != g_async_ops.end()) it->second->priority = value;
}

bool async_op_get_allow_activation(intptr_t op_id) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->allow_scene_activation : true;
}

void async_op_set_allow_activation(intptr_t op_id, bool value) {
    std::lock_guard<std::mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    if (it != g_async_ops.end()) it->second->allow_scene_activation = value;
}

// --- Coroutines & Invoke API -------------------------------------------------------------

Il2CppObject* start_coroutine(MonoBehaviour* owner, Il2CppObject* enumerator, const std::string& method_name) {
    drain_released_coroutines();
    init_coro_classes();
    if (!owner || owner->destroying || !enumerator || !owner->game_object || owner->game_object->destroying ||
        !active_in_hierarchy(owner->game_object))
        return nullptr;
    auto c = std::make_unique<CoroutineState>();
    const intptr_t coro_id = g_next_coro_id++;
    c->id = coro_id;
    c->owner_id = owner->instance_id;
    c->method_name = method_name;
    c->stack.push_back({enumerator, il2cpp::il2cpp_gchandle_new(enumerator, false)});
    g_coroutines_by_id[coro_id] = std::move(c);
    g_coroutine_order.push_back(coro_id);
    owner->has_coroutines = true;

    // Unity runs the first MoveNext synchronously inside StartCoroutine.
    step_coroutine(coro_id);
    // A coroutine that finished in that first step (no yield, or stopped or thrown) gets no Coroutine: Unity's
    // StartCoroutine returns null then. Games test for it (`if (c == null) c = StartCoroutine(...)` restarts work only
    // once the last run is over), so a handle here would stop such a restart for good.
    const CoroutineState* started = find_coroutine(coro_id);
    const bool finished = !started || started->done;
    prune_finished_coroutines();
    if (finished) return nullptr;

    Il2CppObject* coro_obj = nullptr;
    if (g_coro_cls.coroutine) {
        coro_obj = il2cpp::il2cpp_object_new(g_coro_cls.coroutine);
        if (coro_obj) {
            if (FieldInfo* f = find_field_hier(g_coro_cls.coroutine, "m_Ptr")) {
                std::memcpy(reinterpret_cast<uint8_t*>(coro_obj) + il2cpp::il2cpp_field_get_offset(f), &coro_id,
                            sizeof coro_id);
            }
        }
    }
    return coro_obj;
}

bool invoke_message(MonoBehaviour* mb, Il2CppObject* self, const MethodInfo* method, void** args, const char* what) {
    const bool as_coroutine = returns_enumerator(method);
    const int32_t mb_id = mb ? mb->instance_id : 0;
    Il2CppObject* ret = nullptr;
    const bool ok = managed::invoke(method, self, args, what, as_coroutine ? &ret : nullptr);
    if (ok && as_coroutine) {
        const char* name = il2cpp::il2cpp_method_get_name(method);
        RLOG_ONCE_KEY("player", name, "%s '%s' returned IEnumerator: started as a coroutine", what, name);
        start_message_coroutine(mb_id, ret, name);
    }
    return ok;
}

Il2CppObject* start_coroutine_by_name(MonoBehaviour* owner, const std::string& method_name, Il2CppObject* arg) {
    if (!owner || owner->destroying || method_name.empty()) return nullptr;
    Il2CppObject* self = managed::wrapper_of(owner);
    if (!self) return nullptr;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(self);
    // By value only: StartCoroutine(string, object) passes the value, never a slot to write through.
    auto find = [&](uint32_t argc) -> const MethodInfo* {
        for (Il2CppClass* c = k; c; c = il2cpp::il2cpp_class_get_parent(c)) {
            void* iter = nullptr;
            while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(c, &iter))
                if (il2cpp::il2cpp_method_get_param_count(m) == argc && il2cpp::il2cpp_method_is_instance(m) &&
                    method_name == il2cpp::il2cpp_method_get_name(m) && !managed::takes_byref(m))
                    return m;
        }
        return nullptr;
    };
    const MethodInfo* m = find(arg ? 1u : 0u);
    if (!m && !arg) m = find(1u);
    if (!m) return nullptr;
    // A value-type parameter takes the value itself, not the box StartCoroutine(string, object) carries.
    void* args[1] = {arg};
    if (il2cpp::il2cpp_method_get_param_count(m) == 1 &&
        il2cpp::il2cpp_class_is_valuetype(il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_param(m, 0)))) {
        if (!arg) {
            RWARN_ONCE("player", "StartCoroutine(\"%s\") without a value: its parameter is a value type; not started",
                       method_name.c_str());
            return nullptr;
        }
        args[0] = il2cpp::il2cpp_object_unbox(arg);
    }
    Il2CppObject* ret = nullptr;
    const int32_t owner_id = owner->instance_id;
    if (!managed::invoke(m, self, il2cpp::il2cpp_method_get_param_count(m) ? args : nullptr,
                         (managed::class_full_name(k) + "." + method_name).c_str(), &ret))
        return nullptr;
    // Creating the enumerator ran managed code, which may have destroyed the owner.
    owner = live_mono_behaviour(owner_id);
    if (!ret || !owner) return nullptr;
    init_coro_classes();
    if (returns_enumerator(m) || is_enumerator_class(il2cpp::il2cpp_object_get_class(ret)))
        return start_coroutine(owner, ret, method_name);
    return nullptr;
}

void stop_coroutine_ptr(MonoBehaviour* owner, intptr_t coroutine_id) {
    CoroutineState* c = find_coroutine(coroutine_id);
    if (!c) return;
    if (owner && c->owner_id != owner->instance_id) return;
    finish_coroutine(c);
    prune_finished_coroutines();
}

void stop_coroutine_enumerator(MonoBehaviour* owner, Il2CppObject* enumerator) {
    if (!enumerator) return;
    const int32_t oid = owner ? owner->instance_id : 0;
    for (intptr_t id : g_coroutine_order) {
        CoroutineState* c = find_coroutine(id);
        if (!c || c->done) continue;
        if (owner && c->owner_id != oid) continue;
        if (!c->stack.empty() && c->stack.front().enumerator == enumerator) finish_coroutine(c);
    }
    prune_finished_coroutines();
}

void stop_coroutine_name(MonoBehaviour* owner, const std::string& method_name) {
    if (method_name.empty()) return;
    const int32_t oid = owner ? owner->instance_id : 0;
    for (intptr_t id : g_coroutine_order) {
        CoroutineState* c = find_coroutine(id);
        if (!c || c->done) continue;
        if (owner && c->owner_id != oid) continue;
        if (c->method_name == method_name) finish_coroutine(c);
    }
    prune_finished_coroutines();
}

void stop_all_coroutines(MonoBehaviour* owner) {
    if (!owner || !owner->has_coroutines) return;
    const int32_t oid = owner->instance_id;
    bool stopped_any = false;
    for (intptr_t id : g_coroutine_order) {
        CoroutineState* c = find_coroutine(id);
        if (!c || c->done) continue;
        if (c->owner_id == oid) {
            finish_coroutine(c);
            stopped_any = true;
        }
    }
    owner->has_coroutines = false;
    if (stopped_any) prune_finished_coroutines();
}

void release_coroutine_ptr(intptr_t coroutine_id) {
    // May be called on IL2CPP's GC finalizer thread: never touch player-thread coroutine containers here.
    if (!coroutine_id) return;
    std::lock_guard<std::mutex> lock(g_coro_release_mutex);
    g_released_coro_ids.push_back(coroutine_id);
}

void invoke_delayed(MonoBehaviour* owner, const std::string& method_name, float delay, float repeat_rate) {
    if (!owner || owner->destroying || method_name.empty()) return;
    g_invokes.push_back({owner->instance_id, method_name, state.time + (delay > 0.0f ? double(delay) : 0.0),
                         repeat_rate > 0.0f ? double(repeat_rate) : 0.0, false});
}

void cancel_invoke(MonoBehaviour* owner, const std::string& method_name) {
    if (!owner) return;
    const int32_t oid = owner->instance_id;
    g_invokes.erase(std::remove_if(g_invokes.begin(), g_invokes.end(),
                                   [&](const PendingInvoke& pi) {
                                       if (pi.owner_id != oid) return false;
                                       return method_name.empty() || pi.method_name == method_name;
                                   }),
                    g_invokes.end());
    for (std::vector<PendingInvoke>* batch : g_active_invoke_batches) {
        for (PendingInvoke& pi : *batch) {
            if (pi.owner_id != oid) continue;
            if (method_name.empty() || pi.method_name == method_name) pi.cancelled = true;
        }
    }
}

bool is_invoking(MonoBehaviour* owner, const std::string& method_name) {
    if (!owner) return false;
    const int32_t oid = owner->instance_id;
    for (const PendingInvoke& pi : g_invokes) {
        if (pi.owner_id != oid) continue;
        if (method_name.empty() || pi.method_name == method_name) return true;
    }
    for (const std::vector<PendingInvoke>* batch : g_active_invoke_batches) {
        for (const PendingInvoke& pi : *batch) {
            if (pi.cancelled || pi.owner_id != oid) continue;
            if (method_name.empty() || pi.method_name == method_name) return true;
        }
    }
    return false;
}

std::vector<Camera*> cameras() {
    std::vector<Camera*> out = objects_of_class<Camera>(ClassID::Camera);
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const Camera* c) {
                                 return c->persistent_asset || !c->game_object || c->game_object->persistent_asset;
                             }),
              out.end());
    std::sort(out.begin(), out.end(), [](const Camera* a, const Camera* b) { return a->creation < b->creation; });
    return out;
}

// The player's settings, as Unity has them before any managed code runs: the project settings (Time, Application,
// Screen, QualitySettings), the screen, input and the clock. Once: engine_managed_init calls it first, so
// [RuntimeInitializeOnLoadMethod]s see the settings and what they change sticks; run() calls it too.
static void init_player_settings() {
    static bool done = false;
    if (done) return;
    done = true;
    timing::init();
    apply_settings();
    screen::init();
    input::init();
}

// What Unity's player runs in managed code after il2cpp_init and before loading the first scene.
bool skip_engine_init(const char* klass, const MethodInfo* method) {
    // dn2cpp can't compile ClassLibraryInitializer.Init (its UnityLogWriter.Init needs Console.SetOut): a build without
    // it skips it. Any other engine init that can't be called fails as usual.
    return std::strcmp(klass, "ClassLibraryInitializer") == 0 && il2cpp::radical_method_invokable &&
           !il2cpp::radical_method_invokable(method);
}

void engine_managed_init() {
    init_player_settings();
    struct Call {
        const char* ns;
        const char* klass;
        const char* method;
    };
    const Call calls[] = {
        {"UnityEngine", "ClassLibraryInitializer", "Init"},
        {"UnityEngine", "UnitySynchronizationContext", "InitializeSynchronizationContext"},
    };
    for (const Call& c : calls) {
        Il2CppClass* k = managed::find_class("UnityEngine.CoreModule.dll", c.ns, c.klass);
        const MethodInfo* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, c.method, 0) : nullptr;
        if (!m) {
            RWARN("player", "engine init %s.%s.%s not found", c.ns, c.klass, c.method);
            continue;
        }
        if (skip_engine_init(c.klass, m)) {
            RLOG("player", "engine init %s.%s.%s isn't compiled in this build: skipped", c.ns, c.klass, c.method);
            continue;
        }
        std::string what = std::string(c.klass) + "." + c.method;
        icalls::set_phase("engine init " + what);
        managed::invoke(m, nullptr, nullptr, what.c_str());
    }
    // [RuntimeInitializeOnLoadMethod]s up to the splash screen (player/runtime_init.h).
    runtime_init::load(state.data_path);
    runtime_init::run(runtime_init::SubsystemRegistration);
    runtime_init::run(runtime_init::AfterAssembliesLoaded);
    runtime_init::run(runtime_init::BeforeSplashScreen);
}

namespace {
ProbeRunner g_probe_runner = nullptr;
}  // namespace

void set_probe_runner(ProbeRunner fn) { g_probe_runner = fn; }

int run(const Options& options) {
    timing::init();
    // The per-frame record goes beside the icall report (stats.h).
    if (!options.report_path.empty()) {
        const size_t slash = options.report_path.find_last_of("/\\");
        stats::set_frames_file((slash == std::string::npos ? std::string() : options.report_path.substr(0, slash + 1)) +
                               "frames.tsv");
        // state.tsv too, when RADICAL_STATE_HASH asks for it (state_hash.h).
        state_hash::init(slash == std::string::npos ? std::string(".") : options.report_path.substr(0, slash));
    }
    init_player_settings();  // already done by engine_managed_init, the hosts' path
    if (input::script_failed()) {
        RERROR("player", "RADICAL_INPUT_SCRIPT has errors (see above): not running");
        report::write(options.report_path);
        return 2;
    }
    test_calls::init(options.work_dir, options.sandbox_dir);
    if (test_calls::failed()) {
        RERROR("player", "RADICAL_TEST_CALLS has errors (see above): not running");
        report::write(options.report_path);
        return 2;
    }

    const char* render_shots = std::getenv("RADICAL_RENDER_SHOT");
    if (render_shots && *render_shots && !render::device()) {
        RERROR("player", "RADICAL_RENDER_SHOT=%s requested, but no GPU device is available (on headless Linux with DXVK-native, run under xvfb-run)",
               render_shots);
        report::write(options.report_path);
        return 1;
    }

    // Scene load: every object is created first, then Awake and OnEnable per script.
    icalls::set_phase("scene load");
    std::vector<MonoBehaviour*> scene_scripts;
    std::vector<GameObject*> initial_scene_gos;
    std::vector<Object*> initial_scene_standalone;
    if (!assets::is_open()) {
        RERROR("player", "no game data open: cannot load the first scene");
        report::write(options.report_path);
        return 1;
    }
    if (!options.probe.empty()) assets::set_keep_field_results(true);
    {
        assets::LoadedScene scene;
        bool loaded;
        {
            profile::Scope timed(profile::counter("player: first scene load"));
            if (!assets::settings().scenes.empty())
                first_use::scene_load_begin(scene_name_from_path(assets::settings().scenes[0]));
            loaded = assets::load_scene(0, scene);
            first_use::scene_objects_loaded();
        }
        if (!loaded) {
            RERROR("player", "cannot load the first scene");
            report::write(options.report_path);
            return 1;
        }
        SceneRecord rec{++g_next_scene_handle, 0, scene.path, scene_name_from_path(scene.path), true};
        g_scenes.push_back(rec);
        g_active_scene_handle = rec.handle;
        g_reported_active_scene = rec.handle;
        for (GameObject* go : scene.game_objects) go->scene_handle = rec.handle;
        record_scene_standalone(rec.handle, scene.standalone_objects);
        scene_scripts = scene.scripts;
        initial_scene_gos = scene.game_objects;
        initial_scene_standalone = scene.standalone_objects;
        // The same line run_scene_load writes, so tools that line runs up by scene loads see the first one too.
        RLOG("scene", "%s",
             scene_load_log_line(0, rec.name, 0, rec.handle, scene.game_objects.size(), scene.scripts.size(), -1)
                 .c_str());
    }
    if (!options.probe.empty()) {
        // Test mode: exercise engine APIs through the managed wrappers instead of running the game.
        icalls::set_phase("probe " + options.probe);
        int rc = 1;
        if (g_probe_runner) {
            rc = g_probe_runner(options.probe);
        } else {
            RERROR("player", "--probe '%s' requested, but this binary has no probe runner registered",
                   options.probe.c_str());
        }
        if (render::render_shot_failed()) {
        RERROR("player", "RADICAL_RENDER_SHOT capture failed (see errors above)");
        if (rc == 0) rc = 1;
    }
    icalls::set_phase("shutdown");
        report::write(options.report_path);
        return rc;
    }
    std::vector<int32_t> scene_script_ids;
    scene_script_ids.reserve(scene_scripts.size());
    for (MonoBehaviour* mb : scene_scripts) scene_script_ids.push_back(mb->instance_id);
    const int32_t initial_scene_handle = g_active_scene_handle;
    g_coro_frame = -1;
    runtime_init::run(runtime_init::BeforeSceneLoad);  // the scene's objects exist; no Awake yet
    {
        profile::Scope timed(profile::counter("player: Awake and OnEnable"));
        for (int32_t id : scene_script_ids) {
            if (MonoBehaviour* mb = live_mono_behaviour(id)) awake_and_enable(mb);
        }
    }
    if (initial_scene_handle > 0) fire_scene_loaded_event(initial_scene_handle, 0);
    runtime_init::run(runtime_init::AfterSceneLoad);
    render::warmup_scene_shaders();
    render::prewarm_scene_tilemaps();
    render::prewarm_scene_textures(initial_scene_handle, &initial_scene_gos, &initial_scene_standalone);
    if (const SceneRecord* rec = initial_scene_handle > 0 ? find_scene(initial_scene_handle) : nullptr)
        first_use::scene_load_end(initial_scene_handle, rec->name);
    g_post_start_shader_warmup = true;
    queue_post_start_prewarm(initial_scene_handle, initial_scene_gos);
    probe_progress("after scene Awake/OnEnable");

    // options.frames <= 0: no limit; the run ends when the game quits or the window is closed.
    const bool limited = options.frames > 0;
    const bool prof_on = profile::enabled();
    using SendAllFn = void (*)(const MethodInfo* Messages::*, const char*, const std::string&);
    const SendAllFn send_all = prof_on ? &send_all_profiled : &send_all_plain;
    profile::Counter* const c_phys2d_fixed = prof_on ? profile::counter("physics2d: fixed_update") : nullptr;
    profile::Counter* const c_coro_fixed = prof_on ? profile::counter("player: coroutines FixedUpdate") : nullptr;
    profile::Counter* const c_coro_upd = prof_on ? profile::counter("player: coroutines and invokes") : nullptr;
    profile::Counter* const c_directors = prof_on ? profile::counter("player: PlayableDirectors") : nullptr;
    profile::Counter* const c_particles = prof_on ? profile::counter("particles: update") : nullptr;
    int rc = 0;
    int last_frame = -1;
    for (int frame = 0; !limited || frame < options.frames; frame++) {
        // Frame start: last frame's Screen changes, the frame's time, then input latched once
        // for the whole frame (FixedUpdate and Update see the same keys).
        g_coro_frame = frame;
        icalls::trace_frame(frame);
        screen::begin_frame();
        std::string where = "frame " + std::to_string(frame);
        // The game's PlayerLoop systems run at their places between Radical's phases (player/player_loop.h).
        player_loop::begin_frame(where);
        player_loop::run_to(player_loop::Native::WaitForLastPresentationAndUpdateTime);
        timing::begin_frame(frame);
        stats::frame_begin(frame);
        player_loop::run_to(player_loop::Native::UpdateInputManager);
        input::begin_frame(frame, state.unscaled_delta_time);
        test_calls::run_frame(frame);  // TEST-ONLY, off unless RADICAL_TEST_CALLS is set
        // Renderers no camera drew last frame turn invisible (OnBecameInvisible) before this frame's scripts run.
        render::visibility_frame_start();
        managed::deliver_worker_logs();  // what other threads logged, to logMessageReceivedThreaded
        {
            static profile::Counter* const scene_ops = profile::counter("player: async scene ops");
            profile::Scope timed(scene_ops);
            tick_async_scene_ops(where);
        }

        player_loop::run_to(player_loop::Native::ScriptRunDelayedStartupFrame);
        {
            static profile::Counter* const starts = profile::counter("player: Start");
            profile::Scope timed(starts);
            run_pending_starts(where);
        }
        if (g_post_start_shader_warmup) {
            g_post_start_shader_warmup = false;
            render::warmup_scene_shaders();
            render::prewarm_scene_tilemaps();
            if (!g_post_start_prewarms.empty()) {
                std::vector<PendingPostStartPrewarm> pending;
                pending.swap(g_post_start_prewarms);
                for (const PendingPostStartPrewarm& p : pending) {
                    if (!scene_is_loaded(p.scene_handle)) continue;
                    std::vector<GameObject*> live_gos;
                    live_gos.reserve(p.go_ids.size());
                    for (int32_t id : p.go_ids) {
                        if (Object* o = find_object(id)) {
                            if (!o->is_destroyed() && o->class_id == ClassID::GameObject)
                                live_gos.push_back(static_cast<GameObject*>(o));
                        }
                    }
                    render::prewarm_scene_textures(p.scene_handle, &live_gos);
                }
            }
        }
        if (frame == 0) probe_progress("after Start");
        {
            static profile::Counter* const focus = profile::counter("player: focus");
            profile::Scope timed(focus);
            deliver_focus(where);
        }

        // Fixed-step catch-up loop (timing::step_fixed_time): evaluates each step with the current
        // fixedDeltaTime, skips frames whose sampled timeScale is 0, bounds per-frame work with
        // maximumDeltaTime across step changes, publishes fixedTime, and snapshots fixed_step_delta_time
        // so Time.deltaTime, animation, and Physics2D share one delta for the entire step.
        // What comes before FixedUpdate in the tree (UniTask's LastEarlyUpdate, say) sees the frame's time.
        player_loop::enter_fixed_update();
        state.in_fixed_update = true;
        int steps = 0;
        static profile::Counter* const fixed_updates = profile::counter("player: FixedUpdate");
        static profile::Counter* const updates = profile::counter("player: Update and LateUpdate");
        static profile::Counter* const rendering = profile::counter("player: render");
        static profile::Counter* const audio_frame = profile::counter("player: audio frame end");
        while (timing::step_fixed_time()) {
            const float step_dt = state.fixed_step_delta_time;
            profile::Scope timed(fixed_updates);
            player_loop::begin_fixed_step();
            player_loop::run_to(player_loop::Native::ScriptRunBehaviourFixedUpdate);
            send_all(&Messages::fixed_update, "FixedUpdate", steps ? where + " step " + std::to_string(steps) : where);
            anim::update_fixed(step_dt, state.time_scale);  // FixedUpdate.DirectorFixedUpdate
            render::flush_animated_rect_transforms();
            player_loop::run_to(player_loop::Native::Physics2DFixedUpdate);
            icalls::set_phase(where + " Physics2D");
            {
                std::optional<profile::Scope> sc;
                if (c_phys2d_fixed) sc.emplace(c_phys2d_fixed);
                physics2d::fixed_update(step_dt, state.fixed_time);
            }
            player_loop::run_to(player_loop::Native::ScriptRunDelayedFixedFrameRate);
            // Unity's delayed calls of this step: first the Start of scripts enabled since the last such pass (in
            // this step's FixedUpdate or physics callbacks), then the WaitForFixedUpdate coroutines, then what was
            // destroyed before the pass.
            const uint64_t fixed_pass_destroys = g_destroy_seq + 1;
            if (!g_pending_starts.empty()) run_pending_starts(where + " fixed");
            {
                std::optional<profile::Scope> sc;
                if (c_coro_fixed) sc.emplace(c_coro_fixed);
                tick_coroutines(WaitKind::FixedUpdate, where);
            }
            flush_pending_destroys(fixed_pass_destroys);
            player_loop::end_fixed_step();
            state_hash::fixed_step(frame, steps);  // RADICAL_STATE_HASH=fixed only
            steps++;
        }
        frame_counts::add(frame_counts::FixedSteps, uint32_t(steps));
        state.in_fixed_update = false;
        player_loop::end_fixed_steps();
        {
            profile::Scope timed(updates);
            player_loop::run_to(player_loop::Native::Physics2DUpdate);
            physics2d::frame_update(state.delta_time, state.time);
            player_loop::run_to(player_loop::Native::ScriptRunBehaviourUpdate);
            send_all(&Messages::update, "Update", where);
            player_loop::run_to(player_loop::Native::ScriptRunDelayedDynamicFrameRate);
            // The Start of scripts enabled during Update come first in Unity's delayed calls after Update, so they
            // get this frame's LateUpdate; what was destroyed before the pass goes after its coroutines.
            const uint64_t update_pass_destroys = g_destroy_seq + 1;
            run_pending_starts(where);
            {
                std::optional<profile::Scope> sc;
                if (c_coro_upd) sc.emplace(c_coro_upd);
                tick_invokes(where);
                tick_coroutines(WaitKind::NextFrame, where);
            }
            flush_pending_destroys(update_pass_destroys);
            player_loop::run_to(player_loop::Native::ScriptRunDelayedTasks);
            player_loop::execute_synchronization_context_tasks();
            player_loop::run_to(player_loop::Native::DirectorUpdate);
            {
                std::optional<profile::Scope> sc;
                if (c_directors) sc.emplace(c_directors);
                update_directors(where);
            }
            player_loop::run_to(player_loop::Native::DirectorUpdateAnimationBegin);
            update_animators();
            render::flush_animated_rect_transforms();
            player_loop::run_to(player_loop::Native::ParticleSystemBeginUpdateAll);
            icalls::set_phase(where + " ParticleSystem");
            {
                std::optional<profile::Scope> sc;
                if (c_particles) sc.emplace(c_particles);
                particles::update(state.delta_time, state.unscaled_delta_time,
                                  assets::settings().maximum_particle_delta_time);
            }
            player_loop::run_to(player_loop::Native::ScriptRunBehaviourLateUpdate);
            send_all(&Messages::late_update, "LateUpdate", where);
            // Unity's last delayed-call pass of the frame, PostLateUpdate.ScriptRunDelayedDynamicFrameRate: what was
            // turned on after the Update pass (a director's activation track, an AnimationEvent, a LateUpdate) starts
            // here, before the end-of-frame coroutines (tests/conformance start-order-anim-event,
            // start-order-director-play). A game's WaitForEndOfFrame then finds it started: Mother Russia Bleeds' 6-3
            // tank activates the fleeing boss from its escape animation and ejects him at the end of that frame, with
            // the gravity his Start keeps. The PlayerLoop systems before it (the end of PreLateUpdate, the start of
            // PostLateUpdate: UniTask's LastPreLateUpdate and PostLateUpdate runners) run first, so a script one of
            // them turns off again doesn't start (start-order-anim-event-disable, -disable-post).
            player_loop::run_to(player_loop::Native::ScriptRunDelayedDynamicFrameRateLate);
            if (!g_pending_starts.empty()) run_pending_starts(where + " late");
            render::update_trails();
        }
        {
            static profile::Counter* const destroys = profile::counter("player: pending destroys");
            profile::Scope timed(destroys);
            flush_pending_destroys();
        }
        state_hash::frame_end(frame);  // RADICAL_STATE_HASH only: the frame's simulated state, before rendering
        {
            profile::Scope timed(rendering);
            player_loop::run_to(player_loop::Native::FinishFrameRendering);
            render_cameras(where);
        }
        player_loop::run_to(player_loop::Native::TriggerEndOfFrameCallbacks);
        {
            static profile::Counter* const end_of_frame = profile::counter("player: end-of-frame coroutines");
            profile::Scope timed(end_of_frame);
            tick_coroutines(WaitKind::EndOfFrame, where);
        }
        {
            profile::Scope timed(audio_frame);
            // AudioMixer snapshot transitions and Play On Awake, then the frame's mix (frame-driven runs).
            audio::update_frame(float(state.delta_time), float(state.unscaled_delta_time));
            audio::end_frame(state.unscaled_delta_time);
        }
        player_loop::end_frame();
        // Safe point: rendering, the draw queue and every dispatch of the frame are done, so no
        // native frame holds a pointer to an object destroyed this frame (core/object.h).
        {
            static profile::Counter* const graveyard = profile::counter("player: graveyard");
            profile::Scope timed(graveyard);
            flush_graveyard_and_prune_ticks();
        }
        gc::frame_slice();  // the incremental GC's slice between frames, in the frame's work (scripting/gc.h)
        stats::trim();  // part of the frame's work: it may wait for the GPU
        stats::frame_end(frame, timing::frame_work_seconds());
        timing::end_frame();
        report::note_frame(frame);
        last_frame = frame;
        if (frame == 0 || (limited && frame + 1 == options.frames)) probe_progress(where + " end");
        if (window_closed()) {
            // Closing the window ends the run even with --ignore-quit.
            RLOG("player", "window closed: stopping after frame %d", frame);
            break;
        }
        if (state.quit_requested && !options.ignore_quit) {
            RLOG("player", "Application.Quit was called: stopping after frame %d, as Unity would", frame);
            break;
        }
        if (suspended()) {
            // Focus lost with runInBackground off: Unity's player gives the frame that follows
            // OnApplicationPause(true) (this one), then stops simulating and rendering and only
            // pumps messages until focus comes back.
            Resume r = wait_while_suspended(frame + 1);
            if (r == Resume::Stuck) rc = 1;
            if (r != Resume::Resumed) break;
        }
    }
    // Without a frame limit (or stopped early), the last frame's progress line is written here.
    if (last_frame > 0 && !(limited && last_frame + 1 == options.frames))
        probe_progress("frame " + std::to_string(last_frame) + " end");
    if (render::render_shot_failed()) {
        RERROR("player", "RADICAL_RENDER_SHOT capture failed (see errors above)");
        if (rc == 0) rc = 1;
    }
    icalls::set_phase("shutdown");
    player_loop::log_summary();
    flush_graveyard_and_prune_ticks();
    save_player_prefs();
    audio::shutdown();
    first_use::shutdown();
    stats::run_end();
    state_hash::shutdown();
    probe_progress("end of run");
    report::write(options.report_path);
    return rc;
}

}  // namespace radical::player
