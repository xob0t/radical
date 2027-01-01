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
#include <type_traits>
#include <unordered_set>

#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "animation/animation.h"
#include "animation/legacy.h"
#include "animation/data.h"
#include "animation/timeline.h"
#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "assets/scene.h"
#include "assets/settings.h"
#include "audio/audio.h"
#include "core/class_cache.h"
#include "core/env_switch.h"
#include "core/frame_counts.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "input/input.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#ifdef RADICAL_NAVMESH
#include "navigation/agent.h"
#include "navigation/obstacle.h"
#include "navigation/scene.h"
#endif
#ifdef RADICAL_PHYSICS3D
#include "bindings/box_collider.h"
#include "physics3d/character_joint.h"
#include "physics3d/rigidbody.h"
#include "physics3d/world.h"
#endif
#include "player/active.h"
#include "player/first_use.h"
#include "player/player_loop.h"
#include "player/player_internal.h"
#include "player/player_test_hooks.h"
#include "player/report.h"
#include "player/runtime_init.h"
#include "player/screen.h"
#include "player/stats.h"
#include "player/state_hash.h"
#include "render/draw_log.h"
#include "player/test_calls.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "serialize/bundle.h"
#include "text/font.h"
#include "player/timing.h"
#include "render/lightmap.h"
#include "render/line.h"
#include "render/renderer.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/skinning.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "scripting/gc.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/block_cache.h"
#include "core/mutex.h"

namespace radical::player {

State state;
bool returns_enumerator(const MethodInfo* method);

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
    const MethodInfo* on_application_quit = nullptr;
    const MethodInfo* on_level_was_loaded = nullptr;
    const MethodInfo* on_will_render_object = nullptr;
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
    profile::Counter* on_render_object_prof = nullptr;

    struct CachedMsg {
        const MethodInfo* method = nullptr;
        report::MessageSlot* slot = nullptr;
        profile::Counter* prof = nullptr;
        mutable void* direct_fn = nullptr;
        bool is_coro = false;
        std::string phase;
    };
    CachedMsg will_render_msg;
    CachedMsg became_visible_msg;
    CachedMsg became_invisible_msg;
    CachedMsg pre_cull_msg;
    CachedMsg pre_render_msg;
    CachedMsg post_render_msg;
    CachedMsg render_image_msg;
};

const char* class_assembly_name(Il2CppClass* klass);
void visibility_batch_hook(bool begin);

std::unordered_map<Il2CppClass*, Messages> g_messages;
struct MessagesMruEntry {
    Il2CppClass* klass = nullptr;
    const Messages* msgs = nullptr;
};
MessagesMruEntry g_messages_mru[4];
uint32_t g_messages_mru_next = 0;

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

// SendMessage and OnLevelWasLoaded choose the first declaration with zero or one parameter,
// derived class first. A later overload cannot replace it even if the parameter type is wrong.
const MethodInfo* first_message_receiver(Il2CppClass* klass, const char* name) {
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour;
         k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (!il2cpp::il2cpp_method_is_instance(m) || std::strcmp(name, il2cpp::il2cpp_method_get_name(m)) != 0 ||
                managed::takes_byref(m))
                continue;
            if (il2cpp::il2cpp_method_get_param_count(m) <= 1) return m;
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
    for (const MessagesMruEntry& e : g_messages_mru) {
        if (e.klass == klass) return *e.msgs;
    }
    auto it = g_messages.find(klass);
    if (it != g_messages.end()) {
        g_messages_mru[g_messages_mru_next & 3u] = {klass, &it->second};
        ++g_messages_mru_next;
        return it->second;
    }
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
    m.on_application_quit = find_message(klass, "OnApplicationQuit", 0);
    if (const MethodInfo* level = first_message_receiver(klass, "OnLevelWasLoaded")) {
        if (il2cpp::il2cpp_method_get_param_count(level) == 0 ||
            il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_method_get_param(level, 0)) == IL2CPP_TYPE_I4)
            m.on_level_was_loaded = level;
    }
    m.on_will_render_object = find_message(klass, "OnWillRenderObject", 0);
    m.on_became_visible = find_message(klass, "OnBecameVisible", 0);
    m.on_became_invisible = find_message(klass, "OnBecameInvisible", 0);
    // A script's Camera.Render can be the first cull. Enable only the lists its messages need.
    if (m.on_became_visible || m.on_became_invisible || m.on_will_render_object) {
        render::set_visibility_message_hook(send_visibility_message, /*filter_by_game_object=*/true,
                                            visibility_batch_hook);
        if (m.on_became_visible || m.on_became_invisible) render::visibility_track_became_messages();
        if (m.on_will_render_object) render::visibility_track_will_render();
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
    const bool prof_on = profile::enabled();
    const char* asm_name = prof_on ? class_assembly_name(klass) : "";
    auto init_cached_msg = [&](Messages::CachedMsg& out, const MethodInfo* method, const char* msg_name,
                               bool allow_coro, bool allow_direct_void0) {
        if (!method) return;
        out.method = method;
        out.phase = m.full_name + "." + msg_name;
        out.slot = report::message_slot(out.phase);
        out.is_coro = allow_coro && returns_enumerator(method);
        if (allow_direct_void0 && !out.is_coro && il2cpp::radical_method_direct_void0)
            out.direct_fn = il2cpp::radical_method_direct_void0(method);
        if (prof_on) out.prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), msg_name);
    };
    init_cached_msg(m.will_render_msg, m.on_will_render_object, "OnWillRenderObject", true, true);
    init_cached_msg(m.became_visible_msg, m.on_became_visible, "OnBecameVisible", true, true);
    init_cached_msg(m.became_invisible_msg, m.on_became_invisible, "OnBecameInvisible", true, true);
    init_cached_msg(m.pre_cull_msg, m.on_pre_cull, "OnPreCull", false, true);
    init_cached_msg(m.pre_render_msg, m.on_pre_render, "OnPreRender", false, true);
    init_cached_msg(m.post_render_msg, m.on_post_render, "OnPostRender", false, true);
    init_cached_msg(m.render_image_msg, m.on_render_image, "OnRenderImage", false, false);
    if (prof_on) {
        if (m.fixed_update)
            m.fixed_update_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "FixedUpdate");
        if (m.update) m.update_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "Update");
        if (m.late_update)
            m.late_update_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "LateUpdate");
        if (m.awake) m.awake_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "Awake");
        if (m.on_enable) m.on_enable_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "OnEnable");
        if (m.on_disable) m.on_disable_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "OnDisable");
        if (m.start) m.start_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "Start");
        if (m.on_render_object)
            m.on_render_object_prof = profile::script_counter(klass, asm_name, m.full_name.c_str(), "OnRenderObject");
    }
    std::string found;
    const std::pair<const char*, const MethodInfo*> all[] = {
        {"Awake", m.awake}, {"OnEnable", m.on_enable}, {"OnDisable", m.on_disable}, {"OnDestroy", m.on_destroy},
        {"Start", m.start}, {"FixedUpdate", m.fixed_update}, {"Update", m.update}, {"LateUpdate", m.late_update},
        {"OnPreCull", m.on_pre_cull}, {"OnPreRender", m.on_pre_render}, {"OnRenderObject", m.on_render_object},
        {"OnPostRender", m.on_post_render},
        {"OnRenderImage", m.on_render_image}, {"OnApplicationFocus", m.on_application_focus},
        {"OnApplicationPause", m.on_application_pause}, {"OnApplicationQuit", m.on_application_quit},
        {"OnLevelWasLoaded", m.on_level_was_loaded},
        {"OnWillRenderObject", m.on_will_render_object},
        {"OnBecameVisible", m.on_became_visible}, {"OnBecameInvisible", m.on_became_invisible}};
    for (auto& p : all)
        if (p.second) found += std::string(found.empty() ? "" : " ") + p.first;
    RLOG("player", "messages of %s: %s", m.full_name.c_str(), found.empty() ? "(none)" : found.c_str());
    const Messages& inserted = g_messages.emplace(klass, std::move(m)).first->second;
    g_messages_mru[g_messages_mru_next & 3u] = {klass, &inserted};
    ++g_messages_mru_next;
    return inserted;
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
// Serial-number order of two enable_seq values (they wrap at 2^32).
inline bool enable_seq_before(uint32_t a, uint32_t b) { return int32_t(a - b) < 0; }

inline bool script_order_less(const MonoBehaviour* a, const MonoBehaviour* b) {
    if (a->execution_order != b->execution_order) return a->execution_order < b->execution_order;
    if (a->enable_seq != b->enable_seq) return enable_seq_before(a->enable_seq, b->enable_seq);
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
uint32_t g_enable_seq = 0;

constexpr uint8_t kTickBitFixedUpdate = 1u << 0;
constexpr uint8_t kTickBitUpdate = 1u << 1;
constexpr uint8_t kTickBitLateUpdate = 1u << 2;
constexpr uint8_t kTickBitOnRenderObject = 1u << 3;

// Keep one sorted list per tick message. A running pass pins that version. Disable and destroy
// only mark it dirty; only writes during a pass (append or a nested rebuild) need a private copy.
struct ActiveTickList {
    const uint8_t bit;
    const MethodInfo* Messages::*const which;
    const char* const message;
    using Entries = std::vector<DispatchEntry>;
    std::shared_ptr<Entries> current{};
    uint32_t entries_rebind_gen = 0;
    bool dirty = false;
    bool needs_sort = false;
    uint64_t pruned_mb_gen = 0;

    Entries& writable(bool appending = false) {
        if (!current) current = std::make_shared<Entries>();
        else if (current.use_count() > 1) {
            auto copy = std::make_shared<Entries>();
            copy->reserve(std::max(current->capacity(), current->size() + size_t(appending)));
            copy->assign(current->begin(), current->end());
            current = std::move(copy);
        }
        return *current;
    }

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
        Entries& entries = writable(true);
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
        if (current && !current->empty()) dirty = true;
    }

    void prune_dead(uint64_t mb_gen) {
        if (pruned_mb_gen == mb_gen) return;
        pruned_mb_gen = mb_gen;
        if (!current || current->empty()) return;
        Entries& entries = writable();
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
        if (out != entries.size()) {
            entries.resize(out);
            dirty = true;
        }
    }

    DispatchList get_snapshot(uint32_t& out_rebind_gen) {
        if (!current || current->empty()) {
            dirty = false;
            out_rebind_gen = 0;
            return nullptr;
        }
        const uint32_t cur_gen = managed::wrapper_rebind_generation();
        out_rebind_gen = cur_gen;
        if (!dirty && entries_rebind_gen == cur_gen) return current;
        Entries& entries = writable();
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
        pruned_mb_gen = class_generation(ClassID::MonoBehaviour);
        return current;
    }
};

struct ActiveTickLists {
    ActiveTickList fixed_update{kTickBitFixedUpdate, &Messages::fixed_update, "FixedUpdate"};
    ActiveTickList update{kTickBitUpdate, &Messages::update, "Update"};
    ActiveTickList late_update{kTickBitLateUpdate, &Messages::late_update, "LateUpdate"};
    ActiveTickList on_render_object{kTickBitOnRenderObject, &Messages::on_render_object, "OnRenderObject"};
} g_tick_lists;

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
        g_tick_lists.on_render_object.add(mb, m.on_render_object, m.on_render_object_slot, m.on_render_object_prof);
}

// A script has just started: it joins the OnRenderObject list (it is in the others since it was enabled).
void note_tick_started(MonoBehaviour* mb) {
    if (!mb || !mb->enabled_active || !listed_alive(mb) || mb->persistent_asset || !mb->game_object ||
        mb->game_object->persistent_asset)
        return;
    Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
    if (!klass) {
        g_tick_lists.on_render_object.add(mb, nullptr, nullptr, nullptr);
        return;
    }
    const Messages& m = messages_of(klass);
    if (m.on_render_object)
        g_tick_lists.on_render_object.add(mb, m.on_render_object, m.on_render_object_slot, m.on_render_object_prof);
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

}  // namespace

void flush_graveyard_and_prune_ticks() {
    const uint64_t mb_gen = class_generation(ClassID::MonoBehaviour);
    g_tick_lists.fixed_update.prune_dead(mb_gen);
    g_tick_lists.update.prune_dead(mb_gen);
    g_tick_lists.late_update.prune_dead(mb_gen);
    g_tick_lists.on_render_object.prune_dead(mb_gen);
    flush_graveyard();
}

namespace {

inline bool active_script(MonoBehaviour* mb) {
    return mb && !mb->destroying && !mb->persistent_asset && mb->game_object && !mb->game_object->destroying &&
           active_in_hierarchy_for_scripts(mb->game_object);
}

inline bool active_and_enabled(MonoBehaviour* mb) { return active_script(mb) && mb->enabled; }

}  // namespace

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
bool send(MonoBehaviour* mb, const MethodInfo* method, const char* message, void** args,
          bool coroutine) {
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

namespace {

// Fast path for application messages.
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

}  // namespace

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

namespace {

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
        // An inactive child can become active before the destroy queue drains.
        // Clear enabled now so it can Awake without starting. send_disable
        // already limits OnDisable to scripts that actually became active.
        if (mb && !mb->destroying && mb->enabled) set_behaviour_enabled(mb, false);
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
    render::RenderForgetBatch render_forget_batch(ready.size() > 1);
    for (const PendingDestroy& pd : ready) {
        if (pd.timed)
            if (Object* o = find_object(pd.instance_id); o && !o->destroying) disable_scripts_for_destroy(o, true);
        if (Object* o = find_object(pd.instance_id); o && !o->destroying) destroy_immediate(o);
    }
}

}  // namespace

void collect_hierarchy(GameObject* root, std::vector<GameObject*>& out) {
    if (!root) return;
    out.push_back(root);
    if (Transform* t = root->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object) collect_hierarchy(ch->game_object, out);
    }
}

namespace {

// Normal and UnscaledTime Animators (animation/animation.h); AnimatePhysics ones step in FixedUpdate.
void update_animators() { anim::update(state.delta_time, state.unscaled_delta_time, state.time_scale); }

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
            const bool track_post_start = !g_post_start_prewarms.empty();
            const uint64_t tex_gen_before = track_post_start ? class_generation(ClassID::Texture2D) : 0;
            const uint64_t mat_gen_before = track_post_start ? class_generation(ClassID::Material) : 0;
            const uint64_t spr_gen_before = track_post_start ? class_generation(ClassID::Sprite) : 0;
            start_script(mb, where.c_str());
            if (track_post_start && !g_post_start_prewarms.empty() &&
                (class_generation(ClassID::Texture2D) != tex_gen_before ||
                 class_generation(ClassID::Material) != mat_gen_before ||
                 class_generation(ClassID::Sprite) != spr_gen_before)) {
                note_post_start_dirty_object(c.id);
            }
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
void send_all_impl(ActiveTickList& tick, const std::string& where) {
    const auto which = tick.which;
    const char* message = tick.message;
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

    uint32_t snap_rebind_gen = 0;
    DispatchList list = tick.get_snapshot(snap_rebind_gen);
#ifdef RADICAL_PHYSICS3D
    // Unity runs native ConstantForce after negative execution orders and before order zero.
    bool forces_pending = which == &Messages::fixed_update && physics3d::prepare_constant_forces();
    if (forces_pending && (!list || list->empty())) physics3d::apply_constant_forces();
#endif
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
    // A script enabled again during this pass (disabled and enabled, or its GameObject deactivated and activated)
    // waits for the next one, as in Unity: it left the list and joins it at the end.
    const uint32_t pass_enable_seq = g_enable_seq;

    for (const DispatchEntry& e : *list) {
        MonoBehaviour* mb = e.mb;
#ifdef RADICAL_PHYSICS3D
        if (forces_pending && mb->execution_order >= 0) {
            physics3d::apply_constant_forces();
            forces_pending = false;
        }
#endif
        if (!mb->enabled_active || mb->destroying || mb->destroyed || enable_seq_before(pass_enable_seq, mb->enable_seq))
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
                if (!sc && profile::scripts_timed())
                    sc = profile::script_counter(klass, class_assembly_name(klass), m.full_name.c_str(), message);
            }
            if (direct_lookup) direct_fn = direct_lookup(method);
        } else if constexpr (Profiled) {
            if (!sc && profile::scripts_timed()) [[unlikely]] {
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
            if (!exc && direct_lookup && direct_lookup(method)) {
                tick.mark_dirty();
            }
        }
        const bool ok = (exc == nullptr);
        report::note_message_end(slot, ok);
        if (!ok) [[unlikely]] {
            managed::log_invoke_exception(method, exc, report::message_slot_name(slot));
        }
        if (icalls::phase_generation() != phase_gen) [[unlikely]] {
            phase_gen = icalls::set_phase(phase_buf, phase_len);
        }
    }
#ifdef RADICAL_PHYSICS3D
    if (forces_pending) physics3d::apply_constant_forces();  // only negative-order scripts
#endif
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

struct VisBatchFrame {
    std::string saved_phase;
    bool has_saved_phase = false;
    const char* last_phase_ptr = nullptr;
    uint64_t last_phase_gen = 0;
};
std::vector<VisBatchFrame> g_vis_batch_stack;
std::optional<managed::DispatchScope> g_vis_batch_dispatch;

void visibility_batch_hook(bool begin) {
    if (begin) {
        if (g_vis_batch_stack.empty()) g_vis_batch_dispatch.emplace();
        g_vis_batch_stack.emplace_back();
    } else if (!g_vis_batch_stack.empty()) {
        VisBatchFrame frame = std::move(g_vis_batch_stack.back());
        g_vis_batch_stack.pop_back();
        if (g_vis_batch_stack.empty()) g_vis_batch_dispatch.reset();
        if (frame.has_saved_phase) icalls::set_phase(frame.saved_phase);
    }
}

void invoke_cached_void0(MonoBehaviour* mb, const Messages::CachedMsg& cm, const char* msg_name) {
    if (!cm.method || !mb || mb->destroyed) return;
    Il2CppObject* self = managed::wrapper_of(mb);
    if (!self) return;
    std::optional<profile::Scope> prof_sc;
    if (cm.prof) prof_sc.emplace(cm.prof);
    report::note_message_begin(cm.slot);
    if (!cm.is_coro) [[likely]] {
        auto invoke_direct = il2cpp::radical_invoke_direct_void0;
        void* dfn = cm.direct_fn;
        Il2CppException* exc = nullptr;
        if (dfn && invoke_direct) [[likely]] {
            exc = invoke_direct(dfn, self);
        } else {
            il2cpp::il2cpp_runtime_invoke(cm.method, self, nullptr, &exc);
            if (!exc && il2cpp::radical_method_direct_void0) {
                cm.direct_fn = il2cpp::radical_method_direct_void0(cm.method);
            }
        }
        const bool ok = (exc == nullptr);
        report::note_message(cm.slot, ok);
        if (!ok) [[unlikely]] {
            managed::log_invoke_exception(cm.method, exc, report::message_slot_name(cm.slot));
        }
    } else {
        const int32_t mb_id = mb->instance_id;
        Il2CppObject* ret = nullptr;
        const bool ok = managed::invoke(cm.method, self, nullptr, report::message_slot_name(cm.slot), &ret);
        report::note_message(cm.slot, ok);
        if (ok && ret) start_message_coroutine(mb_id, ret, msg_name);
    }
}

// Only the per-camera callback requires enabled scripts. Snapshot recipients before any can mutate the object.
void send_visibility_message(GameObject* go, render::VisibilityMessage which) {
    const bool will_render = which == render::VisibilityMessage::WillRenderObject;
    const bool visible = which == render::VisibilityMessage::BecameVisible;
    const Messages::CachedMsg Messages::*cm_member = will_render ? &Messages::will_render_msg
                                                     : visible   ? &Messages::became_visible_msg
                                                                 : &Messages::became_invisible_msg;
    const char* name = will_render ? "OnWillRenderObject" : visible ? "OnBecameVisible" : "OnBecameInvisible";
    if (!go || go->is_destroyed()) return;
    const bool need_cache = !go->visibility_msg_checked();
    if (!need_cache && (will_render ? !go->may_have_will_render() : !go->may_have_became_vis())) return;
    int32_t ids[16];
    std::vector<int32_t> more;
    size_t n = 0;
    MonoBehaviour* first_mb = nullptr;
    const Messages* first_msgs = nullptr;
    bool all_bound = true;
    bool any_will_render = false;
    bool any_became = false;
    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroyed) continue;
        auto* mb = static_cast<MonoBehaviour*>(c);
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) {
            all_bound = false;
            continue;
        }
        const Messages& msgs = messages_of(klass);
        if (need_cache) {
            if (msgs.on_will_render_object) any_will_render = true;
            if (msgs.on_became_visible || msgs.on_became_invisible) any_became = true;
        }
        if (!(msgs.*cm_member).method) continue;
        if (n == 0) {
            first_mb = mb;
            first_msgs = &msgs;
        }
        if (n < 16) ids[n++] = mb->instance_id;
        else more.push_back(mb->instance_id);
    }
    if (need_cache && all_bound) go->set_visibility_msg_cache(any_will_render, any_became);
    if (n == 0) return;

    const bool batched = !g_vis_batch_stack.empty();
    std::string local_saved;
    bool has_local_saved = false;
    const char* local_phase_ptr = nullptr;
    uint64_t local_phase_gen = 0;
    auto deliver_mb = [&](MonoBehaviour* mb, const Messages& msgs) {
        if (!mb || mb->destroyed || (will_render && !active_and_enabled(mb))) return;
        const Messages::CachedMsg& cm = msgs.*cm_member;
        if (!cm.method) return;
        if (batched) {
            VisBatchFrame& frame = g_vis_batch_stack.back();
            if (!frame.has_saved_phase) {
                frame.saved_phase = icalls::current_phase();
                frame.has_saved_phase = true;
            }
            if (frame.last_phase_ptr != cm.phase.c_str() || icalls::phase_generation() != frame.last_phase_gen) {
                frame.last_phase_gen = icalls::set_phase(cm.phase);
                frame.last_phase_ptr = cm.phase.c_str();
            }
        } else {
            if (!has_local_saved) {
                local_saved = icalls::current_phase();
                has_local_saved = true;
            }
            if (local_phase_ptr != cm.phase.c_str() || icalls::phase_generation() != local_phase_gen) {
                local_phase_gen = icalls::set_phase(cm.phase);
                local_phase_ptr = cm.phase.c_str();
            }
        }
        invoke_cached_void0(mb, cm, name);
    };
    if (n == 1 && more.empty()) {
        deliver_mb(first_mb, *first_msgs);
    } else {
        auto deliver_id = [&](int32_t id) {
            MonoBehaviour* mb = live_mono_behaviour(id);
            if (!mb || mb->destroyed || (will_render && !active_and_enabled(mb))) return;
            Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
            if (!klass) return;
            deliver_mb(mb, messages_of(klass));
        };
        for (size_t i = 0; i < n; i++) deliver_id(ids[i]);
        for (int32_t id : more) deliver_id(id);
    }
    if (has_local_saved) icalls::set_phase(local_saved);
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
            managed::invoke_dn2cpp_delegate(del, invoke_name, w);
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
    auto dispatch_camera_message = [&](Camera* cam, const Messages::CachedMsg Messages::*cm_member,
                                       const char* msg_name) {
        if (camera_gone(cam) || !active_in_hierarchy(cam->game_object)) return;
        cam_mb_ids.clear();
        MonoBehaviour* first_mb = nullptr;
        const Messages* first_msgs = nullptr;
        for (Component* c : cam->game_object->components) {
            if (c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (!mb->enabled || !mb->did_start || mb->destroying || mb->destroyed) continue;
            const Messages& msgs = messages_of(mb->managed_class);
            if ((msgs.*cm_member).method != nullptr) {
                if (cam_mb_ids.empty()) {
                    first_mb = mb;
                    first_msgs = &msgs;
                }
                cam_mb_ids.push_back(mb->instance_id);
            }
        }
        if (cam_mb_ids.empty()) return;
        managed::DispatchScope dispatch_scope;
        const std::string phase = label(cam) + " " + msg_name;
        uint64_t phase_gen = icalls::set_phase(phase);
        if (cam_mb_ids.size() == 1) {
            invoke_cached_void0(first_mb, (*first_msgs).*cm_member, msg_name);
            return;
        }
        for (int32_t id : cam_mb_ids) {
            if (camera_gone(cam)) return;
            MonoBehaviour* mb = live_mono_behaviour(id);
            if (!mb || !active_and_enabled(mb)) continue;
            const Messages::CachedMsg& cm = messages_of(mb->managed_class).*cm_member;
            if (!cm.method) continue;
            if (icalls::phase_generation() != phase_gen) phase_gen = icalls::set_phase(phase);
            invoke_cached_void0(mb, cm, msg_name);
        }
    };
    render::CameraHooks hooks;
    hooks.pre_cull = [&](Camera* cam) {
        fire_camera_callback(cam, g_camera_cbs.on_pre_cull, g_camera_cbs.fire_pre_cull, "onPreCull",
                             "Camera.FireOnPreCull");
        dispatch_camera_message(cam, &Messages::pre_cull_msg, "OnPreCull");
    };
    hooks.pre_render = [&](Camera* cam) {
        anim::apply_newly_visible_humanoids();
        fire_camera_callback(cam, g_camera_cbs.on_pre_render, g_camera_cbs.fire_pre_render, "onPreRender",
                             "Camera.FireOnPreRender");
        dispatch_camera_message(cam, &Messages::pre_render_msg, "OnPreRender");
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
            profile::Counter* prof = e.prof_counter;
            if (!method) [[unlikely]] {
                Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
                if (!klass) continue;
                const Messages& m = messages_of(klass);
                method = m.on_render_object;
                if (!method) continue;
                slot = m.on_render_object_slot;
                prof = m.on_render_object_prof;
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
            std::optional<profile::Scope> prof_sc;
            if (prof) prof_sc.emplace(prof);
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
        dispatch_camera_message(cam, &Messages::post_render_msg, "OnPostRender");
    };
    hooks.image_effect_count = [&](Camera* cam) {
        if (camera_gone(cam) || !active_in_hierarchy(cam->game_object)) return 0;
        int n = 0;
        for (Component* c : cam->game_object->components) {
            if (c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (mb->enabled && mb->did_start && !mb->destroying && !mb->destroyed &&
                messages_of(mb->managed_class).on_render_image)
                n++;
        }
        return n;
    };
    hooks.image_effect = [&](Camera* cam, int index, render::RenderTexture* src, render::RenderTexture* dst) {
        if (camera_gone(cam) || !active_in_hierarchy(cam->game_object)) return;
        int n = 0;
        MonoBehaviour* target = nullptr;
        const Messages::CachedMsg* cm = nullptr;
        for (Component* c : cam->game_object->components) {
            if (c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (!mb->enabled || !mb->did_start || mb->destroying || mb->destroyed) continue;
            const Messages::CachedMsg& m = messages_of(mb->managed_class).render_image_msg;
            if (!m.method) continue;
            if (n++ == index) {
                target = mb;
                cm = &m;
                break;
            }
        }
        if (!target || !cm) return;
        // Destination null: the screen.
        Il2CppObject* self = managed::wrapper_of(target);
        if (!self) return;
        void* args[2] = {managed::wrapper_of(src), managed::wrapper_of(dst)};
        const std::string phase = label(cam) + " OnRenderImage";
        uint64_t phase_gen = icalls::set_phase(phase);
        std::optional<profile::Scope> prof_sc;
        if (cm->prof) prof_sc.emplace(cm->prof);
        report::note_message_begin(cm->slot);
        const bool ok = managed::invoke(cm->method, self, args, report::message_slot_name(cm->slot));
        report::note_message(cm->slot, ok);
        if (icalls::phase_generation() != phase_gen) icalls::set_phase(phase);
    };
    render::render_frame_cameras(cams, hooks, where);
}

void probe_progress(const std::string& when) { report::probe(when); }

// Unity sends OnApplicationQuit even to disabled behaviours on active GameObjects.
void send_application_message(const MethodInfo* Messages::*which, const char* message, const std::string& where,
                              bool value = false) {
    const bool quitting = which == &Messages::on_application_quit;
    DispatchList list = scripts_with(which, message);
    if (list->empty()) return;
    std::string phase;
    bool phase_set = false;
    uint64_t phase_gen = 0;
    for (const DispatchEntry& e : *list) {
        MonoBehaviour* mb = e.mb;
        if (!listed_alive(mb) || !active_script(mb) || (!quitting && !mb->enabled)) continue;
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
        send_fast(mb, m, slot, phase, phase_gen, quitting ? nullptr : args);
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
        send_application_message(&Messages::on_application_focus, "OnApplicationFocus", where, false);
        if (pauses) send_application_message(&Messages::on_application_pause, "OnApplicationPause", where, true);
    } else {
        if (pauses && !first) send_application_message(&Messages::on_application_pause, "OnApplicationPause", where, false);
        send_application_message(&Messages::on_application_focus, "OnApplicationFocus", where, true);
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

MessageNumericKind numeric_kind_from_type_enum(int type_enum) {
    switch (type_enum) {
        case IL2CPP_TYPE_I1: return MessageNumericKind::I1;
        case IL2CPP_TYPE_U1: return MessageNumericKind::U1;
        case IL2CPP_TYPE_I2: return MessageNumericKind::I2;
        case IL2CPP_TYPE_U2: return MessageNumericKind::U2;
        case IL2CPP_TYPE_I4: return MessageNumericKind::I4;
        case IL2CPP_TYPE_U4: return MessageNumericKind::U4;
        case IL2CPP_TYPE_I8: return MessageNumericKind::I8;
        case IL2CPP_TYPE_U8: return MessageNumericKind::U8;
        case IL2CPP_TYPE_R4: return MessageNumericKind::R4;
        case IL2CPP_TYPE_R8: return MessageNumericKind::R8;
        default: return MessageNumericKind::None;
    }
}

MessageNumericKind numeric_kind_of(const Il2CppType* type, Il2CppClass* klass, bool& is_enum) {
    is_enum = false;
    if (!il2cpp::il2cpp_type_get_type) return MessageNumericKind::None;
    if (!type && klass && il2cpp::il2cpp_class_get_type) type = il2cpp::il2cpp_class_get_type(klass);
    if (!type) return MessageNumericKind::None;
    const int te = il2cpp::il2cpp_type_get_type(type);
    if (MessageNumericKind k = numeric_kind_from_type_enum(te); k != MessageNumericKind::None) return k;
    if (te == IL2CPP_TYPE_VALUETYPE) {
        if (!klass && il2cpp::il2cpp_class_from_type) klass = il2cpp::il2cpp_class_from_type(type);
        if (klass && il2cpp::il2cpp_class_is_enum && il2cpp::il2cpp_class_is_enum(klass) &&
            il2cpp::il2cpp_class_enum_basetype) {
            if (const Il2CppType* base = il2cpp::il2cpp_class_enum_basetype(klass)) {
                MessageNumericKind bk = numeric_kind_from_type_enum(il2cpp::il2cpp_type_get_type(base));
                if (bk != MessageNumericKind::None) {
                    is_enum = true;
                    return bk;
                }
            }
        }
    }
    return MessageNumericKind::None;
}

template <typename Dst, typename Src>
Dst convert_numeric_scalar(Src v) {
    if constexpr (std::is_floating_point_v<Src> && std::is_integral_v<Dst>) {
        if (std::isnan(v)) return Dst{0};
        const Src t = std::trunc(v);
        if constexpr (std::is_signed_v<Dst>) {
            if constexpr (sizeof(Dst) == 8) {
                // -2^63 is exact in both float and double; +2^63 is exact and 1 above INT64_MAX.
                constexpr Src lo = static_cast<Src>(-0x1p63);
                constexpr Src hi = static_cast<Src>(0x1p63);
                if (t <= lo) return std::numeric_limits<Dst>::min();
                if (t >= hi) return std::numeric_limits<Dst>::max();
                return static_cast<Dst>(t);
            } else if constexpr (sizeof(Dst) == 4 && std::is_same_v<Src, float>) {
                // -2^31 is exact in float; +2^31 is exact and 1 above INT32_MAX.
                constexpr float lo = -0x1p31f;
                constexpr float hi = 0x1p31f;
                if (t <= lo) return std::numeric_limits<Dst>::min();
                if (t >= hi) return std::numeric_limits<Dst>::max();
                return static_cast<Dst>(t);
            } else {
                constexpr Src lo = static_cast<Src>(std::numeric_limits<Dst>::min());
                constexpr Src hi = static_cast<Src>(std::numeric_limits<Dst>::max());
                if (t <= lo) return std::numeric_limits<Dst>::min();
                if (t >= hi) return std::numeric_limits<Dst>::max();
                return static_cast<Dst>(t);
            }
        } else {
            if (t <= Src{0}) return Dst{0};
            if constexpr (sizeof(Dst) == 8) {
                constexpr Src hi = static_cast<Src>(0x1p64);
                if (t >= hi) return std::numeric_limits<Dst>::max();
                return static_cast<Dst>(t);
            } else if constexpr (sizeof(Dst) == 4 && std::is_same_v<Src, float>) {
                constexpr float hi = 0x1p32f;
                if (t >= hi) return std::numeric_limits<Dst>::max();
                return static_cast<Dst>(t);
            } else {
                constexpr Src hi = static_cast<Src>(std::numeric_limits<Dst>::max());
                if (t >= hi) return std::numeric_limits<Dst>::max();
                return static_cast<Dst>(t);
            }
        }
    } else if constexpr (std::is_same_v<Src, double> && std::is_same_v<Dst, float>) {
        if (std::isnan(v)) return std::numeric_limits<float>::quiet_NaN();
        if (v > static_cast<double>(std::numeric_limits<float>::max()))
            return std::numeric_limits<float>::infinity();
        if (v < -static_cast<double>(std::numeric_limits<float>::max()))
            return -std::numeric_limits<float>::infinity();
        return static_cast<float>(v);
    } else {
        return static_cast<Dst>(v);
    }
}

template <typename Src>
void coerce_numeric_from(Src src, MessageNumericKind dst_kind, void* dst) {
    auto write = [dst](auto val) { std::memcpy(dst, &val, sizeof(val)); };
    switch (dst_kind) {
        case MessageNumericKind::I1: write(convert_numeric_scalar<int8_t>(src)); break;
        case MessageNumericKind::U1: write(convert_numeric_scalar<uint8_t>(src)); break;
        case MessageNumericKind::I2: write(convert_numeric_scalar<int16_t>(src)); break;
        case MessageNumericKind::U2: write(convert_numeric_scalar<uint16_t>(src)); break;
        case MessageNumericKind::I4: write(convert_numeric_scalar<int32_t>(src)); break;
        case MessageNumericKind::U4: write(convert_numeric_scalar<uint32_t>(src)); break;
        case MessageNumericKind::I8: write(convert_numeric_scalar<int64_t>(src)); break;
        case MessageNumericKind::U8: write(convert_numeric_scalar<uint64_t>(src)); break;
        case MessageNumericKind::R4: write(convert_numeric_scalar<float>(src)); break;
        case MessageNumericKind::R8: write(convert_numeric_scalar<double>(src)); break;
        case MessageNumericKind::None: break;
    }
}

void coerce_numeric(MessageNumericKind src_kind, MessageNumericKind dst_kind, const void* src, void* dst) {
    auto read_and_convert = [&](auto tag) {
        using Src = decltype(tag);
        Src v{};
        std::memcpy(&v, src, sizeof(Src));
        coerce_numeric_from(v, dst_kind, dst);
    };
    switch (src_kind) {
        case MessageNumericKind::I1: read_and_convert(int8_t{}); break;
        case MessageNumericKind::U1: read_and_convert(uint8_t{}); break;
        case MessageNumericKind::I2: read_and_convert(int16_t{}); break;
        case MessageNumericKind::U2: read_and_convert(uint16_t{}); break;
        case MessageNumericKind::I4: read_and_convert(int32_t{}); break;
        case MessageNumericKind::U4: read_and_convert(uint32_t{}); break;
        case MessageNumericKind::I8: read_and_convert(int64_t{}); break;
        case MessageNumericKind::U8: read_and_convert(uint64_t{}); break;
        case MessageNumericKind::R4: read_and_convert(float{}); break;
        case MessageNumericKind::R8: read_and_convert(double{}); break;
        case MessageNumericKind::None: break;
    }
}

struct MessageReceiver {
    const MethodInfo* method = nullptr;
    bool with_arg = false;  // pass the value
    MessageArgPlan arg{};
};

// The script's method for SendMessage(name, value), by class level from the most derived up to MonoBehaviour, as
// Unity looks it up: Unity caches a single method slot per name by scanning methods in declaration order at each
// class level (derived to base), so the first 0- or 1-parameter method of that name decides (overloading is not
// supported by SendMessage). If that method takes 0 parameters, it is invoked ignoring any value; if it takes 1
// parameter, a null value logs Unity's "requires 1" error and a non-null value is passed when assignable or
// numerically coercible (e.g. boxed Single -> Int32).
const MessageReceiver& message_receiver(Il2CppClass* klass, const std::string& name, Il2CppClass* value_class) {
    using Key = std::tuple<Il2CppClass*, std::string, Il2CppClass*>;
    static std::map<Key, MessageReceiver> cache;
    const Key key{klass, name, value_class};
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const MethodInfo* first = first_message_receiver(klass, name.c_str());
    MessageReceiver r;
    if (first) {
        if (il2cpp::il2cpp_method_get_param_count(first) == 0) {
            r.method = first;
        } else if (!value_class) {
            RERROR_ONCE_KEY("Debug", name.c_str(),
                            "Failed to call function %s of class %s\nCalling function %s with no parameters but the "
                            "function requires 1.",
                            name.c_str(), managed::class_full_name(klass).c_str(), name.c_str());
        } else {
            const Il2CppType* param_type = il2cpp::il2cpp_method_get_param(first, 0);
            Il2CppClass* param_class = param_type ? il2cpp::il2cpp_class_from_type(param_type) : nullptr;
            const MessageArgPlan plan = plan_message_arg(param_type, param_class, value_class);
            if (plan.valid) {
                r.method = first;
                r.with_arg = true;
                r.arg = plan;
            }
        }
    }
    return cache.emplace(key, r).first->second;
}

}  // namespace

MessageArgPlan plan_message_arg(const Il2CppType* param_type, Il2CppClass* param_class, Il2CppClass* value_class) {
    MessageArgPlan plan;
    if (!value_class) return plan;
    if (param_class && managed::is_subclass(value_class, param_class)) {
        plan.valid = true;
        plan.value_type = il2cpp::il2cpp_class_is_valuetype(param_class);
        return plan;
    }
    bool src_is_enum = false;
    bool dst_is_enum = false;
    const MessageNumericKind src_num = numeric_kind_of(nullptr, value_class, src_is_enum);
    const MessageNumericKind dst_num = numeric_kind_of(param_type, param_class, dst_is_enum);
    if (src_num != MessageNumericKind::None && dst_num != MessageNumericKind::None && !(src_is_enum && dst_is_enum)) {
        plan.valid = true;
        plan.value_type = true;
        plan.src_numeric = src_num;
        plan.dst_numeric = dst_num;
    }
    return plan;
}

bool prepare_message_arg(const MessageArgPlan& plan, Il2CppObject* value, CoercedArgStorage& storage, void** out_arg) {
    if (!plan.valid || !out_arg) return false;
    if (plan.src_numeric != MessageNumericKind::None) {
        if (!value || !il2cpp::il2cpp_object_unbox) return false;
        const void* raw = il2cpp::il2cpp_object_unbox(value);
        if (!raw) return false;
        coerce_numeric(plan.src_numeric, plan.dst_numeric, raw, storage.bytes);
        *out_arg = storage.bytes;
        return true;
    }
    if (plan.value_type) {
        if (!value || !il2cpp::il2cpp_object_unbox) return false;
        void* raw = il2cpp::il2cpp_object_unbox(value);
        if (!raw) return false;
        *out_arg = raw;
        return true;
    }
    *out_arg = value;
    return true;
}

// Unity delivers this in component order on each active GameObject, including disabled
// components and DontDestroyOnLoad objects. Callbacks can change the component lists.
void dispatch_on_level_was_loaded(int32_t build_index) {
    std::vector<std::pair<int32_t, const MethodInfo*>> receivers;
    for (Object* obj : objects_of_class_raw(ClassID::GameObject)) {
        auto* go = static_cast<GameObject*>(obj);
        if (!active_in_hierarchy_for_scripts(go) || go->destroying) continue;
        for (Component* c : go->components) {
            if (!c || c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (!listed_alive(mb) || mb->persistent_asset) continue;
            if (const MethodInfo* method = messages_of(mb->managed_class).on_level_was_loaded)
                receivers.emplace_back(mb->instance_id, method);
        }
    }
    icalls::PhaseScope guard("LoadScene OnLevelWasLoaded");
    for (auto [id, method] : receivers) {
        MonoBehaviour* mb = live_mono_behaviour(id);
        if (!active_script(mb)) continue;
        void* args[] = {&build_index};
        send(mb, method, "OnLevelWasLoaded", il2cpp::il2cpp_method_get_param_count(method) ? args : nullptr, true);
    }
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
            auto* mb = fast_object_cast<MonoBehaviour>(find_object(id));
            if (!mb || mb->destroying || !mb->managed_class.load()) continue;
            const MessageReceiver& r = message_receiver(mb->managed_class.load(), name, value_class);
            if (!r.method) continue;
            CoercedArgStorage coerced;
            void* args[1] = {nullptr};
            if (r.with_arg && !prepare_message_arg(r.arg, value, coerced, &args[0])) continue;
            received = true;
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
    ObjectSnapshot candidates = objects_with_tag_id(uint16_t(want));
    if (want > 0) out.reserve(candidates.size());
    for (Object* o : candidates) {
        auto* go = static_cast<GameObject*>(o);
        if (!go->destroying && !go->persistent_asset && int32_t(go->tag_id()) == want && active_in_hierarchy(go))
            out.push_back(go);
    }
    if (out.size() > 1) {
        std::sort(out.begin(), out.end(),
                  [](const GameObject* a, const GameObject* b) { return a->instance_id < b->instance_id; });
    }
    return out;
}

GameObject* find_game_object_with_tag(const std::string& tag) {
    const int32_t want = find_tag_id(tag);
    if (want < 0) return nullptr;
    GameObject* best = nullptr;
    ObjectSnapshot candidates = objects_with_tag_id(uint16_t(want));
    for (Object* o : candidates) {
        auto* go = static_cast<GameObject*>(o);
        if (!go->destroying && !go->persistent_asset && int32_t(go->tag_id()) == want && active_in_hierarchy(go)) {
            if (!best || go->instance_id < best->instance_id) best = go;
        }
    }
    return best;
}

namespace {
struct PhysicsMessage {
    const MethodInfo* method = nullptr;
    report::MessageSlot* slot = nullptr;
    profile::Counter* prof = nullptr;
    bool with_arg = false;
    bool is_coroutine = false;
};

constexpr int kPhysicsMessageCount = 12;
constexpr const char* kPhysicsMessageNames[kPhysicsMessageCount] = {
    "OnTriggerEnter2D", "OnTriggerStay2D", "OnTriggerExit2D",
    "OnCollisionEnter2D", "OnCollisionStay2D", "OnCollisionExit2D",
    "OnTriggerEnter", "OnTriggerStay", "OnTriggerExit",
    "OnCollisionEnter", "OnCollisionStay", "OnCollisionExit",
};

int physics_message_index(const char* message) {
    if (!message || message[0] != 'O' || message[1] != 'n') return -1;
    // Fast dispatch on 3rd char ('T' vs 'C') to avoid scanning all 12 names.
    const int base = (message[2] == 'T') ? 0 : (message[2] == 'C' ? 3 : -1);
    if (base < 0) return -1;
    for (int j = 0; j < 3; j++) {
        if (std::strcmp(message, kPhysicsMessageNames[base + j]) == 0) return base + j;
        if (std::strcmp(message, kPhysicsMessageNames[base + 6 + j]) == 0) return base + 6 + j;
    }
    return -1;
}

struct ClassPhysicsMessages {
    PhysicsMessage msg[kPhysicsMessageCount];
    uint16_t mask = 0;
};

struct PhysicsDirectSlot {
    Il2CppClass* klass = nullptr;
    const ClassPhysicsMessages* entry = nullptr;
};

std::unordered_map<Il2CppClass*, ClassPhysicsMessages>& physics_class_cache() {
    static std::unordered_map<Il2CppClass*, ClassPhysicsMessages> cache;
    return cache;
}

std::map<std::pair<Il2CppClass*, std::string>, PhysicsMessage>& physics_other_cache() {
    static std::map<std::pair<Il2CppClass*, std::string>, PhysicsMessage> cache;
    return cache;
}

PhysicsDirectSlot g_physics_direct_slots[256];
il2cpp::il2cpp_class_get_methods_fn g_physics_cache_api = nullptr;

void clear_physics_message_caches() {
    physics_class_cache().clear();
    physics_other_cache().clear();
    for (auto& s : g_physics_direct_slots) s = {};
    g_physics_cache_api = il2cpp::il2cpp_class_get_methods;
}

void populate_physics_message(Il2CppClass* klass, const std::string& full_name, const char* asm_name,
                              const char* msg_name, PhysicsMessage& f) {
    if ((f.method = find_message(klass, msg_name, 1))) f.with_arg = true;
    else f.method = find_message(klass, msg_name, 0);
    if (!f.method) return;
    f.is_coroutine = returns_enumerator(f.method);
    f.slot = report::message_slot(full_name + "." + msg_name);
    if (profile::enabled()) f.prof = profile::script_counter(klass, asm_name, full_name.c_str(), msg_name);
}

const ClassPhysicsMessages& class_physics_messages(Il2CppClass* klass) {
    if (g_physics_cache_api != il2cpp::il2cpp_class_get_methods) clear_physics_message_caches();
    auto& cache = physics_class_cache();
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    ClassPhysicsMessages entry;
    const std::string full_name = managed::class_full_name(klass);
    const char* asm_name = profile::enabled() ? class_assembly_name(klass) : "";
    for (int i = 0; i < kPhysicsMessageCount; i++) {
        populate_physics_message(klass, full_name, asm_name, kPhysicsMessageNames[i], entry.msg[i]);
        if (entry.msg[i].method) entry.mask |= uint16_t(1u << i);
    }
    return cache.emplace(klass, entry).first->second;
}

// Direct-mapped main-thread cache for ClassPhysicsMessages* (node-based unordered_map keeps entry pointers stable).
// Physics2D and Physics3D read both the bitmask and the resolved MethodInfo/MessageSlot on every contact;
// this avoids hash lookups and std::string allocations on the hot path.
const ClassPhysicsMessages* class_physics_entry(Il2CppClass* klass) {
    if (g_physics_cache_api != il2cpp::il2cpp_class_get_methods) clear_physics_message_caches();
    const uintptr_t k = reinterpret_cast<uintptr_t>(klass);
    PhysicsDirectSlot& s = g_physics_direct_slots[((k >> 4) ^ (k >> 12)) & 255u];
    if (s.klass != klass) {
        s.entry = &class_physics_messages(klass);
        s.klass = klass;
    }
    return s.entry;
}

const PhysicsMessage& physics_message_other(Il2CppClass* klass, const char* message) {
    if (g_physics_cache_api != il2cpp::il2cpp_class_get_methods) clear_physics_message_caches();
    auto& cache = physics_other_cache();
    auto key = std::make_pair(klass, std::string(message));
    auto it = cache.find(key);
    if (it == cache.end()) {
        PhysicsMessage f;
        const std::string full_name = managed::class_full_name(klass);
        const char* asm_name = profile::enabled() ? class_assembly_name(klass) : "";
        populate_physics_message(klass, full_name, asm_name, message, f);
        it = cache.emplace(std::move(key), f).first;
    }
    return it->second;
}

// A physics message's overload on a class: one parameter first, else none (cached).
const PhysicsMessage& physics_message(Il2CppClass* klass, const char* message) {
    const int idx = physics_message_index(message);
    if (idx >= 0) return class_physics_entry(klass)->msg[idx];
    return physics_message_other(klass, message);
}

void send_physics_message_impl(GameObject* go, int idx, const char* message, Il2CppObject* arg) {
    if (!go || go->destroyed || go->destroying || go->persistent_asset) return;
    struct Entry {
        MonoBehaviour* mb;
        int32_t id;
        const PhysicsMessage* msg;
    };
    constexpr size_t kStackCap = 16;
    Entry stack_buf[kStackCap];
    std::vector<Entry> overflow;
    size_t count = 0;

    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroying) continue;
        auto* mb = static_cast<MonoBehaviour*>(c);
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) continue;
        const PhysicsMessage& m = (idx >= 0) ? class_physics_entry(klass)->msg[idx]
                                             : physics_message_other(klass, message);
        if (!m.method) continue;
        const Entry e{mb, mb->instance_id, &m};
        if (count < kStackCap) stack_buf[count] = e;
        else overflow.push_back(e);
        count++;
    }
    if (count == 0) return;

    managed::DispatchScope dispatch_scope;
    icalls::PhaseScope phase_guard;
    const uint64_t epoch0 = graveyard_flush_epoch();
    void* args[1] = {arg};
    for (size_t i = 0; i < count; i++) {
        const Entry& e = (i < kStackCap) ? stack_buf[i] : overflow[i - kStackCap];
        MonoBehaviour* mb = resolve_mb_fast(e.mb, e.id, epoch0);
        if (!mb || mb->destroying || !mb->did_awake || !mb->game_object) continue;
        Il2CppObject* self = managed::wrapper_of(mb);
        if (!self) continue;
        const PhysicsMessage& m = *e.msg;
        const char* what = report::message_slot_name(m.slot);
        icalls::set_phase(what, m.slot ? m.slot->name.size() : 0);
        profile::Scope timed(m.prof);
        report::note_message_begin(m.slot);
        Il2CppObject* ret = nullptr;
        const bool ok = managed::invoke(m.method, self, m.with_arg ? args : nullptr, what,
                                        m.is_coroutine ? &ret : nullptr);
        report::note_message(m.slot, ok);
        if (ok && m.is_coroutine) start_message_coroutine(e.id, ret, message);
    }
}

uint16_t physics_all_message_mask(const GameObject* go) {
    if (!go || go->destroyed || go->destroying || go->persistent_asset) return 0;
    uint16_t mask = 0;
    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroying) continue;
        if (Il2CppClass* klass = c->managed_class.load(std::memory_order_acquire))
            mask |= class_physics_entry(klass)->mask;
    }
    return mask;
}
}  // namespace

void reset_physics_message_cache_for_test() { clear_physics_message_caches(); }

// An inactive GameObject's scripts count (send_physics_message).
uint8_t physics_message_mask(const GameObject* go) {
    return uint8_t(physics_all_message_mask(go) & 0x3Fu);
}

uint8_t physics3d_message_mask(const GameObject* go) {
    return uint8_t((physics_all_message_mask(go) >> 6) & 0x3Fu);
}

bool has_physics_message(const GameObject* go, const char* message) {
    const int idx = physics_message_index(message);
    if (idx >= 0) return (physics_all_message_mask(go) & uint16_t(1u << idx)) != 0;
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
    if (!message) return;
    send_physics_message_impl(go, physics_message_index(message), message, arg);
}

void send_physics_message(GameObject* go, Physics2DMessage message, Il2CppObject* arg) {
    const int idx = int(message);
    if (idx < 0 || idx >= 6) return;
    send_physics_message_impl(go, idx, kPhysicsMessageNames[idx], arg);
}

void send_physics_message(GameObject* go, Physics3DMessage message, Il2CppObject* arg) {
    const int idx = 6 + int(message);
    if (idx < 6 || idx >= 12) return;
    send_physics_message_impl(go, idx, kPhysicsMessageNames[idx], arg);
}

namespace detail {
HierarchyMessageObserver g_hierarchy_observer = nullptr;
}  // namespace detail

namespace {
struct HierarchyMethodEntry {
    const MethodInfo* method = nullptr;
    std::string phase;
    report::MessageSlot* slot = nullptr;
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
    if (std::strcmp(message, "OnTransformChildrenChanged") == 0) {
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
    if (entry.method) {
        entry.phase = managed::class_full_name(klass) + "." + message;
        entry.slot = report::message_slot(entry.phase);
    }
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

namespace {
// Unity's OnTransformParentChanged reaches every script in the moved subtree (parents first), including disabled,
// inactive, never-awakened, persistent-asset, and OnDisable-phase destroying scripts (blocked only once OnDestroy
// locks reparenting or the object is retired).
template <bool kObserved>
void deliver_transform_parent_changed(const std::vector<int32_t>& ids,
                                      std::unordered_map<Il2CppClass*, HierarchyMethodEntry>& map) {
    static constexpr const char* kMsg = "OnTransformParentChanged";
    for (int32_t id : ids) {
        MonoBehaviour* mb = live_mono_behaviour(id);
        if (!mb || mb->destroyed || !mb->game_object || mb->game_object->destroyed ||
            mb->game_object->destroy_reparent_locked)
            continue;
        if constexpr (kObserved) detail::g_hierarchy_observer(id, kMsg);
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) continue;
        const HierarchyMethodEntry& entry = hierarchy_method_entry(map, klass, kMsg);
        if (!entry.method) continue;
        icalls::set_phase(entry.phase);
        send_slot(mb, entry.method, entry.slot);
    }
}

void send_transform_parent_changed(GameObject* root) {
    if (!root || root->destroyed || root->destroy_reparent_locked) return;
    if (!g_unloading_scenes.empty() && g_unloading_scenes.count(root->scene_handle)) return;
    static constexpr const char* kMsg = "OnTransformParentChanged";
    auto& map = hierarchy_method_map(kMsg);
    HierarchyIdScratchScope scratch;
    if (detail::g_hierarchy_observer) collect_hierarchy_mb_ids<true>(root, map, kMsg, scratch.ids);
    else collect_hierarchy_mb_ids<false>(root, map, kMsg, scratch.ids);
    if (scratch.ids.empty()) return;
    struct PhaseGuard {
        std::string saved = icalls::current_phase();
        ~PhaseGuard() { icalls::set_phase(saved); }
    } guard;
    if (detail::g_hierarchy_observer) deliver_transform_parent_changed<true>(scratch.ids, map);
    else deliver_transform_parent_changed<false>(scratch.ids, map);
}
}  // namespace

void send_transform_children_changed(GameObject* parent) {
    if (!parent || parent->destroyed || parent->destroying) return;
    if (!g_unloading_scenes.empty() && g_unloading_scenes.count(parent->scene_handle)) return;
    static constexpr const char* kMsg = "OnTransformChildrenChanged";
    auto& map = hierarchy_method_map(kMsg);
    const bool observed = detail::g_hierarchy_observer != nullptr;

    // Fast pre-check so parents without an OnTransformChildrenChanged handler pay zero phase-guard overhead.
    size_t first_idx = parent->components.size();
    for (size_t i = 0; i < parent->components.size(); ++i) {
        Component* c = parent->components[i];
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroyed || c->destroying) continue;
        if (!observed) {
            Il2CppClass* klass = static_cast<MonoBehaviour*>(c)->managed_class.load(std::memory_order_acquire);
            if (!klass || !hierarchy_method_entry(map, klass, kMsg).method) continue;
        }
        first_idx = i;
        break;
    }
    if (first_idx >= parent->components.size()) return;

    struct PhaseGuard {
        std::string saved = icalls::current_phase();
        ~PhaseGuard() { icalls::set_phase(saved); }
    } guard;

    // Iterate parent->components by live index (re-resolving parent after each callback), matching Unity 6000.3:
    // a newly added listener is invoked in the same dispatch, and self-removal shifts subsequent components left.
    const int32_t parent_id = parent->instance_id;
    for (size_t i = first_idx;; ++i) {
        GameObject* p = live_game_object(parent_id);
        if (!p || p->destroyed || p->destroying) break;
        if (i >= p->components.size()) break;
        Component* c = p->components[i];
        if (!c || c->class_id != ClassID::MonoBehaviour || c->destroyed || c->destroying) continue;
        auto* mb = static_cast<MonoBehaviour*>(c);
        if (observed) detail::g_hierarchy_observer(mb->instance_id, kMsg);
        Il2CppClass* klass = mb->managed_class.load(std::memory_order_acquire);
        if (!klass) continue;
        const HierarchyMethodEntry& entry = hierarchy_method_entry(map, klass, kMsg);
        if (!entry.method) continue;
        icalls::set_phase(entry.phase);
        send_slot(mb, entry.method, entry.slot);
    }
}

void apply_settings() {
    if (!assets::is_open()) return;
    const assets::Settings& s = assets::settings();
    timing::use_float_timestep(s.float_timestep);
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
const std::vector<Il2CppClass*>& required_components(Il2CppClass* klass) {
    static const std::vector<Il2CppClass*> kEmpty;
    static platform::Mutex mu;
    static std::unordered_map<Il2CppClass*, std::unique_ptr<std::vector<Il2CppClass*>>> cache;
    static std::unordered_set<Il2CppClass*> failed;
    {
        std::lock_guard<platform::Mutex> lock(mu);
        auto it = cache.find(klass);
        if (it != cache.end()) return it->second ? *it->second : kEmpty;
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
        std::lock_guard<platform::Mutex> lock(mu);
        if (failed.insert(klass).second)
            RWARN("player", "can't read the [RequireComponent] attributes of %s; AddComponent<%s> adds only the ones"
                  " it could read%s", managed::class_full_name(failed_at).c_str(), managed::class_full_name(klass).c_str(),
                  il2cpp::il2cpp_array_data_ptr && !il2cpp::radical_custom_attrs_of_type
                      ? " (this dn2cpp build predates radical_custom_attrs_of_type: rebuild it)" : "");
        static thread_local std::vector<Il2CppClass*> partial;
        partial = std::move(out);
        return partial;
    }
    std::lock_guard<platform::Mutex> lock(mu);
    auto [it, inserted] = cache.try_emplace(klass, out.empty() ? nullptr : std::make_unique<std::vector<Il2CppClass*>>(std::move(out)));
    if (inserted && it->second && !it->second->empty()) {
        std::string names;
        for (Il2CppClass* r : *it->second) names += (names.empty() ? "" : ", ") + managed::class_full_name(r);
        RLOG("player", "%s requires %s", managed::class_full_name(klass).c_str(), names.c_str());
    }
    return it->second ? *it->second : kEmpty;
}

}  // namespace

Component* add_component(GameObject* go, Il2CppClass* klass) {
    if (!go || go->destroyed || !klass || !managed::is_subclass(klass, managed::classes.component)) return nullptr;
    // Like Unity, add each missing [RequireComponent] first, so Awake and Start find them. A requirement already being
    // added to the same GameObject further up this thread's stack is skipped, which ends a cycle of requirements; the
    // same class added to another GameObject (from an Awake, say) still gets its own requirements.
    static thread_local std::vector<std::pair<GameObject*, Il2CppClass*>> adding;
    const std::vector<Il2CppClass*>& required = required_components(klass);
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
        if (auto* existing = fast_object_cast<RectTransform>(go->transform())) return existing;
        auto* rt = new RectTransform();
        rt->managed_class = managed::classes.rect_transform;
        if (Transform* old = go->transform()) {
            // Clear any quiet-transform marks on `old` and its descendants before transferring them so
            // render/culling caches cannot retain stale quiet-generation assumptions across the swap.
            old->clear_quiet_subtree();
            const bool old_bone_watched = (old->has_changed_flags_ & Transform::kBoneWatched) != 0;
            const bool old_joint2d_watched = (old->has_changed_flags_ & Transform::kJoint2DWatched) != 0;
            rt->name = old->name;
            rt->local_position = old->local_position;
            rt->local_rotation = old->local_rotation;
            rt->local_scale = old->local_scale;
            rt->physics_subtree_count = old->physics_subtree_count;
            old->physics_subtree_count = 0;
#ifdef RADICAL_PHYSICS3D
            rt->physics3d_watched = old->physics3d_watched;
            old->clear_physics3d_dirty();
#endif
            if (Transform* p = old->parent) {
                auto it = std::find(p->children.begin(), p->children.end(), old);
                if (it != p->children.end()) *it = rt;
                rt->parent = p;
                old->parent = nullptr;
                bump_transform_reparent_generation();
                if (rt->physics_subtree_count > 0) bump_physics2d_reparent_generation();
            }
            rt->children = std::move(old->children);
            if (!rt->children.empty()) {
                bump_transform_reparent_generation();
                if (rt->physics_subtree_count > 0) bump_physics2d_reparent_generation();
            }
            bool need_bone_watch = old_bone_watched;
            bool need_joint2d_watch = old_joint2d_watched;
            for (Transform* ch : rt->children) {
                if (ch) {
                    ch->parent = rt;
                    if (ch->has_changed_flags_ & Transform::kBoneWatched) need_bone_watch = true;
                    if (ch->has_changed_flags_ & Transform::kJoint2DWatched) need_joint2d_watch = true;
                    ch->mark_world_pose_dirty();
                    ch->propagate_clean_hint_up();
                }
            }
            if (need_bone_watch) {
                rt->watch_skin_bone();
                bump_bone_transform_generation();
            }
            if (need_joint2d_watch) {
                rt->watch_joint2d();
                bump_joint2d_transform_generation();
            }
            rt->mark_transform_changed();
            rt->game_object = go;
            go->components[0] = rt;
            old->game_object = nullptr;
            // The in-place swap bypasses unlink_component's primary Transform invalidation.
            for (const Component* comp : go->components) {
                if (comp && comp->class_id == ClassID::MeshRenderer) {
                    bump_mesh_cull_epoch();
                    break;
                }
            }
#ifdef RADICAL_PHYSICS3D
            if (old->physics3d_watched || go->has_activity_observer(GameObject::kObserverPhysics3D))
                notify_physics3d_reparent(rt);
#endif
            rt->bump_subtree_structure();
            bump_canvas_drive_generation();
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
            bump_canvas_drive_generation();
            go->refresh_active_in_hierarchy(true);
        }
        return rt;
    } else if (const ComponentFactoryEntry* entry = component_maker_for(klass); entry && entry->make) {
        c = entry->make();
        if (audio::is_source_filter(c->class_id) && get_component(go, klass)) {
            delete c;
            return nullptr;
        }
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

namespace {

// Component ClassID prefilter for GetComponent(s)*: maps every modeled native component ClassID into a
// 64-bit bitmask bucket so non-matching native components reject in one integer/bit check without loading
// managed_class (atomic acquire) or calling il2cpp_class_is_subclass_of.
enum ComponentBucket : uint8_t {
    kBucketMonoBehaviour = 0,
    kBucketPlaceholder = 1,
    kBucketTransform = 2,
    kBucketRectTransform = 3,
    kBucketCamera = 4,
    kBucketSpriteRenderer = 5,
    kBucketMeshRenderer = 6,
    kBucketMeshFilter = 7,
    kBucketCanvasRenderer = 8,
    kBucketCanvas = 9,
    kBucketCanvasGroup = 10,
    kBucketAnimator = 11,
    kBucketAudioSource = 12,
    kBucketAudioListener = 13,
    kBucketRigidbody2D = 14,
    kBucketBoxCollider2D = 15,
    kBucketCircleCollider2D = 16,
    kBucketPolygonCollider2D = 17,
    kBucketEdgeCollider2D = 18,
    kBucketCapsuleCollider2D = 19,
    kBucketCompositeCollider2D = 20,
    kBucketPlatformEffector2D = 21,
    kBucketSpringJoint2D = 22,
    kBucketHingeJoint2D = 23,
    kBucketRelativeJoint2D = 24,
    kBucketTargetJoint2D = 25,
    kBucketLight = 26,
    kBucketParticleSystem = 27,
    kBucketParticleSystemRenderer = 28,
    kBucketSpriteMask = 29,
    kBucketGrid = 30,
    kBucketTilemap = 31,
    kBucketTilemapRenderer = 32,
    kBucketSpriteShapeRenderer = 33,
    kBucketLineRenderer = 34,
    kBucketTrailRenderer = 35,
    kBucketPlayableDirector = 36,
    kBucketBoxCollider = 37,
    kBucketSkinnedMeshRenderer = 38,
    kBucketSortingGroup = 39,
    kBucketFallback = 40,
};
static_assert(kBucketFallback < 64, "ComponentBucket must fit in uint64_t");

struct NativeBucketEntry {
    ClassID class_id;
    uint8_t bucket;
};

constexpr NativeBucketEntry kNativeComponentBuckets[] = {
    {ClassID::Transform, kBucketTransform},
    {ClassID::RectTransform, kBucketRectTransform},
    {ClassID::Camera, kBucketCamera},
    {ClassID::SpriteRenderer, kBucketSpriteRenderer},
    {ClassID::MeshRenderer, kBucketMeshRenderer},
    {ClassID::SkinnedMeshRenderer, kBucketSkinnedMeshRenderer},
    {ClassID::MeshFilter, kBucketMeshFilter},
    {ClassID::CanvasRenderer, kBucketCanvasRenderer},
    {ClassID::Canvas, kBucketCanvas},
    {ClassID::CanvasGroup, kBucketCanvasGroup},
    {ClassID::Animator, kBucketAnimator},
    {ClassID::AudioSource, kBucketAudioSource},
    {ClassID::AudioListener, kBucketAudioListener},
    {ClassID::Rigidbody2D, kBucketRigidbody2D},
    {ClassID::BoxCollider2D, kBucketBoxCollider2D},
    {ClassID::CircleCollider2D, kBucketCircleCollider2D},
    {ClassID::PolygonCollider2D, kBucketPolygonCollider2D},
    {ClassID::EdgeCollider2D, kBucketEdgeCollider2D},
    {ClassID::CapsuleCollider2D, kBucketCapsuleCollider2D},
    {ClassID::CompositeCollider2D, kBucketCompositeCollider2D},
    {ClassID::PlatformEffector2D, kBucketPlatformEffector2D},
    {ClassID::SpringJoint2D, kBucketSpringJoint2D},
    {ClassID::HingeJoint2D, kBucketHingeJoint2D},
    {ClassID::RelativeJoint2D, kBucketRelativeJoint2D},
    {ClassID::TargetJoint2D, kBucketTargetJoint2D},
    {ClassID::Light, kBucketLight},
    {ClassID::ParticleSystem, kBucketParticleSystem},
    {ClassID::ParticleSystemRenderer, kBucketParticleSystemRenderer},
    {ClassID::SpriteMask, kBucketSpriteMask},
    {ClassID::SortingGroup, kBucketSortingGroup},
    {ClassID::Grid, kBucketGrid},
    {ClassID::Tilemap, kBucketTilemap},
    {ClassID::TilemapRenderer, kBucketTilemapRenderer},
    {ClassID::SpriteShapeRenderer, kBucketSpriteShapeRenderer},
    {ClassID::LineRenderer, kBucketLineRenderer},
    {ClassID::TrailRenderer, kBucketTrailRenderer},
    {ClassID::PlayableDirector, kBucketPlayableDirector},
    {ClassID::BoxCollider, kBucketBoxCollider},
};

constexpr size_t kSmallBucketSize = 332;
struct SmallBucketTable {
    uint8_t table[kSmallBucketSize];
    constexpr SmallBucketTable() : table{} {
        for (size_t i = 0; i < kSmallBucketSize; i++) table[i] = kBucketFallback;
        table[size_t(int32_t(ClassID::MonoBehaviour))] = kBucketMonoBehaviour;
        for (const NativeBucketEntry& e : kNativeComponentBuckets) {
            const int32_t id = int32_t(e.class_id);
            if (id >= 0 && size_t(id) < kSmallBucketSize) table[size_t(id)] = e.bucket;
        }
    }
};
constexpr SmallBucketTable kSmallBucket{};

inline uint8_t component_class_bucket(ClassID id) noexcept {
    const uint32_t u = static_cast<uint32_t>(int32_t(id));
    if (__builtin_expect(u < kSmallBucketSize, 1)) return kSmallBucket.table[u];
    switch (id) {
        case ClassID::Placeholder: return kBucketPlaceholder;
        case ClassID::Grid: return kBucketGrid;
        case ClassID::Tilemap: return kBucketTilemap;
        case ClassID::TilemapRenderer: return kBucketTilemapRenderer;
        case ClassID::SpriteShapeRenderer: return kBucketSpriteShapeRenderer;
        default: return kBucketFallback;
    }
}

Il2CppClass* engine_class_for_component(ClassID id) {
    if (il2cpp::il2cpp_domain_get && il2cpp::il2cpp_domain_get_assemblies && managed::classes.object) {
        Il2CppClass* e = assets::engine_class(int32_t(id));
        if (e && e != managed::classes.object) return e;
    }
    switch (id) {
        case ClassID::Transform: return managed::classes.transform;
        case ClassID::RectTransform: return managed::classes.rect_transform;
        case ClassID::Camera: return managed::classes.camera;
        case ClassID::AudioListener: return managed::classes.audio_listener;
        default: return nullptr;
    }
}

struct ComponentQueryPlan {
    Il2CppClass* query = nullptr;
    uint64_t allowed_mask = ~uint64_t(0);
    bool mono_only = false;
};

ComponentQueryPlan build_component_query_plan(Il2CppClass* klass) {
    ComponentQueryPlan plan;
    plan.query = klass;
    if (!klass || !il2cpp::il2cpp_class_is_subclass_of) {
        plan.allowed_mask = ~uint64_t(0);
        plan.mono_only = false;
        return plan;
    }
    Il2CppClass* mb_cls = managed::classes.mono_behaviour;
    const bool k_is_mb_sub = mb_cls && (klass == mb_cls || il2cpp::il2cpp_class_is_subclass_of(klass, mb_cls, true));
    if (k_is_mb_sub) {
        plan.allowed_mask = (uint64_t(1) << kBucketMonoBehaviour) | (uint64_t(1) << kBucketPlaceholder) |
                            (uint64_t(1) << kBucketFallback);
        plan.mono_only = true;
        return plan;
    }
    // Native class, base class (Component, Behaviour, Renderer, Collider2D, ...), or interface.
    uint64_t mask = (uint64_t(1) << kBucketPlaceholder) | (uint64_t(1) << kBucketFallback);
    // ECMA-335 TypeAttributes.Interface (0x00000020). Treat flags == 0 conservatively too because dn2cpp
    // synthesized/descriptorless classes (e.g. BCL interfaces like IDisposable) return 0 from il2cpp_class_get_flags.
    const uint32_t kflags = il2cpp::il2cpp_class_get_flags ? il2cpp::il2cpp_class_get_flags(klass) : 0u;
    const bool k_is_iface = (kflags == 0u) || ((kflags & 0x20u) != 0u);
    if (k_is_iface || !mb_cls || mb_cls == klass || il2cpp::il2cpp_class_is_subclass_of(mb_cls, klass, true))
        mask |= (uint64_t(1) << kBucketMonoBehaviour);
    for (const NativeBucketEntry& e : kNativeComponentBuckets) {
        Il2CppClass* ec = engine_class_for_component(e.class_id);
        // Unknown/stripped engine class: conservatively allow so we never false-reject.
        if (!ec || ec == klass || il2cpp::il2cpp_class_is_subclass_of(ec, klass, true))
            mask |= (uint64_t(1) << e.bucket);
    }
    plan.allowed_mask = mask;
    plan.mono_only = false;
    return plan;
}

const ComponentQueryPlan& component_query_plan_main(Il2CppClass* klass) {
    constexpr size_t kCacheSize = 64;
    constexpr size_t kCacheMask = kCacheSize - 1;
    static ComponentQueryPlan cache[kCacheSize];
    static decltype(il2cpp::il2cpp_class_is_subclass_of) s_is_sub = nullptr;
    static decltype(il2cpp::il2cpp_class_get_flags) s_get_flags = nullptr;
    static Il2CppClass* s_mb = nullptr;
    static Il2CppClass* s_obj = nullptr;
    static Il2CppClass* s_comp = nullptr;
    static Il2CppClass* s_tr = nullptr;
    static Il2CppClass* s_rt = nullptr;
    static Il2CppClass* s_cam = nullptr;
    static Il2CppClass* s_al = nullptr;
    if (__builtin_expect(s_is_sub != il2cpp::il2cpp_class_is_subclass_of ||
                             s_get_flags != il2cpp::il2cpp_class_get_flags || s_mb != managed::classes.mono_behaviour ||
                             s_obj != managed::classes.object || s_comp != managed::classes.component ||
                             s_tr != managed::classes.transform || s_rt != managed::classes.rect_transform ||
                             s_cam != managed::classes.camera || s_al != managed::classes.audio_listener,
                         0)) {
        for (ComponentQueryPlan& e : cache) e.query = nullptr;
        s_is_sub = il2cpp::il2cpp_class_is_subclass_of;
        s_get_flags = il2cpp::il2cpp_class_get_flags;
        s_mb = managed::classes.mono_behaviour;
        s_obj = managed::classes.object;
        s_comp = managed::classes.component;
        s_tr = managed::classes.transform;
        s_rt = managed::classes.rect_transform;
        s_cam = managed::classes.camera;
        s_al = managed::classes.audio_listener;
    }
    const uintptr_t h = reinterpret_cast<uintptr_t>(klass);
    ComponentQueryPlan& slot = cache[((h >> 4) ^ (h >> 10)) & kCacheMask];
    if (__builtin_expect(slot.query != klass, 0)) slot = build_component_query_plan(klass);
    return slot;
}

inline bool component_matches_plan(const Component* c, Il2CppClass* klass, const ComponentQueryPlan& plan) {
    if (plan.mono_only) {
        if (c->class_id != ClassID::MonoBehaviour && __builtin_expect(c->class_id != ClassID::Placeholder, 1) &&
            __builtin_expect(c->class_id != ClassID::Component, 1))
            return false;
    } else {
        if ((plan.allowed_mask & (uint64_t(1) << component_class_bucket(c->class_id))) == 0) return false;
    }
    Il2CppClass* ck = c->managed_class.load(std::memory_order_acquire);
    return ck &&
           (ck == klass || (il2cpp::il2cpp_class_is_subclass_of && il2cpp::il2cpp_class_is_subclass_of(ck, klass, true)));
}

inline bool component_matches_unplanned(const Component* c, Il2CppClass* klass) {
    Il2CppClass* ck = c->managed_class.load(std::memory_order_acquire);
    return ck &&
           (ck == klass || (il2cpp::il2cpp_class_is_subclass_of && il2cpp::il2cpp_class_is_subclass_of(ck, klass, true)));
}

Component* find_component_on_go(GameObject* go, Il2CppClass* klass, const ComponentQueryPlan* plan) {
    if (plan) {
        for (Component* c : go->components)
            if (component_matches_plan(c, klass, *plan)) return c;
    } else {
        for (Component* c : go->components)
            if (component_matches_unplanned(c, klass)) return c;
    }
    return nullptr;
}

// GetComponent(s)InChildren without includeInactive: the GameObject it is called on is searched whatever its state
// (active or not, in the hierarchy or not), and below it the search goes into each child that is active itself
// (activeSelf) and stops at one that isn't, as Unity does: a script may fill a child's sprites while the GameObject it
// asks, or that one's parents, are off (Rubinite's TreeRootLine sets its parts' SpriteRenderers before it turns the
// line and its parts back on).
template <class Sink>
void collect_components_children(GameObject* go, Il2CppClass* klass, const ComponentQueryPlan* plan,
                                 bool include_inactive, bool is_root, Sink& out) {
    if (!go) return;
    if (!is_root && !include_inactive && !go->active_self()) return;
    if (plan) {
        for (Component* c : go->components)
            if (component_matches_plan(c, klass, *plan)) out.push_back(c);
    } else {
        for (Component* c : go->components)
            if (component_matches_unplanned(c, klass)) out.push_back(c);
    }
    if (Transform* t = go->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object)
                collect_components_children(ch->game_object, klass, plan, include_inactive, false, out);
    }
}

Component* find_component_children(GameObject* go, Il2CppClass* klass, const ComponentQueryPlan* plan,
                                   bool include_inactive, bool is_root) {
    if (!go) return nullptr;
    if (!is_root && !include_inactive && !go->active_self()) return nullptr;
    if (Component* found = find_component_on_go(go, klass, plan)) return found;
    if (Transform* t = go->transform()) {
        for (Transform* ch : t->children)
            if (ch && ch->game_object)
                if (Component* found = find_component_children(ch->game_object, klass, plan, include_inactive, false))
                    return found;
    }
    return nullptr;
}

template <class Sink>
void get_components_impl(GameObject* go, Il2CppClass* klass, bool recursive, bool include_inactive, bool reverse,
                         Sink& out) {
    if (!go || !klass) return;
    const ComponentQueryPlan* plan = profile::on_main() ? &component_query_plan_main(klass) : nullptr;
    if (!recursive) {
        if (plan) {
            for (Component* c : go->components)
                if (component_matches_plan(c, klass, *plan)) out.push_back(c);
        } else {
            for (Component* c : go->components)
                if (component_matches_unplanned(c, klass)) out.push_back(c);
        }
        return;
    }
    if (!reverse) {
        collect_components_children(go, klass, plan, include_inactive, true, out);
    } else {
        for (Transform* t = go->transform(); t; t = t->parent) {
            GameObject* cur = t->game_object;
            if (!cur) continue;
            if (!include_inactive && !active_in_hierarchy(cur)) continue;
            if (plan) {
                for (Component* c : cur->components)
                    if (component_matches_plan(c, klass, *plan)) out.push_back(c);
            } else {
                for (Component* c : cur->components)
                    if (component_matches_unplanned(c, klass)) out.push_back(c);
            }
        }
    }
}

}  // namespace

Component* get_component(GameObject* go, Il2CppClass* klass) {
    if (!go || !klass) return nullptr;
    const ComponentQueryPlan* plan = profile::on_main() ? &component_query_plan_main(klass) : nullptr;
    return find_component_on_go(go, klass, plan);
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

Component* get_component_in_children(GameObject* go, Il2CppClass* klass, bool include_inactive) {
    if (!go || !klass) return nullptr;
    const ComponentQueryPlan* plan = profile::on_main() ? &component_query_plan_main(klass) : nullptr;
    return find_component_children(go, klass, plan, include_inactive, true);
}

Component* get_component_in_parent(GameObject* go, Il2CppClass* klass, bool include_inactive) {
    if (!go || !klass) return nullptr;
    const ComponentQueryPlan* plan = profile::on_main() ? &component_query_plan_main(klass) : nullptr;
    for (Transform* t = go->transform(); t; t = t->parent) {
        GameObject* cur = t->game_object;
        if (!cur) continue;
        if (!include_inactive && !active_in_hierarchy(cur)) continue;
        if (Component* c = find_component_on_go(cur, klass, plan)) return c;
    }
    return nullptr;
}

void get_components(GameObject* go, Il2CppClass* klass, bool recursive, bool include_inactive, bool reverse,
                    std::vector<Component*>& out) {
    get_components_impl(go, klass, recursive, include_inactive, reverse, out);
}

void get_components(GameObject* go, Il2CppClass* klass, bool recursive, bool include_inactive, bool reverse,
                    ComponentBuffer& out) {
    get_components_impl(go, klass, recursive, include_inactive, reverse, out);
}

namespace {

struct GoEntry {
    GameObject* go = nullptr;
    int32_t id = 0;
    uint32_t disable_order = 0;
};

struct ParticleEntry {
    particles::ParticleSystem* ps;
    int32_t id;
    uint32_t node;

    particles::ParticleSystem* resolve(uint64_t epoch) const {
        if (!ps) return nullptr;
        if (graveyard_flush_epoch() != epoch) return fast_object_cast<particles::ParticleSystem>(find_object(id));
        return ps->is_destroyed() ? nullptr : ps;
    }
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
    std::vector<ParticleEntry> particle_systems;
    uint32_t disable_order = 0;
    // Number of preceding particle stops, then original position in the same contiguous batch.
    using ExitStep = std::pair<size_t, const physics2d::Event*>;
    std::vector<ExitStep> exit_steps;
    std::vector<DirectorEntry> directors;

    void clear() {
        tree.clear();
        mbs.clear();
        particle_systems.clear();
        disable_order = 0;
        exit_steps.clear();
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
    const uint32_t index = uint32_t(sc.tree.size());
    Transform* const node_tr = node->transform();
    const bool leaf_deactivate = in_active_branch && !activating && (!node_tr || node_tr->children.empty());
    if (in_active_branch) {
        sc.tree.push_back({node, node->instance_id});
        if (leaf_deactivate) sc.tree[index].disable_order = ++sc.disable_order;
        for (Component* c : node->components) {
            if (!c || c->destroyed) continue;
            const ClassID cid = c->class_id;
            if (cid == ClassID::MonoBehaviour) {
                auto* mb = static_cast<MonoBehaviour*>(c);
                if (activating) {
                    if (!mb->destroying) sc.mbs.push_back({mb, mb->instance_id});
                } else if (leaf_deactivate && (mb->enabled_active || mb->has_coroutines)) {
                    sc.mbs.push_back({mb, mb->instance_id});
                }
            } else if (cid == ClassID::ParticleSystem) {
                sc.particle_systems.push_back({static_cast<particles::ParticleSystem*>(c), c->instance_id, index});
            } else if (cid == ClassID::AudioSource) {
                // Play On Awake: an enabled source with it wakes with its GameObject (queued only, played after the
                // frame's scripts: audio::update_frame). Deactivating immediately stops active voices (Unity semantics).
                auto* src = static_cast<audio::AudioSourceComponent*>(c);
                if (activating) audio::note_awake(src);
                else audio::stop_source(src);
#ifdef RADICAL_NAVMESH
            } else if (cid == ClassID::NavMeshAgent) {
                if (!activating) static_cast<navigation::Agent*>(c)->detach();
#endif
            } else if (cid == ClassID::PlayableDirector) {
                has_directors = true;
            } else if (cid == ClassID::Rigidbody2D || class_is_collider2d_base(cid) || class_is_joint2d_base(cid)) {
                has_physics2d = true;
            }
        }
        if (leaf_deactivate) {
#ifdef RADICAL_PHYSICS3D
            physics3d::note_disabled(node);
#endif
            return;
        }
    } else {
        if (walk_inactive_for_directors) sc.tree.push_back({node, node->instance_id});
        for (Component* c : node->components) {
            if (!c || c->destroyed) continue;
            if (walk_inactive_for_unreconciled_ps && c->class_id == ClassID::ParticleSystem) {
                auto* ps = static_cast<particles::ParticleSystem*>(c);
                if (!ps->reconciled) sc.particle_systems.push_back({ps, ps->instance_id, UINT32_MAX});
            } else if (walk_inactive_for_directors && c->class_id == ClassID::PlayableDirector) {
                has_directors = true;
            }
        }
    }
    if (node_tr) {
        for (Transform* ch : node_tr->children) {
            if (!ch || !ch->game_object) continue;
            const bool child_active = in_active_branch && ch->game_object->active_self();
            if (!child_active && !walk_inactive_for_unreconciled_ps && !walk_inactive_for_directors) continue;
            collect_active_changing_hierarchy(ch->game_object, child_active, activating,
                                              walk_inactive_for_unreconciled_ps, walk_inactive_for_directors, sc,
                                              has_physics2d, has_directors);
        }
    }
    // Deactivation visits children before their parent, in sibling order (components on each GameObject in
    // component order), matching Unity's OnDisable and ParticleSystem deactivation order.
    if (in_active_branch && !activating) {
        sc.tree[index].disable_order = ++sc.disable_order;
        for (Component* c : node->components) {
            if (!c || c->destroyed || c->class_id != ClassID::MonoBehaviour) continue;
            auto* mb = static_cast<MonoBehaviour*>(c);
            if (mb->enabled_active || mb->has_coroutines) sc.mbs.push_back({mb, mb->instance_id});
        }
#ifdef RADICAL_PHYSICS3D
        physics3d::note_disabled(node);
#endif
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

// On the same GameObject, either the body or the exiting collider can end the contact. Ignore colliders
// that did not participate, e.g. a disabled shape earlier in the component list.
bool precedes_exit(const particles::ParticleSystem* ps, const physics2d::Event& e) {
    for (const Component* c : ps->game_object->components) {
        if (!c) continue;
        if (c == ps) return true;
        if (c->instance_id == e.collider_a || c->instance_id == e.collider_b ||
            c->instance_id == e.body_a || c->instance_id == e.body_b) return false;
    }
    return false;
}

// Plan before invoking scripts. The original contact order is the tie breaker, so only Exits separated
// by a particle stop can change places. In particular, a trigger may follow a solid on the same object.
void deactivate_colliders(GameObject* root, HierarchyActivityScratch& sc, uint64_t epoch) {
    if (sc.particle_systems.empty()) return physics2d::colliders_leaving(root, false);
    auto schedule = [&](const std::vector<physics2d::Event>& exits, physics2d::EventSink send) {
        auto order = [&sc](const ParticleEntry& p) {
            return p.node == UINT32_MAX ? UINT32_MAX : sc.tree[p.node].disable_order;
        };
        auto earlier = [&order](const ParticleEntry& a, const ParticleEntry& b) { return order(a) < order(b); };
        auto& systems = sc.particle_systems;
        if (!std::is_sorted(systems.begin(), systems.end(), earlier))
            std::stable_sort(systems.begin(), systems.end(), earlier);
        auto end = std::find_if(systems.begin(), systems.end(), [](const ParticleEntry& p) { return p.node == UINT32_MAX; });

        HierarchyActivityScratch::ExitStep single;
        if (exits.size() > 1) sc.exit_steps.resize(exits.size());
        auto* steps = exits.size() == 1 ? &single : sc.exit_steps.data();
        for (size_t i = 0; i < exits.size(); ++i) {
            const physics2d::Event& e = exits[i];
            const auto* a = fast_object_cast<physics2d::Collider2D>(find_object(e.collider_a));
            const auto* b = fast_object_cast<physics2d::Collider2D>(find_object(e.collider_b));
            uint32_t first = UINT32_MAX;
            for (const GoEntry& g : sc.tree) {
                if (g.disable_order && ((a && g.go == a->game_object) || (b && g.go == b->game_object)))
                    first = std::min(first, g.disable_order);
            }
            auto cut = std::lower_bound(systems.begin(), end, first,
                                        [&](const ParticleEntry& p, uint32_t key) { return order(p) < key; });
            while (cut != end && order(*cut) == first && precedes_exit(cut->ps, e)) ++cut;
            steps[i] = {size_t(cut - systems.begin()), &e};
        }
        if (exits.size() > 1) std::sort(steps, steps + exits.size());

        // Mutations from callbacks must not stop a system ahead of this transition. Resolve by ID after
        // a native graveyard flush, even if the caller's root was destroyed and a child survived elsewhere.
        for (auto it = systems.begin(); it != end; ++it) ++it->ps->deactivation_depth;
        size_t next = 0;
        for (auto it = systems.begin(); it != end; ++it) {
            while (next < exits.size() && steps[next].first == size_t(it - systems.begin())) send(*steps[next++].second);
            if (auto* ps = it->resolve(epoch)) particles::reconcile(ps);
        }
        while (next < exits.size()) send(*steps[next++].second);
        for (auto it = systems.begin(); it != end; ++it) {
            if (auto* ps = it->resolve(epoch)) --ps->deactivation_depth;
            it->ps = nullptr;  // already reconciled
        }
    };
    physics2d::colliders_leaving(root, false, schedule);
}

void reset_inactive_directors_in_subtree(GameObject* root);

void dispatch_hierarchy_transition(GameObject* root, int32_t root_id, bool activating, HierarchyActivityScratch& sc,
                                   bool has_directors, uint64_t epoch0) {
    // Particle systems play on activation (Play On Awake) and stop and clear on deactivation, before scripts'
    // OnEnable and OnDisable see them.
    for (const ParticleEntry& p : sc.particle_systems) {
        if (auto* ps = p.resolve(epoch0)) particles::reconcile(ps);
    }
    auto run_directors = [&]() {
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
                    director_deactivate(pd);
                }
            }
        }
    };

    if (activating) {
        const uint64_t director_gen_before =
            (has_directors || !sc.mbs.empty()) ? class_generation(ClassID::PlayableDirector) : 0;
        // PlayableDirector playOnAwake fires before newly activated scripts' Awake/OnEnable, matching Unity.
        if (has_directors) run_directors();
        // Activation pass: scripts that transitioned inactive -> active, in execution order.
        if (!sc.mbs.empty()) {
            sort_mbs_execution_order(sc.mbs);
            for (const MbEntry& e : sc.mbs) {
                if (MonoBehaviour* mb = resolve_mb_fast(e.mb, e.id, epoch0)) awake_and_enable(mb);
            }
        }
        // If PlayableDirector.played or Awake/OnEnable added a director, reconcile it too.
        if ((has_directors || !sc.mbs.empty()) && class_generation(ClassID::PlayableDirector) != director_gen_before) {
            run_directors();
            if (GameObject* g_root = resolve_go_fast(root, root_id, epoch0))
                reset_inactive_directors_in_subtree(g_root);
        }
    } else {
        const uint64_t director_gen_before = sc.mbs.empty() ? 0 : class_generation(ClassID::PlayableDirector);
        // Deactivation pass: scripts that transitioned active -> inactive, re-checking activeInHierarchy per component.
        for (const MbEntry& e : sc.mbs) {
            MonoBehaviour* mb = resolve_mb_fast(e.mb, e.id, epoch0);
            if (!mb || mb->destroying || !mb->game_object || active_in_hierarchy(mb->game_object)) continue;
            stop_all_coroutines(mb);
            send_disable(mb);
        }
        const bool director_gen_changed =
            !sc.mbs.empty() && class_generation(ClassID::PlayableDirector) != director_gen_before;
        if (has_directors || director_gen_changed) {
            run_directors();
            if (director_gen_changed) {
                if (GameObject* g_root = resolve_go_fast(root, root_id, epoch0))
                    reset_inactive_directors_in_subtree(g_root);
            }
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
        if (pd->play_state == 0 && !pd->graph_active && !pd->started_initial && !pd->bindings_stale_on_stop) continue;
        Transform* dt = pd->game_object->transform();
        if (!dt) continue;
        if ((dt == root_t || dt->is_child_of(root_t)) && !active_in_hierarchy(pd->game_object)) {
            director_deactivate(pd);
        }
    }
}

}  // namespace

void set_active(GameObject* go, bool active, bool from_animator) {
    if (!go || go->active_self() == active || go->destroying) return;
    if (go->persistent_asset) {
        go->set_active_self(active, from_animator);
        return;
    }
    Transform* t = go->transform();
    // If an ancestor is inactive, toggling activeSelf changes no object's activeInHierarchy.
    if (t && t->parent && t->parent->game_object && !active_in_hierarchy(t->parent->game_object)) {
        go->set_active_self(active, from_animator);
        reset_inactive_directors_in_subtree(go);
        return;
    }
    if (active && !g_post_start_prewarms.empty()) note_post_start_dirty_object(go->instance_id);
    // Leaf GameObject fast path: no children to traverse, no ActivityScratchScope pool traffic, and
    // no particles::has_unreconciled() / PlayableDirector scan when none of those components sit on `go`.
    if (!t || t->children.empty()) {
        constexpr size_t kInlineMbs = 8;
        MbEntry inline_mbs[kInlineMbs];
        size_t mb_count = 0;
        bool has_audio_or_nav = false;
        bool use_general = false;
        for (Component* c : go->components) {
            if (!c || c->destroyed) continue;
            const ClassID cid = c->class_id;
            if (cid == ClassID::MonoBehaviour) {
                auto* mb = static_cast<MonoBehaviour*>(c);
                const bool want = active ? !mb->destroying : (mb->enabled_active || mb->has_coroutines);
                if (want) {
                    if (mb_count < kInlineMbs) inline_mbs[mb_count++] = {mb, mb->instance_id};
                    else {
                        use_general = true;
                        break;
                    }
                }
            } else if (cid == ClassID::AudioSource
#ifdef RADICAL_NAVMESH
                       || cid == ClassID::NavMeshAgent
#endif
            ) {
                has_audio_or_nav = true;
            } else if (cid == ClassID::ParticleSystem || cid == ClassID::PlayableDirector ||
                       cid == ClassID::Rigidbody2D || class_is_collider2d_base(cid) || class_is_joint2d_base(cid)) {
                use_general = true;
                break;
            }
        }
        if (!use_general) {
            if (has_audio_or_nav) {
                for (Component* c : go->components) {
                    if (!c || c->destroyed) continue;
                    const ClassID cid = c->class_id;
                    if (cid == ClassID::AudioSource) {
                        auto* src = static_cast<audio::AudioSourceComponent*>(c);
                        if (active) audio::note_awake(src);
                        else audio::stop_source(src);
#ifdef RADICAL_NAVMESH
                    } else if (cid == ClassID::NavMeshAgent) {
                        if (!active) static_cast<navigation::Agent*>(c)->detach();
#endif
                    }
                }
            }
#ifdef RADICAL_PHYSICS3D
            if (!active) physics3d::note_disabled(go);
#endif
            const int32_t root_id = go->instance_id;
            const uint64_t epoch0 = graveyard_flush_epoch();
            go->set_active_self(active, from_animator);
            if (mb_count == 0) return;
            const uint64_t director_gen_before = class_generation(ClassID::PlayableDirector);
            if (active) {
                if (mb_count > 1) {
                    for (size_t i = 1; i < mb_count; i++) {
                        const MbEntry key = inline_mbs[i];
                        size_t j = i;
                        while (j > 0 && activation_order_less(key.mb, inline_mbs[j - 1].mb)) {
                            inline_mbs[j] = inline_mbs[j - 1];
                            --j;
                        }
                        inline_mbs[j] = key;
                    }
                }
                for (size_t i = 0; i < mb_count; i++) {
                    if (MonoBehaviour* mb = resolve_mb_fast(inline_mbs[i].mb, inline_mbs[i].id, epoch0))
                        awake_and_enable(mb);
                }
            } else {
                for (size_t i = 0; i < mb_count; i++) {
                    MonoBehaviour* mb = resolve_mb_fast(inline_mbs[i].mb, inline_mbs[i].id, epoch0);
                    if (!mb || mb->destroying || !mb->game_object || active_in_hierarchy(mb->game_object)) continue;
                    stop_all_coroutines(mb);
                    send_disable(mb);
                }
            }
            if (class_generation(ClassID::PlayableDirector) != director_gen_before) {
                if (GameObject* g_root = resolve_go_fast(go, root_id, epoch0)) {
                    if (!g_root->destroying) {
                        const bool now_active = active_in_hierarchy(g_root);
                        std::vector<DirectorEntry> dirs;
                        for (Component* c : g_root->components) {
                            if (c && !c->destroyed && c->class_id == ClassID::PlayableDirector)
                                dirs.push_back({static_cast<PlayableDirector*>(c), c->instance_id});
                        }
                        for (const DirectorEntry& de : dirs) {
                            PlayableDirector* pd = resolve_director_fast(de.pd, de.id, epoch0);
                            if (!pd || pd->destroying || !pd->game_object) continue;
                            if (now_active && active_in_hierarchy(pd->game_object)) {
                                if (pd->enabled && pd->initial_state == 1 && pd->play_state == 0 &&
                                    !pd->started_initial) {
                                    pd->started_initial = true;
                                    director_play(pd);
                                }
                            } else if (!now_active && !active_in_hierarchy(pd->game_object)) {
                                director_deactivate(pd);
                            }
                        }
                    }
                    if (GameObject* g_after = resolve_go_fast(go, root_id, epoch0))
                        reset_inactive_directors_in_subtree(g_after);
                }
            }
            return;
        }
    }
    ActivityScratchScope scratch_scope;
    HierarchyActivityScratch& sc = *scratch_scope.scratch;
    bool has_physics2d = false;
    bool has_directors = false;
    collect_active_changing_hierarchy(go, true, active, particles::has_unreconciled(),
                                      has_inactive_subtree_director(go), sc, has_physics2d, has_directors);
    if (has_physics2d) physics2d::mark_dirty(go);
    const int32_t root_id = go->instance_id;
    const uint64_t epoch0 = graveyard_flush_epoch();
    go->set_active_self(active, from_animator);
    // Its colliders' contacts end now, their Exits before the scripts' OnDisable (Unity: in component order).
    if (has_physics2d && !active) {
        deactivate_colliders(go, sc, epoch0);
        if (!live_game_object(root_id)) return;
    }
    dispatch_hierarchy_transition(go, root_id, active, sc, has_directors, epoch0);
}

bool set_parent(Transform* t, Transform* new_parent, bool world_position_stays) {
    if (!t || new_parent == t || t->parent == new_parent) return false;
    if (new_parent && new_parent->is_child_of(t)) return false;
    GameObject* go = t->game_object;
    physics2d::mark_dirty(go);
    if (!go) {
        t->set_parent(new_parent, world_position_stays);
        return true;
    }
    Transform* old_parent = t->parent;
    GameObject* old_parent_go = old_parent ? old_parent->game_object : nullptr;
    GameObject* new_parent_go = new_parent ? new_parent->game_object : nullptr;
    // Reject reparenting when the moved object is reparent-locked (a descendant during DestroyImmediate's OnDisable,
    // or any object once OnDestroy starts) or when parenting into a GameObject currently inside destroy_immediate.
    if (go->destroy_reparent_locked ||
        (new_parent_go && (new_parent_go->destroy_reparent_locked || new_parent_go->destroying))) {
        RERROR("player", "Cannot set the parent of the GameObject '%s' while it is being destroyed.", go->name.c_str());
        return false;
    }
    const int32_t old_parent_id = old_parent_go ? old_parent_go->instance_id : 0;
    const int32_t new_parent_id = new_parent_go ? new_parent_go->instance_id : 0;
    const bool old_parent_active = !old_parent || !old_parent_go || active_in_hierarchy(old_parent_go);
    const bool new_parent_active = !new_parent || !new_parent_go || active_in_hierarchy(new_parent_go);
    const bool activity_may_change =
        !go->destroying && !go->persistent_asset && go->active_self() && (old_parent_active != new_parent_active);
    const int32_t root_id = go->instance_id;
    const uint64_t epoch0 = graveyard_flush_epoch();
    auto* rt = fast_object_cast<RectTransform>(t);
    const int32_t rt_id = rt ? rt->instance_id : 0;
    const Rect rect_before = rt ? rt->rect() : Rect{0, 0, 0, 0};
    if (activity_may_change) {
        ActivityScratchScope scratch_scope;
        HierarchyActivityScratch& sc = *scratch_scope.scratch;
        bool has_physics2d = false;
        bool has_directors = false;
        collect_active_changing_hierarchy(go, true, new_parent_active, particles::has_unreconciled(),
                                          has_inactive_subtree_director(go), sc, has_physics2d, has_directors);
        t->set_parent(new_parent, world_position_stays);
        if (has_physics2d && !new_parent_active) deactivate_colliders(go, sc, epoch0);
        dispatch_hierarchy_transition(go, root_id, new_parent_active, sc, has_directors, epoch0);
    } else {
        t->set_parent(new_parent, world_position_stays);
        // Even when activeInHierarchy did not change (e.g. fresh Instantiate then SetParent onto an
        // active parent), unreconciled ParticleSystems must reconcile here so Play On Awake draws
        // seeds from next_auto_seed() in the same order as main.
        if (!go->destroying && !go->persistent_asset) {
            if (particles::has_unreconciled()) reconcile_particles_in_subtree(go);
            reset_inactive_directors_in_subtree(go);
        }
    }
    // A new parent can change a stretched RectTransform's size: OnRectTransformDimensionsChange, as from a setter.
    if (rt && graveyard_flush_epoch() != epoch0) rt = fast_object_cast<RectTransform>(find_object(rt_id));
    if (rt && !rt->is_destroyed()) render::rect_transform_resized(rt, rect_before);
    // uGUI's Selectable recomputes its CanvasGroups here, Graphic and LayoutGroup re-dirty themselves.
    if (GameObject* moved = resolve_go_fast(go, root_id, epoch0)) send_transform_parent_changed(moved);
    // Unity notifies oldParent then newParent directly after OnTransformParentChanged (transform-children-changed).
    if (old_parent_id) {
        if (GameObject* op = resolve_go_fast(old_parent_go, old_parent_id, epoch0))
            send_transform_children_changed(op);
    }
    if (new_parent_id) {
        if (GameObject* np = resolve_go_fast(new_parent_go, new_parent_id, epoch0))
            send_transform_children_changed(np);
    }
    return true;
}

void set_behaviour_enabled(Behaviour* b, bool enabled, bool from_animator) {
    if (!b || b->enabled == enabled) return;
    b->enabled = enabled;
    note_anim_target_write(b, AnimWriteDomain::BehaviourEnabled, from_animator);
    physics2d::behaviour_enabled_changed(b);
#ifdef RADICAL_PHYSICS3D
    if (!enabled) physics3d::note_disabled(b);
    else physics3d::note_state_changed(b);
    if (auto* force = fast_object_cast<physics3d::ConstantForce>(b)) force->fixed_activation.reset();
#endif
#ifdef RADICAL_NAVMESH
    if (!enabled && b->class_id == ClassID::NavMeshAgent) static_cast<navigation::Agent*>(b)->detach();
#endif
    anim::behaviour_enabled_changed(b);
    if (audio::is_source_filter(b->class_id)) audio::refresh_filters(b->game_object);
    if (b->class_id == ClassID::Canvas) render::sync_canvas_enable_order(static_cast<render::Canvas*>(b));
    if (b->class_id == ClassID::Camera) sync_camera_enable_order(static_cast<Camera*>(b));
    if (b->class_id == ClassID::Light) render::light_enabled_changed(b);
    if (b->class_id == ClassID::AudioSource) {
        auto* src = static_cast<audio::AudioSourceComponent*>(b);
        if (enabled) {
            if (b->game_object && active_in_hierarchy(b->game_object)) audio::note_awake(src);
        } else {
            audio::stop_source(src);
        }
    }
    // Selectables read their parent groups' enabled state (CanvasGroup.OnEnable/OnDisable notify them).
    if (b->class_id == ClassID::CanvasGroup && b->game_object && !b->persistent_asset)
        send_hierarchy_message(b->game_object, "OnCanvasGroupChanged");
    if (b->class_id == ClassID::PlayableDirector && !b->persistent_asset) {
        director_set_enabled(static_cast<PlayableDirector*>(b), enabled);
        return;
    }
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
    if (parent && (parent->destroyed || (parent->game_object && parent->game_object->destroyed))) parent = nullptr;
    if (parent && (parent->persistent_asset || (parent->game_object && parent->game_object->persistent_asset))) {
        RERROR("player",
               "Setting the parent of a transform which resides in a Prefab Asset is disabled to prevent data "
               "corruption (GameObject: '%s').",
               parent->game_object ? parent->game_object->name.c_str() : "");
        parent = nullptr;
    }
    // frames.tsv's instantiated column, and the profile's counter (its total takes in the clones' Awake and OnEnable).
    frame_counts::add(frame_counts::Instantiated);
    static profile::Counter* const c_instantiate = profile::counter("player: Instantiate");
    profile::Scope timed(profile::enabled() ? c_instantiate : nullptr);
    GameObject* root_go = nullptr;
    if (original->class_id == ClassID::GameObject) {
        root_go = static_cast<GameObject*>(original);
    } else if (auto* comp = fast_object_cast<Component>(original); comp && comp->game_object) {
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
        dst_go->is_static = src_go->is_static;
        dst_go->set_tag_id(src_go->tag_id());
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
                    dc->rendering_path = sc->rendering_path;
                    dc->field_of_view = sc->field_of_view;
                    dc->aspect = sc->aspect;
                    dc->use_physical_properties = sc->use_physical_properties;
                    dc->lens_shift = sc->lens_shift;
                    dc->background = sc->background;
                    dc->rect = sc->rect;
                    dc->target_texture = sc->target_texture;
                    dc->transparency_sort_mode = sc->transparency_sort_mode;
                    dc->transparency_sort_axis = sc->transparency_sort_axis;
                    dc->has_custom_transparency_sort_mode = sc->has_custom_transparency_sort_mode;
                    dc->has_custom_transparency_sort_axis = sc->has_custom_transparency_sort_axis;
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
                case ClassID::Animation: {
                    auto* src = static_cast<Animation*>(src_c);
                    auto* dst = new Animation();
                    dst->enabled = src->enabled;
                    dst->wrap_mode = src->wrap_mode;
                    dst->default_clip_id = src->default_clip_id;
                    dst->play_automatically = src->play_automatically;
                    // Share assets. Bind paths against the cloned hierarchy with fresh clocks and wrappers.
                    for (const auto& s : src->states) dst->add_clip(s->clip());
                    dst_c = dst;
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
                    const ComponentFactoryEntry* entry = component_maker_for(klass);
                    if (!entry) {
                        const char* cname = class_id_name(src_c->class_id);
                        if (cname && cname[0]) {
                            const auto& makers = component_makers();
                            static const char* const kPrefixes[] = {
                                "UnityEngine.", "UnityEngine.Rendering.", "UnityEngine.U2D.",
                                "UnityEngine.Tilemaps.", "UnityEngine.AI.",
                            };
                            for (const char* prefix : kPrefixes) {
                                auto mit = makers.find(std::string(prefix) + cname);
                                if (mit != makers.end()) {
                                    entry = &mit->second;
                                    break;
                                }
                            }
                        }
                    }
                    if (entry) {
                        if (entry->clone) dst_c = entry->clone(src_c);
                        else if (entry->make) dst_c = entry->make();
                    }
#ifdef RADICAL_PHYSICS3D
                    if (auto* joint = fast_object_cast<physics3d::CharacterJoint>(dst_c); joint && joint->source_order)
                        joint->group_creation = clone_map.find_or_null(root_go)->creation;
#endif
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
            dst_ch->attach_parent_direct(dst_t);
            dst_t->children.push_back(dst_ch);
        }
        if (!dst_t->children.empty()) {
            bump_transform_reparent_generation();
            if (dst_t->physics_subtree_count > 0) bump_physics2d_reparent_generation();
        }
    }

    auto* new_root_go = static_cast<GameObject*>(clone_map.find_or_null(root_go));
    if (parent && parent->destroyed) parent = nullptr;
    const int32_t parent_go_id =
        (parent && parent->game_object && !parent->game_object->destroyed) ? parent->game_object->instance_id : 0;
    bool attached_to_parent = false;
    if (Transform* new_root_t = new_root_go->destroyed ? nullptr : new_root_go->transform()) {
        if (parent) {
            attached_to_parent = true;
            if (pos && rot) {
                new_root_t->attach_parent_direct(parent);
                parent->children.push_back(new_root_t);
                if (new_root_t->physics_subtree_count > 0) {
                    bump_physics_transform_change_generation();
                    bump_physics2d_reparent_generation();
                }
                parent->bump_subtree_structure();
                bump_transform_reparent_generation();
#ifdef RADICAL_PHYSICS3D
                if (new_root_t->physics3d_watched || new_root_go->has_activity_observer(GameObject::kObserverPhysics3D))
                    notify_physics3d_reparent(new_root_t);
#endif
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
    // Remap internal component references (instance ids) inside the cloned subtree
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
            if (c->class_id == ClassID::SkinnedMeshRenderer) {
                auto* skin = static_cast<render::SkinnedMeshRenderer*>(c);
                skin->root_bone_id = remap_instance_id(skin->root_bone_id, &clone_map);
                for (int32_t& id : skin->bone_ids) id = remap_instance_id(id, &clone_map);
                continue;
            }
            if (c->class_id == ClassID::MeshRenderer) {
                auto* mr = static_cast<render::MeshRenderer*>(c);
                mr->batch_root_id = remap_instance_id(mr->batch_root_id, &clone_map);
                continue;
            }
            if (c->class_id == ClassID::ParticleSystem) {
                particles::remap_references(static_cast<particles::ParticleSystem*>(c), remap_instance_id, &clone_map);
                continue;
            }
#ifdef RADICAL_PHYSICS3D
            if (auto* joint = fast_object_cast<physics3d::CharacterJoint>(c)) {
                if (auto* body = joint->connected_body()) {
                    if (auto* copy = fast_object_cast<physics3d::Rigidbody>(clone_map.find_or_null(body))) {
                        joint->connect(copy);
                        continue;
                    }
                }
                joint->capture_frame();  // world or external connection
                continue;
            }
#endif
            if (class_is_joint2d_base(c->class_id)) {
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

    // Unity notifies the direct parent after the clone's Awake and OnEnable have run (including for inactive clones).
    if (attached_to_parent && parent_go_id) {
        if (GameObject* p = live_game_object(parent_go_id)) send_transform_children_changed(p);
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
    assets::note_possible_retired_bundle_release();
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

void destroy_immediate(Object* obj, bool allow_destroying_assets, bool disable_children_first) {
    if (!obj || (!allow_destroying_assets && obj->persistent_asset) || obj->destroying || obj->destroyed) return;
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
        std::vector<std::pair<size_t, size_t>> go_script_spans;
        tree_ids.reserve(tree.size());
        if (disable_children_first) go_script_spans.reserve(tree.size());
        // Mark the whole subtree destroying BEFORE any callback runs so re-entrant DestroyImmediate
        // on self, parent, or siblings is a safe no-op and never invalidates iteration. Scripts an
        // outer destroy already marked (its OnDisable destroyed this GameObject) still get their
        // OnDestroy here, once. Raw pointers stay valid: nothing is freed before a safe point.
        for (GameObject* g : tree) {
            if (!g || g->destroying) continue;
            g->destroying = true;
            // Unity rejects reparenting descendants during DestroyImmediate's OnDisable (only the destroyed root
            // itself may reparent during OnDisable; OnDestroy locks the root too).
            if (g != root) g->destroy_reparent_locked = true;
            if (Transform* tr = g->transform()) tr->bump_subtree_structure();
            tree_ids.push_back(g->instance_id);
            const size_t span_begin = scripts_in_tree.size();
            for (Component* c : g->components) {
                if (!c || c->destroyed) continue;
                c->destroying = true;
                if (c->class_id == ClassID::MonoBehaviour) scripts_in_tree.push_back(static_cast<MonoBehaviour*>(c));
            }
            if (disable_children_first) go_script_spans.emplace_back(span_begin, scripts_in_tree.size());
        }
#ifdef RADICAL_PHYSICS3D
        // An OnDisable callback can resync the scene before component retirement.
        physics3d::note_destroyed_hierarchy(root);
#endif
        if (disable_children_first) {
            for (auto it = go_script_spans.rbegin(); it != go_script_spans.rend(); ++it) {
                for (size_t i = it->first; i < it->second; ++i) {
                    MonoBehaviour* mb = scripts_in_tree[i];
                    if (mb->destroyed) continue;
                    stop_all_coroutines(mb);
                    cancel_invoke(mb);
                    send_disable(mb);
                }
            }
        } else {
            for (MonoBehaviour* mb : scripts_in_tree) {
                if (mb->destroyed) continue;
                stop_all_coroutines(mb);
                cancel_invoke(mb);
                send_disable(mb);
            }
        }
        // A visible renderer in the tree turns invisible: OnBecameInvisible to its (now disabled) scripts.
        for (int32_t id : tree_ids)
            if (GameObject* g = live_game_object(id)) render::visibility_game_object_off(g);
        // Lock reparenting once OnDestroy starts: Unity allows SetParent with full notifications during OnDisable,
        // but rejects SetParent during OnDestroy so the original parent is still notified on unlink.
        for (int32_t id : tree_ids)
            if (GameObject* g = live_game_object(id)) g->destroy_reparent_locked = true;
        for (MonoBehaviour* mb : scripts_in_tree) send_destroy(mb);
        // Directors' graphs go with them: their post-playback actions run (targets in this tree are skipped).
        for (int32_t id : tree_ids)
            if (GameObject* g = live_game_object(id))
                for (Component* c : std::vector<Component*>(g->components))
                    if (c && !c->destroyed && c->class_id == ClassID::PlayableDirector)
                        director_destroyed(static_cast<PlayableDirector*>(c));
        // Capture root's surviving direct parent right before bottom-up retirement unlinks root from parent->children.
        int32_t surviving_parent_id = 0;
        if (GameObject* root_live = live_game_object(tree_ids.empty() ? 0 : tree_ids.front())) {
            if (Transform* rt = root_live->transform(); rt && rt->parent && rt->parent->game_object) {
                GameObject* pgo = rt->parent->game_object;
                if (!pgo->destroyed && !pgo->destroying) surviving_parent_id = pgo->instance_id;
            }
        }
        // Retire components and GameObjects bottom-up.
        render::RenderForgetBatch render_forget_batch(tree_ids.size() > 1);
        AnimationForgetBatch anim_forget_batch(tree_ids.size() > 1);
        assets::RetiredBundleReclaimBatch bundle_reclaim_batch(tree_ids.size() > 1);
        std::vector<Object*> to_forget;
        if (tree_ids.size() > 1) to_forget.reserve(tree_ids.size() * 4);
        for (auto it = tree_ids.rbegin(); it != tree_ids.rend(); ++it) {
            GameObject* g = live_game_object(*it);
            if (!g) continue;
            std::vector<Component*> comps = g->components;
            for (Component* c : comps) {
                if (!c || c->destroyed) continue;
                if (c->class_id == ClassID::MonoBehaviour) send_destroy(static_cast<MonoBehaviour*>(c));
                if (tree_ids.size() > 1) {
                    to_forget.push_back(c);
                    retire_object(c);
                } else {
                    retire(c);
                }
            }
            if (tree_ids.size() > 1) {
                to_forget.push_back(g);
                retire_object(g);
            } else {
                retire(g);
            }
        }
        if (!to_forget.empty()) assets::forget_objects_batch(to_forget);
        if (surviving_parent_id) {
            if (GameObject* p = live_game_object(surviving_parent_id)) send_transform_children_changed(p);
        }
        return;
    }
    if (auto* c = fast_object_cast<Component>(obj)) {
        c->destroying = true;
#ifdef RADICAL_PHYSICS3D
        physics3d::note_disabled(c);
#endif
        if (c->game_object) {
            if (Transform* tr = c->game_object->transform()) tr->bump_subtree_structure();
        }
        if (c->class_id == ClassID::MonoBehaviour) disable_and_destroy_script(static_cast<MonoBehaviour*>(c));
        if (c->class_id == ClassID::PlayableDirector) director_destroyed(static_cast<PlayableDirector*>(c));
        if (auto* r = fast_object_cast<render::Renderer>(c)) render::visibility_renderer_off(r);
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
                for (const auto& slot : r->rare_->material_property_blocks) {
                    for (const auto& [id, v] : slot.props.all())
                        if (render::Texture* t = v.texture()) f(t);
                }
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
        case ClassID::Light:
            by_id(static_cast<render::Light*>(o)->cookie_id);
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
        case ClassID::SkinnedMeshRenderer: {
            auto* skin = static_cast<render::SkinnedMeshRenderer*>(o);
            renderer_refs(skin);
            by_id(skin->mesh_id);
            by_id(skin->root_bone_id);
            for (int32_t id : static_cast<const render::SkinnedMeshRenderer*>(skin)->bone_ids) by_id(id);
            break;
        }
        case ClassID::ParticleSystemRenderer: {
            auto* pr = static_cast<particles::ParticleSystemRenderer*>(o);
            renderer_refs(pr);
            by_id(pr->mesh_id);
            break;
        }
#ifdef RADICAL_PHYSICS3D
        case ClassID::MeshCollider:
            by_id(static_cast<physics3d::MeshCollider*>(o)->mesh_id);
            by_id(static_cast<physics3d::MeshCollider*>(o)->material_id);
            break;
        case ClassID::BoxCollider:
            by_id(static_cast<BoxCollider*>(o)->material_id);
            break;
        case ClassID::SphereCollider:
            by_id(static_cast<physics3d::SphereCollider*>(o)->material_id);
            break;
        case ClassID::CapsuleCollider:
            by_id(static_cast<physics3d::CapsuleCollider*>(o)->material_id);
            break;
#endif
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
                by_id(cfg.shape.mesh_id);
                by_id(cfg.shape.mesh_renderer_id);
                by_id(cfg.shape.skinned_mesh_renderer_id);
                if (cfg.texture_sheet) {
                    for (int32_t sid : cfg.texture_sheet.raw()->sprite_ids) by_id(sid);
                }
                if (cfg.sub_emitters) {
                    for (const auto& se : cfg.sub_emitters.raw()->emitters) by_id(se.system_id);
                }
                if (cfg.collision) {
                    for (int32_t pid : cfg.collision.raw()->plane_ids) by_id(pid);
                }
                if (cfg.trigger) {
                    for (int32_t cid : cfg.trigger.raw()->collider_ids) by_id(cid);
                }
            }
            break;
        }
        case ClassID::Animation: {
            auto* a = static_cast<Animation*>(o);
            by_id(a->default_clip_id);
            for (const auto& s : a->states) by_id(s->clip_id);
            break;
        }
        case ClassID::Animator: {
            auto* a = static_cast<Animator*>(o);
            f(a->controller);
            by_id(a->avatar_id);
            for (const auto& instance : a->behaviour_instances) by_id(instance.second);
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
            if (c->data)
                for (int32_t id : c->data->behaviour_ids) by_id(id);
            for (AnimationClip* clip : c->clips) f(clip);
            for (const auto& [from, to] : c->overrides) {
                f(from);
                f(to);
            }
            break;
        }
        case ClassID::AnimationClip: {
            auto* clip = static_cast<AnimationClip*>(o);
            if (!clip->data && clip->source && (clip->has_pptr_curves || clip->has_events))
                clip->ensure_bindings();
            if (clip->data) {
                const anim::ClipData& d = *clip->data;
                std::lock_guard<platform::Mutex> lock(d.resolve_mutex);
                for (size_t i = 0; i < d.pptrs.size(); i++) {
                    if (i < d.pptr_resolved.size() && d.pptr_resolved[i]) {
                        by_id(d.pptr_ids[i]);
                    } else if (d.file && d.pptrs[i].path_id != 0) {
                        if (Object* loaded = assets::find_loaded(d.file, d.pptrs[i].file_id, d.pptrs[i].path_id))
                            f(loaded);
                    }
                }
                for (const anim::Event& ev : d.events) {
                    if (ev.object_instance_id != 0) {
                        by_id(ev.object_instance_id);
                    } else if (d.file && ev.object_path_id != 0) {
                        if (Object* loaded = assets::find_loaded(d.file, ev.object_file_id, ev.object_path_id))
                            f(loaded);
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
            for (const PlayableDirector::ActivationTrackState& t : pd->activation_tracks) {
                by_id(t.track_id);
                by_id(t.target_id);
            }
            for (const PlayableDirector::AnimationTrackState& t : pd->animation_tracks) {
                by_id(t.track_id);
                by_id(t.animator_id);
                for (const auto& layer : t.layers)
                    for (const auto& clip : layer) by_id(clip.clip_id);
            }
            for (const PlayableDirector::AudioTrackState& t : pd->audio_tracks) {
                by_id(t.track_id);
                by_id(t.audio_source_id);
                for (const auto& clip : t.clips) by_id(clip.clip_id);
            }
            break;
        }
        case ClassID::AudioSource:
            f(static_cast<audio::AudioSourceComponent*>(o)->clip);
            break;
        case ClassID::RenderSettings: {
            auto* rs = static_cast<render::RenderSettings*>(o);
            by_id(rs->skybox_id);
            by_id(rs->spot_cookie_id);
            by_id(rs->default_spot_cookie_id);
            break;
        }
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
        case ClassID::SpringJoint2D:
        case ClassID::HingeJoint2D:
        case ClassID::RelativeJoint2D:
        case ClassID::TargetJoint2D:
            by_id(static_cast<physics2d::Joint2D*>(o)->connected_body_id);
            break;
        default:
            break;
    }
}

bool is_unloadable_asset_class(const Object* o) {
    switch (o->class_id) {
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::Cubemap:
        case ClassID::RenderTexture:
        case ClassID::Sprite:
        case ClassID::Material:
        case ClassID::Mesh:
        case ClassID::Avatar:
        case ClassID::AvatarMask:
        case ClassID::AnimationClip:
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
        case ClassID::AudioClip:
        case ClassID::TextAsset:
        case ClassID::Font:
        case ClassID::PhysicsMaterial2D:
        case ClassID::PhysicsMaterial:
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
size_t g_unloaded_gos_since_unload_unused = 0;
size_t g_unloaded_standalone_since_unload_unused = 0;
bool g_heavy_asset_unloaded_since_unload_unused = false;
uint32_t g_creation_at_last_unload_unused = 0;
uint32_t g_skipped_trivial_unloads = 0;
uint64_t g_unload_unused_run_count = 0;
uint64_t g_unload_unused_skip_count = 0;
int64_t (*g_trivial_unload_c_heap_probe)() = nullptr;

}  // namespace

void note_unload_unused_assets_ran() {
    g_unloaded_gos_since_unload_unused = 0;
    g_unloaded_standalone_since_unload_unused = 0;
    g_heavy_asset_unloaded_since_unload_unused = false;
    g_creation_at_last_unload_unused = next_object_creation();
    g_skipped_trivial_unloads = 0;
    g_unload_unused_run_count++;
}

void note_scene_objects_unloaded(size_t gos, size_t standalone, bool had_heavy_asset) {
    g_unloaded_gos_since_unload_unused += gos;
    g_unloaded_standalone_since_unload_unused += standalone;
    if (had_heavy_asset) g_heavy_asset_unloaded_since_unload_unused = true;
}

bool skip_trivial_single_unload_enabled() {
    // Opt-in deferral for splash/loading-screen chains; default false preserves exact Unity
    // LoadSceneMode.Single cleanup semantics unless explicitly enabled by a port.
    return env_switch("RADICAL_SKIP_TRIVIAL_SCENE_UNLOAD", false);
}

bool should_skip_trivial_single_unload(size_t& out_gos, size_t& out_standalone, uint32_t& out_created,
                                       uint32_t& out_streak) {
    if (!skip_trivial_single_unload_enabled()) return false;
    // Small runtimes (e.g. startup before DontDestroyOnLoad or unit tests) finish in <0.1 ms;
    // always run full cleanup there.
    constexpr size_t kMinLiveObjectsToDefer = 1024;
    constexpr size_t kMaxTrivialUnloadedGos = 128;
    constexpr size_t kMaxTrivialUnloadedStandalone = 256;
    constexpr uint32_t kMaxTrivialCreatedObjects = 256;
    constexpr uint32_t kMaxConsecutiveSkips = 6;
    constexpr size_t kMinFreeCHeapBytes = size_t(24) << 20;

    if (live_object_count() < kMinLiveObjectsToDefer) return false;
    if (g_heavy_asset_unloaded_since_unload_unused) return false;
    const uint32_t created = next_object_creation() - g_creation_at_last_unload_unused;
    if (g_unloaded_gos_since_unload_unused >= kMaxTrivialUnloadedGos) return false;
    if (g_unloaded_standalone_since_unload_unused >= kMaxTrivialUnloadedStandalone) return false;
    if (created >= kMaxTrivialCreatedObjects) return false;
    if (g_skipped_trivial_unloads >= kMaxConsecutiveSkips) return false;
    const int64_t free_heap =
        g_trivial_unload_c_heap_probe ? g_trivial_unload_c_heap_probe() : platform::c_heap_free_bytes();
    if (free_heap >= 0 && size_t(free_heap) < kMinFreeCHeapBytes) return false;

    g_skipped_trivial_unloads++;
    g_unload_unused_skip_count++;
    out_gos = g_unloaded_gos_since_unload_unused;
    out_standalone = g_unloaded_standalone_since_unload_unused;
    out_created = created;
    out_streak = g_skipped_trivial_unloads;
    return true;
}

uint64_t unload_unused_run_count_for_test() { return g_unload_unused_run_count; }
uint64_t unload_unused_skip_count_for_test() { return g_unload_unused_skip_count; }
void set_trivial_unload_c_heap_probe_for_test(int64_t (*probe)()) { g_trivial_unload_c_heap_probe = probe; }

UnloadUnusedAssetsStats unload_unused_assets(const char* where) {
    UnloadUnusedAssetsStats stats;
    if (!env_switch("RADICAL_UNLOAD_UNUSED_ASSETS", true)) {
        note_unload_unused_assets_ran();
        gc::collect_at_transition(where ? where : "UnloadUnusedAssets");
        return stats;
    }
    if (g_unloading_unused) return stats;
    g_unloading_unused = true;
    struct Guard {
        ~Guard() { g_unloading_unused = false; }
    } guard;
    text::Font::evict_all_reloadable_faces();
    note_unload_unused_assets_ran();

    const double t0 = platform::now();
    // Where the time goes, for the log line: classify (snapshot + roots), mark (native + serialized reachability),
    // probe (the GC weak-handle probe, its collections included), retire (the dead objects and the graveyard).
    double t_classify = 0, t_mark = 0, t_probe = 0, t_retire = 0;
    double t_stage = t0;
    auto stage_done = [&t_stage](double& into) {
        const double now = platform::now();
        into += (now - t_stage) * 1000.0;
        t_stage = now;
    };

    // Snapshot all live objects once and classify into unconditional roots vs unload candidates.
    std::vector<Object*> all;
    {
        ObjectSnapshot snap = all_objects();
        all.reserve(snap.size());
        for (Object* o : snap)
            if (!o->destroying && !o->destroyed) all.push_back(o);
    }

    constexpr uint16_t kDontUnloadUnusedAsset = 32u;  // UnityEngine.HideFlags.DontUnloadUnusedAsset
    // The snapshot's objects by their registry slot (each registered object has its own, core/object.cpp), and a mark
    // per slot: a lookup is an index, not a hash, for the hundred thousand objects and references a scene change
    // visits. An object outside the snapshot (made since, or not registered) isn't at its slot here, so it is never
    // marked or unloaded, as before. RADICAL_UNLOAD_SLOT_MARKS=0 uses hash sets instead, for A/B runs.
    static const bool slot_marks = env_switch("RADICAL_UNLOAD_SLOT_MARKS", true);
    uint32_t slot_end = 0;
    std::vector<Object*> by_slot;
    std::vector<uint8_t> alive_mark;
    std::unordered_set<const Object*> live_set, alive_set;
    if (slot_marks) {
        for (Object* o : all) slot_end = std::max(slot_end, o->slot + 1);
        by_slot.assign(slot_end, nullptr);
        for (Object* o : all) by_slot[o->slot] = o;
        alive_mark.assign(slot_end, 0);
    } else {
        live_set.reserve(all.size());
        alive_set.reserve(all.size());
        for (Object* o : all) live_set.insert(o);
    }
    // For objects already known to belong to `all` (e.g. `candidates`), skip the `by_slot` identity load.
    auto is_snapshot_alive = [&](const Object* o) {
        return slot_marks ? alive_mark[o->slot] != 0 : alive_set.count(o) != 0;
    };

    std::vector<Object*> candidates;
    std::vector<Object*> work;
    candidates.reserve(all.size());
    work.reserve(all.size());

    auto mark_alive = [&](Object* target) {
        if (!target || target->destroying || target->destroyed) return;
        if (slot_marks) {
            const uint32_t s = target->slot;
            if (s >= slot_end) return;
            uint8_t& m = alive_mark[s];
            if (m) return;  // already marked (no object is retired before Pass 4, so a live marked slot is this target)
            if (by_slot[s] != target) return;
            m = 1;
            work.push_back(target);
        } else {
            if (live_set.count(target) == 0) return;
            if (alive_set.insert(target).second) work.push_back(target);
        }
    };

    // Standalone objects still owned by currently loaded scenes stay rooted until their scene unloads.
    // Pre-mark them via find_object() rather than hashing every live object against an unordered_set.
    for (const SceneRecord& s : g_scenes) {
        if (auto it = g_scene_standalone_ids.find(s.handle); it != g_scene_standalone_ids.end()) {
            for (int32_t id : it->second) {
                if (Object* so = find_object(id)) mark_alive(so);
            }
        }
    }

    render::RenderTexture* active_rt = render::active_target();
    for (Object* o : all) {
        if (is_snapshot_alive(o)) continue;  // already rooted (e.g. loaded scene standalone)
        bool is_root = false;
        if ((o->hide_flags & kDontUnloadUnusedAsset) != 0) {
            is_root = true;
        } else if (o->preload_pinned) {
            is_root = true;  // loaded ahead of its first use (player/first_use.h)
        } else if (o->class_id == ClassID::Shader || o->class_id == ClassID::MonoScript) {
            is_root = true;
        } else if (o == active_rt) {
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
            } else if (o->class_id == ClassID::MonoBehaviour && !assets::has_handle(o)) {
                // Runtime-added MonoBehaviour on a prefab cannot be re-deserialized if its wrapper were collected.
                is_root = true;
            }
        } else if (!o->persistent_asset && !o->from_scene_file && !is_unloadable_asset_class(o)) {
            is_root = true;
        }

        if (is_root) {
            if (slot_marks) {
                alive_mark[o->slot] = 1;
                work.push_back(o);
            } else if (alive_set.insert(o).second) {
                work.push_back(o);
            }
        } else {
            candidates.push_back(o);
        }
    }

    if (candidates.empty()) {
        gc::collect_at_transition(where ? where : "UnloadUnusedAssets");
        return stats;
    }

    stage_done(t_classify);

    // Engine global native roots (lightmaps, global shader textures, MaterialPropertyBlocks, queued draws).
    for (const auto& map : render::lightmaps()) {
        mark_alive(map.color());
        mark_alive(map.direction());
        mark_alive(map.shadow_mask());
    }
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
    {
        std::vector<Object*> async_roots;
        collect_async_op_roots(async_roots);
        for (Object* r : async_roots) mark_alive(r);
    }

    assets::ManagedRefScanSession ref_scan_session;
    auto drain_work = [&]() {
        auto visit_fn = [](Object* target, void* ctx) { (*static_cast<decltype(mark_alive)*>(ctx))(target); };
        for (;;) {
            while (!work.empty()) {
                Object* o = work.back();
                work.pop_back();
                for_each_native_ref(o, mark_alive);
                if (o->class_id == ClassID::MonoBehaviour) {
                    auto* mb = static_cast<MonoBehaviour*>(o);
                    if (Il2CppObject* w = managed::bound_wrapper(mb)) {
                        if (Il2CppClass* k = mb->managed_class.load(std::memory_order_acquire)) {
                            ref_scan_session.scan(w, k, visit_fn, &mark_alive);
                        }
                    }
                }
            }
            ref_scan_session.flush(visit_fn, &mark_alive);
            if (work.empty()) break;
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
            if (is_snapshot_alive(o) || !managed::has_wrapper(o)) continue;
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

    stage_done(t_mark);

    // Pass 2: GC weak-handle liveness probe for remaining wrapped candidates.
    std::vector<Object*> wrapped_candidates;
    for (Object* o : candidates) {
        if (is_snapshot_alive(o)) continue;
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
            stage_done(t_probe);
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

    stage_done(t_mark);

    // Pass 4: collect unreachable candidates, retire holders before leaf assets, and flush graveyard when safe.
    std::vector<Object*> dead;
    dead.reserve(candidates.size());
    for (Object* o : candidates) {
        if (!is_snapshot_alive(o)) {
            dead.push_back(o);
        } else {
            stats.kept++;
        }
    }

    if (!dead.empty()) {
        std::stable_sort(dead.begin(), dead.end(),
                         [](const Object* a, const Object* b) { return unload_retire_tier(a) < unload_retire_tier(b); });
        assets::forget_objects_batch(dead);
        // References to retired Textures, Materials, Meshes, Sprites, AnimationClips, RuntimeAnimatorControllers, and
        // AudioClips are dropped in one sweep per subsystem after the loop instead of one sweep per retired asset.
        // RADICAL_UNLOAD_BATCH_FORGET=0: one sweep per retired asset, for A/B runs.
        static const bool batch_forget = env_switch("RADICAL_UNLOAD_BATCH_FORGET", true);
        {
        render::RenderForgetBatch render_forget_batch(batch_forget);
        AnimationForgetBatch anim_forget_batch(batch_forget);
        audio::ClipForgetBatch audio_forget_batch(batch_forget);
        assets::RetiredBundleReclaimBatch bundle_reclaim_batch(true);
        for (Object* o : dead) {
            if (o->destroying || o->destroyed) continue;
            stats.unloaded++;
            switch (o->class_id) {
                case ClassID::Texture:
                case ClassID::Texture2D:
                case ClassID::Cubemap:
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
        assets::note_possible_retired_bundle_release();
        }  // forget batches: one sweep across renderers/UI/materials/animators/audio for all retired assets
        if (managed::dispatch_depth() == 0) flush_graveyard_and_prune_ticks();
    }
    particles::prune_system_config_cache();

    stage_done(t_retire);
    if (!ran_gc) gc::collect_at_transition(where ? where : "UnloadUnusedAssets");
    stage_done(t_probe);

    const double ms = (platform::now() - t0) * 1000.0;
    RLOG("assets",
         "UnloadUnusedAssets(%s): unloaded %zu assets (%zu tex, %zu sprite, %zu mat, %zu mesh, %zu anim, %zu audio, "
         "%zu prefab, %zu other), kept %zu in %.2f ms%s (%zu objects; classify %.1f, mark %.1f, gc %.1f, retire %.1f ms)",
         where ? where : "script", stats.unloaded, stats.textures, stats.sprites, stats.materials, stats.meshes,
         stats.animation_clips, stats.audio_clips, stats.prefabs, stats.other, stats.kept, ms,
         stats.gc_probed ? " [gc]" : "", all.size(), t_classify, t_mark, t_probe, t_retire);
    return stats;
}

void retire_assets_batch(std::vector<Object*> doomed) {
    if (doomed.empty()) return;
    std::unordered_set<Object*> seen;
    seen.reserve(doomed.size());
    std::vector<Object*> clean;
    clean.reserve(doomed.size());
    auto add = [&](Object* o) {
        if (o && !o->destroying && !o->destroyed && seen.insert(o).second) clean.push_back(o);
    };
    for (Object* o : doomed) {
        if (!o || o->destroying || o->destroyed) continue;
        if (o->class_id == ClassID::GameObject) {
            std::vector<GameObject*> tree;
            collect_hierarchy(static_cast<GameObject*>(o), tree);
            for (GameObject* g : tree) {
                add(g);
                if (g) {
                    for (Component* c : g->components) add(c);
                }
            }
        } else {
            add(o);
        }
    }
    if (clean.empty()) return;
    std::stable_sort(clean.begin(), clean.end(),
                     [](const Object* a, const Object* b) { return unload_retire_tier(a) < unload_retire_tier(b); });
    assets::forget_objects_batch(clean);
    {
        const bool batch = clean.size() > 1;
        render::RenderForgetBatch render_forget_batch(batch);
        AnimationForgetBatch anim_forget_batch(batch);
        audio::ClipForgetBatch audio_forget_batch(batch);
        assets::RetiredBundleReclaimBatch bundle_reclaim_batch(true);
        for (Object* o : clean) {
            if (!o->destroying && !o->destroyed) retire_object(o);
        }
        assets::note_possible_retired_bundle_release();
    }
    if (managed::dispatch_depth() == 0) flush_graveyard_and_prune_ticks();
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
    kRefPhysMat3D = 1u << 12,
    kRefOther = 1u << 13,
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
        case ClassID::Cubemap:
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
        case ClassID::PhysicsMaterial:
            return kRefPhysMat3D;
        case ClassID::MonoBehaviour:
            // Standalone ScriptableObjects have game_object == nullptr and aren't in GameObject::components.
            return static_cast<const MonoBehaviour*>(o)->game_object ? kRefComponent : kRefOther;
        case ClassID::Placeholder:
            // Non-component placeholders (NavMeshSettings, Avatar, ...) aren't components.
            return static_cast<const Placeholder*>(o)->component ? (kRefComponent | kRefOther) : kRefOther;
        default:
            return o->is_component() ? (kRefComponent | kRefOther) : kRefOther;
    }
}

// Conservative superset of target categories that for_each_native_ref() can emit for an object of class `id`
// (`component`: whether it is a component, so it references its GameObject).
// Every ClassID case in for_each_native_ref() MUST be listed here with a mask covering all emitted target categories.
constexpr uint32_t source_ref_mask(ClassID id, bool component) {
    uint32_t mask = component ? kRefGameObject : kRefNone;
    switch (id) {
        case ClassID::GameObject:
            return kRefComponent | kRefTransform | kRefCamera;
        case ClassID::Transform:
        case ClassID::RectTransform:
            return mask | kRefTransform;
        case ClassID::Camera:
        case ClassID::Light:
            return mask | kRefTexture;
        case ClassID::Canvas:
            return mask | kRefCamera;
        case ClassID::CanvasRenderer:
            return mask | kRefMesh | kRefTexture | kRefMaterial;
        case ClassID::Sprite:
            return kRefTexture;
        case ClassID::Font:
            return kRefMaterial | kRefTexture | kRefOther;
        case ClassID::SpriteRenderer:
        case ClassID::SpriteMask:
        case ClassID::SpriteShapeRenderer:
            return mask | kRefMaterial | kRefTexture | kRefSprite;
        case ClassID::MeshRenderer:
        case ClassID::TilemapRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
            return mask | kRefMaterial | kRefTexture;
        case ClassID::SkinnedMeshRenderer:
            return mask | kRefMaterial | kRefTexture | kRefMesh | kRefTransform;
        case ClassID::ParticleSystemRenderer:
            return mask | kRefMaterial | kRefTexture | kRefMesh;
        case ClassID::MeshCollider:
            return mask | kRefMesh | kRefPhysMat3D;
        case ClassID::BoxCollider:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
            return mask | kRefPhysMat3D;
        case ClassID::MeshFilter:
            return mask | kRefMesh;
        case ClassID::ParticleSystem:
            return mask | kRefTransform | kRefSprite | kRefComponent | kRefTexture;
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
            return kRefAnim | kRefOther;  // StateMachineBehaviour templates
        case ClassID::AudioSource:
            return mask | kRefAudioClip;
        case ClassID::RenderSettings:
            return kRefMaterial | kRefTexture;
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
        case ClassID::SpringJoint2D:
        case ClassID::HingeJoint2D:
        case ClassID::RelativeJoint2D:
        case ClassID::TargetJoint2D:
            return mask | kRefComponent | kRefOther;
        case ClassID::Tilemap:
        case ClassID::Animation:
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

std::vector<ClassID> native_ref_source_classes_for_test() {
    return {
        ClassID::GameObject,
        ClassID::Transform,
        ClassID::RectTransform,
        ClassID::Camera,
        ClassID::Canvas,
        ClassID::CanvasRenderer,
        ClassID::Sprite,
        ClassID::Font,
        ClassID::Light,
        ClassID::SpriteRenderer,
        ClassID::SpriteMask,
        ClassID::SpriteShapeRenderer,
        ClassID::MeshRenderer,
        ClassID::TilemapRenderer,
        ClassID::LineRenderer,
        ClassID::TrailRenderer,
        ClassID::SkinnedMeshRenderer,
        ClassID::ParticleSystemRenderer,
#ifdef RADICAL_PHYSICS3D
        ClassID::MeshCollider,
        ClassID::BoxCollider,
        ClassID::SphereCollider,
        ClassID::CapsuleCollider,
#endif
        ClassID::MeshFilter,
        ClassID::Tilemap,
        ClassID::ParticleSystem,
        ClassID::Animation,
        ClassID::Animator,
        ClassID::AnimatorController,
        ClassID::AnimatorOverrideController,
        ClassID::AnimationClip,
        ClassID::PlayableDirector,
        ClassID::AudioSource,
        ClassID::RenderSettings,
        ClassID::Material,
        ClassID::Rigidbody2D,
        ClassID::CircleCollider2D,
        ClassID::PolygonCollider2D,
        ClassID::BoxCollider2D,
        ClassID::CompositeCollider2D,
        ClassID::EdgeCollider2D,
        ClassID::CapsuleCollider2D,
        ClassID::SpringJoint2D,
        ClassID::HingeJoint2D,
        ClassID::RelativeJoint2D,
        ClassID::TargetJoint2D,
    };
}

uint32_t source_ref_mask_for_test(ClassID id, bool component) { return source_ref_mask(id, component); }

bool verify_native_ref_mask_for_test(Object* o) {
    if (!o) return true;
    const uint32_t exact_mask = source_ref_mask(o);
    const uint32_t class_mask = source_ref_mask(o->class_id, true);
    bool ok = true;
    for_each_native_ref(o, [&](Object* target) {
        if (!target) return;
        const uint32_t cat = object_ref_category(target);
        if ((exact_mask & cat) == 0 || (class_mask & cat) == 0) ok = false;
    });
    return ok;
}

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
        for (const auto& map : render::lightmaps()) {
            if (auto* t = map.color()) reach(t);
            if (auto* t = map.direction()) reach(t);
            if (auto* t = map.shadow_mask()) reach(t);
        }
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

std::vector<Camera*> cameras() {
    std::vector<Camera*> out = objects_of_class<Camera>(ClassID::Camera);
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const Camera* c) {
                                 return c->persistent_asset || !c->game_object || c->game_object->persistent_asset;
                             }),
              out.end());
    for (Camera* c : out) {
        if (c->enable_order == 0 && camera_is_active_and_enabled(c)) sync_camera_enable_order(c);
    }
    std::sort(out.begin(), out.end(), camera_depth_order_less);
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
        const bool record_frames = env_switch("RADICAL_FRAMES", options.record_frames);
        stats::set_frames_enabled(record_frames);
        if (!record_frames) RLOG("stats", "per-frame record (frames.tsv) disabled (set RADICAL_FRAMES=1 to enable)");
        // state.tsv too, when RADICAL_STATE_HASH asks for it (state_hash.h).
        state_hash::init(slash == std::string::npos ? std::string(".") : options.report_path.substr(0, slash));
        // draw-log.tsv, when RADICAL_DRAW_LOG asks for it (render/draw_log.h).
        render::draw_log::init(slash == std::string::npos ? std::string(".") : options.report_path.substr(0, slash));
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
    // Guarantee the frame-scoped Bundle boost is always released even if startup fails, throws,
    // or exits before stats::record_frame() runs at the end of frame 0.
    struct BundleFrameBoostGuard {
        ~BundleFrameBoostGuard() { serialize::Bundle::end_frame_boost(); }
    } bundle_frame_boost_guard;
    {
        assets::LoadedScene scene;
        bool loaded;
        {
            profile::Scope timed(profile::counter("player: first scene load"));
            if (!assets::settings().scenes.empty())
                first_use::scene_load_begin(scene_name_from_path(assets::settings().scenes[0]));
            serialize::Bundle::boost_for_frame();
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
        record_scene_standalone(rec.handle, scene.standalone_objects, scene.game_objects);
#ifdef RADICAL_NAVMESH
        navigation::activate(rec.handle, std::move(scene.navmesh));
#endif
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
    // Boot-time ResourceRequests complete after sceneLoaded, still on frame zero, before Start.
    tick_async_scene_ops("startup", true);
    render::warmup_scene_shaders();
    render::prewarm_scene_tilemaps();
    render::prewarm_scene_textures(initial_scene_handle, &initial_scene_gos, &initial_scene_standalone);
    if (const SceneRecord* rec = initial_scene_handle > 0 ? find_scene(initial_scene_handle) : nullptr)
        first_use::scene_load_end(initial_scene_handle, rec->name);
    g_post_start_shader_warmup = true;
    queue_post_start_prewarm(initial_scene_handle);
    probe_progress("after scene Awake/OnEnable");

    // options.frames <= 0: no limit; the run ends when the game quits or the window is closed.
    const bool limited = options.frames > 0;
    const bool prof_on = profile::enabled();
    const auto send_all = (prof_on && profile::scripts_timed()) ? &send_all_impl<true> : &send_all_impl<false>;
    profile::Counter* const c_phys3d_interp = prof_on ? profile::counter("physics3d: interpolate") : nullptr;
    profile::Counter* const c_phys2d_frame = prof_on ? profile::counter("physics2d: frame_update") : nullptr;
    profile::Counter* const c_nav_update = prof_on ? profile::counter("navigation: update") : nullptr;
    profile::Counter* const c_nav_sync = prof_on ? profile::counter("navigation: sync_agents") : nullptr;
    profile::Counter* const c_anim_legacy = prof_on ? profile::counter("anim: legacy") : nullptr;
    profile::Counter* const c_trails = prof_on ? profile::counter("render: update_trails") : nullptr;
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
            flush_post_start_prewarms();
        }
        if (frame == 0) probe_progress("after Start");
        {
            static profile::Counter* const focus = profile::counter("player: focus");
            profile::Scope timed(focus);
            deliver_focus(where);
        }

        player_loop::run_to(player_loop::Native::PhysicsResetInterpolatedTransformPosition);
        physics2d::reset_interpolation();
#ifdef RADICAL_PHYSICS3D
        physics3d::reset_interpolation();
#endif
        // Fixed-step catch-up loop (timing::step_fixed_time): evaluates each step with the current
        // fixedDeltaTime, skips paused frames after the initial step, bounds per-frame work with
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
            send_all(g_tick_lists.fixed_update, steps ? where + " step " + std::to_string(steps) : where);
            anim::update_fixed(step_dt, state.time_scale);  // FixedUpdate.DirectorFixedUpdate
            render::flush_animated_rect_transforms();
#ifdef RADICAL_PHYSICS3D
            player_loop::run_to(player_loop::Native::PhysicsFixedUpdate);
            const bool allow_p2d_overlap =
                !player_loop::has_delegates() &&
                physics2d::has_fixed_step_work() &&
                !physics2d::shares_transform_with_3d_rigidbody();
            if (physics3d::fixed_update_begin(step_dt, allow_p2d_overlap)) {
                // PxScene::simulate() is in flight on background worker(s); run disjoint
                // Physics2D simulation (without callbacks) concurrently on the main thread.
                const bool stepped_2d = physics2d::fixed_update_step_only(step_dt, state.fixed_time);
                physics3d::fixed_update_finish();
                player_loop::run_to(player_loop::Native::Physics2DFixedUpdate);
                if (stepped_2d) {
                    icalls::set_phase(where + " Physics2D");
                    physics2d::fixed_update_dispatch_only();
                }
            } else {
                player_loop::run_to(player_loop::Native::Physics2DFixedUpdate);
                icalls::set_phase(where + " Physics2D");
                physics2d::fixed_update(step_dt, state.fixed_time);
            }
#else
            player_loop::run_to(player_loop::Native::Physics2DFixedUpdate);
            icalls::set_phase(where + " Physics2D");
            physics2d::fixed_update(step_dt, state.fixed_time);
#endif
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
            const float audio_fixed_dt = (state.time_scale > 1e-6) ? float(step_dt / state.time_scale) : step_dt;
            audio::update_fixed(audio_fixed_dt);
            player_loop::end_fixed_step();
            state_hash::fixed_step(frame, steps);  // RADICAL_STATE_HASH=fixed only
            steps++;
        }
        frame_counts::add(frame_counts::FixedSteps, uint32_t(steps));
        state.in_fixed_update = false;
        player_loop::end_fixed_steps();
        {
            profile::Scope timed(updates);
#ifdef RADICAL_PHYSICS3D
            player_loop::run_to(player_loop::Native::PhysicsUpdate);
            if (state.fixed_delta_time > 0) {
                std::optional<profile::Scope> sc;
                if (c_phys3d_interp) sc.emplace(c_phys3d_interp);
                physics3d::interpolate(float((state.time - state.fixed_time) / state.fixed_delta_time));
            }
#endif
            player_loop::run_to(player_loop::Native::Physics2DUpdate);
            {
                std::optional<profile::Scope> sc;
                if (c_phys2d_frame) sc.emplace(c_phys2d_frame);
                physics2d::frame_update(state.delta_time, state.time);
            }
#ifdef RADICAL_NAVMESH
            player_loop::run_to(player_loop::Native::AIUpdate);
            {
                std::optional<profile::Scope> sc;
                if (c_nav_update) sc.emplace(c_nav_update);
                navigation::update_obstacles(state.delta_time);
                navigation::update_agents(state.delta_time);
            }
#endif
            player_loop::run_to(player_loop::Native::ScriptRunBehaviourUpdate);
            send_all(g_tick_lists.update, where);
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
            {
                static profile::Counter* const update_destroys = profile::counter("player: update destroys");
                profile::Scope timed_upd_d(update_destroys);
                flush_pending_destroys(update_pass_destroys);
            }
            player_loop::run_to(player_loop::Native::ScriptRunDelayedTasks);
            player_loop::execute_synchronization_context_tasks();
            player_loop::run_to(player_loop::Native::DirectorUpdate);
            {
                std::optional<profile::Scope> sc;
                if (c_directors) sc.emplace(c_directors);
                update_directors(where);
            }
#ifdef RADICAL_NAVMESH
            player_loop::run_to(player_loop::Native::AIUpdatePostScript);
            {
                std::optional<profile::Scope> sc;
                if (c_nav_sync) sc.emplace(c_nav_sync);
                navigation::sync_agents();
            }
#endif
            player_loop::run_to(player_loop::Native::DirectorUpdateAnimationBegin);
            update_animators();
            player_loop::run_to(player_loop::Native::LegacyAnimationUpdate);
            {
                std::optional<profile::Scope> sc;
                if (c_anim_legacy) sc.emplace(c_anim_legacy);
                anim::update_legacy(state.delta_time);
            }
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
            send_all(g_tick_lists.late_update, where);
            flush_director_post_playback();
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
            {
                std::optional<profile::Scope> sc;
                if (c_trails) sc.emplace(c_trails);
                render::update_trails();
            }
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
            static profile::Counter* const present = profile::counter("player: present");
            profile::Scope timed(present);
            render::present_frame();
            render::release_frame_shader_cache();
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
        text::Font::evict_idle_faces(state.frame_count > 0 ? uint64_t(state.frame_count) : 0);
        gc::frame_slice(timing::frame_work_seconds(), steps);  // the incremental GC's slice between frames, in the frame's work (scripting/gc.h)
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
#ifndef __vita__
    // PC: a frame limit, window close and Application.Quit all finish the player here. Unity's
    // frameCount has advanced, but no new frame runs. Scripts can still save before teardown.
    if (rc == 0) {
        ++state.frame_count;
        send_application_message(&Messages::on_application_quit, "OnApplicationQuit", "shutdown");
    }
#endif
    icalls::set_phase("shutdown");
    player_loop::log_summary();
    if (profile::enabled()) anim::log_skip_write_summary();
    flush_graveyard_and_prune_ticks();
    save_player_prefs();
    audio::shutdown();
#ifdef RADICAL_PHYSICS3D
    physics3d::shutdown();
#endif
    first_use::shutdown();
    stats::run_end();
    state_hash::shutdown();
    render::release_frame_shader_cache();
    render::shutdown_skin_workers();
    render::draw_log::shutdown();
    particles::release_gpu_resources();
    probe_progress("end of run");
    report::write(options.report_path);
    return rc;
}

TableMemory table_memory() {
    TableMemory m;
    m.find_index.add(vector_heap_bytes(g_find.named));
    m.find_index.add(vector_heap_bytes(g_find.unnamed));
    HeapBytes& sc = m.script_lists;
    if (g_script_order.all) sc.add(vector_heap_bytes(*g_script_order.all));
    sc.add(vector_heap_bytes(g_script_order.by_message));
    for (const auto& [message, list] : g_script_order.by_message)
        if (list) sc.add(vector_heap_bytes(*list));
    for (const ActiveTickList* t : {&g_tick_lists.fixed_update, &g_tick_lists.update, &g_tick_lists.late_update,
                                    &g_tick_lists.on_render_object}) {
        if (t->current) sc.add(vector_heap_bytes(*t->current));
    }
    sc.add(vector_heap_bytes(g_pending_starts));
    sc.add(vector_heap_bytes(g_pending_destroys));
    return m;
}

}  // namespace radical::player
