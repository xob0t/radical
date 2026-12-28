// uGUI native objects, serialized loaders, canvas lifecycle, and CanvasRenderer drawing.
#include "render/ui.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/det_math.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "player/active.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/formats.h"
#include "render/material.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "core/mutex.h"

namespace radical::render {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

using detail::color_bits_equal;
using detail::float_bits_equal;

float compute_inherited_alpha(const GameObject* go) {
    float a = 1.0f;
    for (const GameObject* cur = go; cur && !cur->is_destroyed();) {
        bool ignore_parents = false;
        for (Component* c : cur->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::CanvasGroup) {
                auto* cg = static_cast<CanvasGroup*>(c);
                if (cg->enabled) {
                    a *= std::clamp(cg->alpha, 0.0f, 1.0f);
                    if (cg->ignore_parent_groups) ignore_parents = true;
                }
            }
        }
        if (ignore_parents) break;
        Transform* t = cur->transform();
        cur = (t && t->parent && !t->parent->is_destroyed()) ? t->parent->game_object : nullptr;
    }
    return a;
}

// The two dimension messages: a RectTransform's own size changed, or a direct child's did (sent only when the parent's
// sendChildDimensionsChange is on, which uGUI's LayoutGroup sets in OnEnable).
constexpr const char* kDimensionMessages[2] = {"OnRectTransformDimensionsChange", "OnChildRectTransformDimensionsChange"};

// Walks ancestors looking for the MethodInfo of a dimension message (cached per class and message).
// UnityEngine.EventSystems.UIBehaviour's base virtual is an empty stub; classes that do not override it are skipped.
struct DimensionsMethodEntry {
    const MethodInfo* method = nullptr;
    std::string phase;
};

const DimensionsMethodEntry& dimensions_change_entry(Il2CppClass* klass, DimensionMessage message) {
    static std::unordered_map<Il2CppClass*, DimensionsMethodEntry> cache[2];
    const int m_index = message == DimensionMessage::Child ? 1 : 0;
    const char* name = kDimensionMessages[m_index];
    auto it = cache[m_index].find(klass);
    if (it != cache[m_index].end()) return it->second;
    DimensionsMethodEntry entry;
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        if (il2cpp::il2cpp_class_get_name && il2cpp::il2cpp_class_get_namespace) {
            const char* cname = il2cpp::il2cpp_class_get_name(k);
            const char* ns = il2cpp::il2cpp_class_get_namespace(k);
            if (cname && ns && std::strcmp(cname, "UIBehaviour") == 0 &&
                std::strcmp(ns, "UnityEngine.EventSystems") == 0)
                break;
        }
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (il2cpp::il2cpp_method_get_param_count(m) == 0 && il2cpp::il2cpp_method_is_instance(m) &&
                std::strcmp(il2cpp::il2cpp_method_get_name(m), name) == 0) {
                entry.method = m;
                break;
            }
        }
        if (entry.method) break;
    }
    if (entry.method) entry.phase = managed::class_full_name(klass) + "." + name;
    return cache[m_index].emplace(klass, std::move(entry)).first->second;
}

// RectTransforms an Animator resized this pass, with their rects from before its first write (rect_transform_animated).
std::vector<std::pair<int32_t, Rect>> g_animated_rects;

DimensionsChangeObserver g_dimensions_observer = nullptr;

// One message to one behaviour, collected before any is sent (a handler may change the hierarchy).
struct DimensionTarget {
    int32_t id;
    DimensionMessage message;
};

inline bool wants_dimensions_change(MonoBehaviour* mb, DimensionMessage message, bool include_disabled = false) {
    if (!include_disabled && !mb->enabled) return false;
    if (g_dimensions_observer) return true;
    Il2CppClass* k = mb->managed_class.load(std::memory_order_acquire);
    return k && dimensions_change_entry(k, message).method != nullptr;
}

void collect_go_targets(GameObject* go, DimensionMessage message, std::vector<DimensionTarget>& out,
                        bool include_disabled = false) {
    for (Component* c : go->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::MonoBehaviour) {
            auto* mb = static_cast<MonoBehaviour*>(c);
            // Also before Awake, as Unity sends it.
            if (wants_dimensions_change(mb, message, include_disabled)) out.push_back({mb->instance_id, message});
        }
    }
}

// A RectTransform whose size changed by (dw, dh), in Unity's order (the conformance probes childdims and
// childdims-inactive): first its child RectTransforms whose size changed too (a child's rect is (anchorMax -
// anchorMin) * the parent's rect + sizeDelta, so it changes by the anchors' span times the parent's change; a
// fixed-size child hears nothing), each the same way; then its own behaviours' OnRectTransformDimensionsChange; then,
// when its parent's sendChildDimensionsChange is on, the parent's behaviours' OnChildRectTransformDimensionsChange
// (uGUI's LayoutGroup lays its children out again). Unity delivers both messages to disabled behaviours and to
// RectTransforms on inactive GameObjects as well.
void collect_resized_mb_ids(RectTransform* rt, float dw, float dh, std::vector<DimensionTarget>& out) {
    constexpr float eps = 1e-4f;
    if (!rt || rt->is_destroyed() || (std::fabs(dw) <= eps && std::fabs(dh) <= eps)) return;
    GameObject* go = rt->game_object;
    if (!go || go->is_destroyed() || go->persistent_asset) return;
    for (Transform* ch : rt->children) {
        if (!ch || ch->class_id != ClassID::RectTransform) continue;
        auto* crt = static_cast<RectTransform*>(ch);
        collect_resized_mb_ids(crt, (crt->anchor_max.x - crt->anchor_min.x) * dw,
                               (crt->anchor_max.y - crt->anchor_min.y) * dh, out);
    }
    collect_go_targets(go, DimensionMessage::Self, out, /*include_disabled=*/true);
    Transform* parent = rt->parent;
    if (parent && !parent->is_destroyed() && parent->class_id == ClassID::RectTransform &&
        static_cast<RectTransform*>(parent)->send_child_dimensions_change && parent->game_object &&
        !parent->game_object->is_destroyed() && !parent->game_object->persistent_asset)
        collect_go_targets(parent->game_object, DimensionMessage::Child, out, /*include_disabled=*/true);
}

void send_dimensions_change(const std::vector<DimensionTarget>& targets, bool include_disabled = false,
                            bool include_inactive = false) {
    if (targets.empty()) return;
    icalls::PhaseScope phase;
    for (const DimensionTarget& t : targets) {
        Object* o = find_object(t.id);
        if (!o || o->is_destroyed() || o->class_id != ClassID::MonoBehaviour) continue;
        auto* mb = static_cast<MonoBehaviour*>(o);
        if ((!include_disabled && !mb->enabled) || !mb->game_object || mb->game_object->is_destroyed() ||
            mb->game_object->persistent_asset || (!include_inactive && !player::active_in_hierarchy(mb->game_object)))
            continue;
        if (g_dimensions_observer) g_dimensions_observer(t.id, t.message);
        Il2CppClass* k = mb->managed_class.load(std::memory_order_acquire);
        if (!k) continue;
        const DimensionsMethodEntry& entry = dimensions_change_entry(k, t.message);
        if (!entry.method) continue;
        Il2CppObject* wrapper = managed::wrapper_of(mb);
        if (!wrapper) continue;
        icalls::set_phase(entry.phase);
        managed::invoke(entry.method, wrapper, nullptr, entry.phase.c_str());
    }
}

void invoke_canvas_static_event(int slot, const char* method_name, const char* field_name, const char* phase_name) {
    Il2CppClass* cls = render_classes().canvas;
    if (!cls) return;
    struct CachedEvent {
        Il2CppClass* cls = nullptr;
        const MethodInfo* method = nullptr;
        FieldInfo* field = nullptr;
        bool resolved = false;
    };
    static CachedEvent cache[2];
    CachedEvent& ce = cache[slot & 1];
    if (!ce.resolved || ce.cls != cls) {
        ce.cls = cls;
        ce.method = il2cpp::il2cpp_class_get_method_from_name(cls, method_name, 0);
        ce.field = (!ce.method && il2cpp::il2cpp_array_data_ptr != nullptr)
                       ? il2cpp::il2cpp_class_get_field_from_name(cls, field_name)
                       : nullptr;
        ce.resolved = true;
    }
    if (!ce.method && !ce.field) return;
    icalls::PhaseScope phase(phase_name, std::strlen(phase_name));
    if (ce.method) {
        managed::invoke(ce.method, nullptr, nullptr, phase_name);
        return;
    }
    Il2CppObject* del = nullptr;
    il2cpp::il2cpp_field_static_get_value(ce.field, &del);
    if (del) managed::invoke_dn2cpp_delegate(del, phase_name);
}

std::atomic<uint64_t> g_canvas_enable_seq{0};
std::atomic<uint64_t> g_canvas_enable_gen{1};

bool live_active_canvas(Canvas* c) {
    return c && !c->is_destroyed() && !c->persistent_asset && c->enabled && c->game_object &&
           !c->game_object->is_destroyed() && !c->game_object->persistent_asset &&
           player::active_in_hierarchy(c->game_object);
}

// Active-Canvas index maintained by GameObject/Component activity and Behaviour.enabled hooks
// (modeled on animator.cpp's ActiveAnimatorTable). Keeps prepare_canvases(), sorted_overlay_canvases(),
// and canvases_for_camera() O(active canvases) instead of scanning hundreds of inactive scene/pooled canvases.
struct ActiveCanvasTable {
    platform::Mutex mutex;
    std::vector<Canvas*> entries;
    std::shared_ptr<const std::vector<Canvas*>> sorted_cache = std::make_shared<std::vector<Canvas*>>();
    std::atomic<uint64_t> version{0};
    uint64_t sorted_version = 0;
    std::atomic<size_t> count{0};

    void remove_locked(Canvas* c) {
        if (!c || c->active_slot < 0) return;
        const size_t idx = size_t(c->active_slot);
        if (idx < entries.size() && entries[idx] == c) {
            Canvas* last = entries.back();
            entries[idx] = last;
            last->active_slot = int32_t(idx);
            entries.pop_back();
            version.fetch_add(1, std::memory_order_release);
            count.store(entries.size(), std::memory_order_release);
        }
        c->active_slot = -1;
    }

    void sync_locked(Canvas* c, bool active) {
        if (!c) return;
        if (active) {
            if (c->active_slot < 0) {
                c->active_slot = int32_t(entries.size());
                entries.push_back(c);
                version.fetch_add(1, std::memory_order_release);
                count.store(entries.size(), std::memory_order_release);
            }
        } else {
            remove_locked(c);
        }
    }

    void sync(Canvas* c, bool active) {
        std::lock_guard<platform::Mutex> lock(mutex);
        sync_locked(c, active);
    }

    void remove(Canvas* c) {
        std::lock_guard<platform::Mutex> lock(mutex);
        remove_locked(c);
    }

    std::atomic<uint64_t> mask_ver{0};
    std::atomic<uint64_t> mask_layer_gen{~uint64_t(0)};
    std::atomic<uint32_t> mask_layers{0};

    uint64_t current_version() const { return version.load(std::memory_order_acquire); }

    bool empty_in_mask(uint32_t culling_mask) const {
        if (count.load(std::memory_order_acquire) == 0) return true;
        const uint64_t v = version.load(std::memory_order_acquire);
        const uint64_t lg = layer_generation();
        if (mask_ver.load(std::memory_order_acquire) == v && mask_layer_gen.load(std::memory_order_acquire) == lg) {
            return (mask_layers.load(std::memory_order_relaxed) & culling_mask) == 0;
        }
        return false;
    }

    std::shared_ptr<const std::vector<Canvas*>> snapshot() {
        std::lock_guard<platform::Mutex> lock(mutex);
        const uint64_t v = version.load(std::memory_order_relaxed);
        const uint64_t lg = layer_generation();
        const bool need_sort = (sorted_version != v);
        if (need_sort) {
            auto next = std::make_shared<std::vector<Canvas*>>(entries);
            std::sort(next->begin(), next->end(),
                      [](const Canvas* a, const Canvas* b) { return a->creation < b->creation; });
            sorted_cache = std::move(next);
            sorted_version = v;
        }
        if (need_sort || mask_ver.load(std::memory_order_relaxed) != v ||
            mask_layer_gen.load(std::memory_order_relaxed) != lg) {
            uint32_t lm = 0;
            if (sorted_cache) {
                for (Canvas* c : *sorted_cache) {
                    if (c && !c->is_destroyed() && c->game_object) lm |= (1u << (c->game_object->layer & 31));
                }
            }
            mask_layers.store(lm, std::memory_order_relaxed);
            mask_layer_gen.store(lg, std::memory_order_relaxed);
            mask_ver.store(v, std::memory_order_release);
        }
        return sorted_cache;
    }
};

ActiveCanvasTable g_active_canvases;

// Canvases currently holding a CanvasDrawCache (for targeted forget_*_in_ui invalidation).
std::vector<Canvas*> g_cached_canvases;

void register_cached_canvas(Canvas* c) {
    if (!c || c->cached_list_slot >= 0) return;
    c->cached_list_slot = int32_t(g_cached_canvases.size());
    g_cached_canvases.push_back(c);
}

void unregister_cached_canvas(Canvas* c) {
    if (!c || c->cached_list_slot < 0) return;
    const size_t idx = size_t(c->cached_list_slot);
    if (idx < g_cached_canvases.size() && g_cached_canvases[idx] == c) {
        Canvas* last = g_cached_canvases.back();
        g_cached_canvases[idx] = last;
        last->cached_list_slot = int32_t(idx);
        g_cached_canvases.pop_back();
    }
    c->cached_list_slot = -1;
}

template <typename F>
bool visit_enclosing_canvases(const GameObject* go, F visit) {
    if (!go || go->is_destroyed()) return false;
    bool found = false;
    auto visit_go = [&](const GameObject* g) {
        if (!g->has_activity_observer(GameObject::kObserverCanvas)) return;
        for (Component* c : g->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas) {
                visit(static_cast<Canvas*>(c));
                found = true;
            }
        }
    };
    visit_go(go);
    Transform* t = go->transform();
    if (t && t->is_destroyed()) return false;
    if (!t) return found;
    int depth = 0;
    for (Transform* cur = t->parent; cur; cur = cur->parent) {
        if (cur->is_destroyed() || ++depth > 256) return false;
        const GameObject* pgo = cur->game_object;
        if (!pgo) continue;
        if (pgo->is_destroyed()) return false;
        visit_go(pgo);
    }
    return found;
}

bool on_ui_structure_changed_for_go(const GameObject* go) {
    return visit_enclosing_canvases(go, [](Canvas* c) { ++c->structure_gen; });
}

// Defined after CanvasDrawCache: O(1) owner-local pointer-identity check whether `cv->draw_cache`
// is currently building or valid and watching `t` (never dereferences cached Transform* pointers).
bool canvas_cache_watches_transform(const Canvas* cv, const Transform* t) noexcept;

bool on_ui_transform_changed(Transform* t) {
    if (!t || t->is_destroyed()) return false;
    if (t->game_object && !t->game_object->is_destroyed() && !t->game_object->active_in_hierarchy()) {
        // Any active->inactive transition on an observed UI node already bumped structure_gen on all
        // enclosing canvases, so no valid CanvasDrawCache can rely on `t` until reactivated and rebuilt.
        t->ui_transform_watched = false;
        return true;
    }
    bool any_watching = false;
    int depth = 0;
    // Check every live Canvas ancestor via its owner-local watched-transform lookup (pointer identity
    // only). This preserves same-frame multi-cache watches and ignores pruned, disabled-nested-Canvas,
    // or overrideSorting subtrees that an ancestor cache no longer references, without cross-cache scans.
    for (Transform* cur = t->parent; cur; cur = cur->parent) {
        if (cur->is_destroyed() || ++depth > 256) return false;
        const GameObject* go = cur->game_object;
        if (!go) continue;
        if (go->is_destroyed()) return false;
        if (!go->has_activity_observer(GameObject::kObserverCanvas)) continue;
        for (Component* c : go->components) {
            if (!c || c->is_destroyed() || c->class_id != ClassID::Canvas) continue;
            auto* cv = static_cast<Canvas*>(c);
            if (cv->pp_watching) {
                cv->pp_transform_gen++;
                any_watching = true;
            }
            if (canvas_cache_watches_transform(cv, t)) {
                cv->transform_gen++;
                if (cv->dirty_transform_count <= Canvas::kMaxDirtyTransforms) {
                    bool found = false;
                    for (uint8_t i = 0; i < cv->dirty_transform_count; ++i) {
                        if (cv->dirty_transforms[i] == t) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        if (cv->dirty_transform_count < Canvas::kMaxDirtyTransforms) {
                            cv->dirty_transforms[cv->dirty_transform_count++] = t;
                        } else {
                            cv->dirty_transform_count = Canvas::kMaxDirtyTransforms + 1;
                        }
                    }
                }
                any_watching = true;
            }
        }
    }
    if (!any_watching) {
        // No live ancestor CanvasDrawCache currently references `t` (detached to world space,
        // pruned on cull/alpha-0, hidden under a disabled or overrideSorting nested Canvas, or
        // owning cache cleared/in cooldown). Clear the watch bit so subsequent moves bypass this
        // hook until a future cache build includes `t` again.
        t->ui_transform_watched = false;
    }
    return true;
}

uint64_t chain_max_transform_version(const Transform* t) {
    uint64_t v = 0;
    int depth = 0;
    for (const Transform* cur = t; cur && !cur->is_destroyed() && ++depth <= 256; cur = cur->parent) {
        if (cur->transform_version > v) v = cur->transform_version;
    }
    return v;
}

void clear_pp_subtree_baselines(GameObject* go, bool is_entry) {
    if (!go || go->is_destroyed()) return;
    // Descendants that already carry kObserverUi and are still active_in_hierarchy will receive their own
    // on_canvas_activity_changed callback from propagate_active_to_children immediately after this call.
    if (!is_entry && go->active_in_hierarchy() && go->has_activity_observer(GameObject::kObserverUi)) return;
    for (Component* c : go->components) {
        if (c && !c->is_destroyed() && c->class_id == ClassID::CanvasRenderer) {
            static_cast<CanvasRenderer*>(c)->pp_transform_ver = 0;
        }
    }
    Transform* t = go->transform();
    if (!t || t->is_destroyed()) return;
    for (Transform* ch : t->children) {
        if (ch && !ch->is_destroyed() && ch->game_object) clear_pp_subtree_baselines(ch->game_object, false);
    }
}

void baseline_pp_subtree(GameObject* go, bool is_entry, uint64_t parent_max_tver) {
    if (!go || go->is_destroyed()) return;
    // Descendants that already carry kObserverUi and haven't flipped active yet will receive their own
    // on_canvas_activity_changed callback from propagate_active_to_children immediately after this call.
    if (!is_entry && go->active_self() && !go->active_in_hierarchy() &&
        go->has_activity_observer(GameObject::kObserverUi)) {
        return;
    }
    go->mark_ui_observed();
    if (!go->active_self()) return;
    CanvasRenderer* cr = nullptr;
    for (Component* c : go->components) {
        if (!c || c->is_destroyed()) continue;
        if (c->class_id == ClassID::Canvas) return;
        if (c->class_id == ClassID::CanvasRenderer) cr = static_cast<CanvasRenderer*>(c);
    }
    Transform* t = go->transform();
    if (!t || t->is_destroyed()) return;
    const uint64_t cur_max_tver = std::max(parent_max_tver, t->transform_version);
    t->ui_transform_watched = true;
    if (cr) cr->pp_transform_ver = cur_max_tver;
    for (Transform* ch : t->children) {
        if (ch && !ch->is_destroyed() && ch->game_object) {
            baseline_pp_subtree(ch->game_object, false, cur_max_tver);
        }
    }
}

void on_canvas_activity_changed(GameObject* go) {
    if (!go || go->is_destroyed()) return;
    if (go->has_activity_observer(GameObject::kObserverCanvas)) {
        for (Component* c : go->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas)
                sync_canvas_enable_order(static_cast<Canvas*>(c));
        }
    }
    if (!go->has_activity_observer(GameObject::kObserverUi)) return;
    if (!go->active_in_hierarchy()) {
        clear_pp_subtree_baselines(go, true);
        return;
    }
    // Activated under an already-watched pixel-perfect Canvas: establish the baseline immediately so a move
    // later in the same frame triggers OnRectTransformDimensionsChange (matching Unity), while a move before
    // activation does not.
    Transform* t = go->transform();
    if (!t || t->is_destroyed()) return;
    Canvas* owner = nullptr;
    int depth = 0;
    for (Transform* cur = t; cur && !cur->is_destroyed() && ++depth <= 256; cur = cur->parent) {
        GameObject* g = cur->game_object;
        if (!g || g->is_destroyed()) break;
        if (g->has_activity_observer(GameObject::kObserverCanvas)) {
            for (Component* c : g->components) {
                if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas) {
                    owner = static_cast<Canvas*>(c);
                    break;
                }
            }
            if (owner) break;
        }
    }
    if (!owner || !owner->pp_watching || owner->game_object == go) return;
    const uint64_t parent_max = t->parent ? chain_max_transform_version(t->parent) : 0;
    baseline_pp_subtree(go, true, parent_max);
}

void on_canvas_attached_or_unlinked(Component* c) {
    if (!c || c->class_id != ClassID::Canvas) return;
    sync_canvas_enable_order(static_cast<Canvas*>(c));
}

void ensure_canvas_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_canvas_activity_changed);
        add_component_attach_hook(on_canvas_attached_or_unlinked);
        set_ui_structure_hook(on_ui_structure_changed_for_go);
        set_ui_transform_hook(on_ui_transform_changed);
        for (Object* o : objects_of_class_raw(ClassID::Canvas)) {
            if (o) sync_canvas_enable_order(static_cast<Canvas*>(o));
        }
        return true;
    }();
    (void)installed;
}

// True when a root Canvas acts as an Overlay canvas (renderMode == Overlay, or Camera mode with null camera).
bool root_canvas_is_overlay(const Canvas* root) {
    if (!root) return false;
    if (root->render_mode == 0) return true;
    if (root->render_mode == 1 && !root->live_world_camera()) return true;
    return false;
}

Material* make_builtin_material(const char* shader_name, const char* fallback_shader, const char* mat_name) {
    Shader* s = find_shader(shader_name);
    if (!s && fallback_shader) s = find_shader(fallback_shader);
    if (!s) {
        RWARN("ui", "default UI shader '%s' not found", shader_name);
        return nullptr;
    }
    auto* m = new Material();
    m->name = mat_name;
    m->shader = s;
    m->hide_flags = 61;  // HideAndDontSave
    m->managed_class = render_classes().material;
    m->apply_shader_defaults();
    return m;
}

// True when the mesh carries a 4-component vertex COLOR channel whose alpha is 0 on every vertex.
// Matches Unity's CanvasRenderer.cullTransparentMesh behavior (which skips drawing meshes whose
// vertex colors are all transparent even when CanvasRenderer.color.a == 1).
bool canvas_mesh_all_alpha_zero(const CanvasMesh& mesh) {
    if (mesh.vertex_count <= 0) return false;
    const CanvasMesh::Channel* col = mesh.find_channel(3);
    if (!col || col->dim < 4 || col->data.empty()) return false;
    const int32_t vc = mesh.vertex_count;
    const size_t dim = col->dim;
    if (col->format == gfx::AttribFormat::UNorm8) {
        if (col->data.size() < size_t(vc) * dim) return false;
        const uint8_t* p = col->data.data();
        for (int32_t i = 0; i < vc; i++)
            if (p[size_t(i) * dim + 3u] != 0) return false;
        return true;
    }
    if (col->format == gfx::AttribFormat::Float32) {
        const size_t elem = dim * 4u;
        if (col->data.size() < size_t(vc) * elem) return false;
        const uint8_t* p = col->data.data();
        for (int32_t i = 0; i < vc; i++) {
            float a = 0.0f;
            std::memcpy(&a, p + size_t(i) * elem + 12u, 4u);
            if (!(a <= 0.0f)) return false;
        }
        return true;
    }
    return false;
}

// Read float4 vertex color from a CanvasMesh color channel (UNorm8 or Float32).
void read_color(const CanvasMesh::Channel* ch, int32_t i, float out[4]) {
    if (!ch || ch->dim < 3 || ch->data.empty()) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    size_t elem = gfx::attrib_format_bytes(ch->format) * size_t(ch->dim);
    if (size_t(i + 1) * elem > ch->data.size()) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        return;
    }
    const uint8_t* p = ch->data.data() + size_t(i) * elem;
    if (ch->format == gfx::AttribFormat::UNorm8) {
        out[0] = float(p[0]) / 255.0f;
        out[1] = float(p[1]) / 255.0f;
        out[2] = float(p[2]) / 255.0f;
        out[3] = ch->dim >= 4 ? float(p[3]) / 255.0f : 1.0f;
    } else if (ch->format == gfx::AttribFormat::Float32) {
        std::memcpy(out, p, size_t(std::min<uint8_t>(ch->dim, 4)) * 4);
        if (ch->dim < 4) out[3] = 1.0f;
    } else {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
    }
}

struct UIPropIds {
    int32_t main_tex, alpha_tex, tex_sample_add, clip_rect, ui_soft_x, ui_soft_y, gui_ztest, stencil_op;
    UIPropIds() {
        main_tex = property_id("_MainTex");
        alpha_tex = property_id("_AlphaTex");
        tex_sample_add = property_id("_TextureSampleAdd");
        clip_rect = property_id("_ClipRect");
        ui_soft_x = property_id("_UIMaskSoftnessX");
        ui_soft_y = property_id("_UIMaskSoftnessY");
        gui_ztest = property_id("unity_GUIZTestMode");
        stencil_op = property_id("_StencilOp");
    }
};

const UIPropIds& ui_props() {
    static UIPropIds p;
    return p;
}

// Vertex-alpha-zero culling is strictly equivalent to drawing only when every submesh material uses
// Unity's standard UI/Default (or UI/DefaultETC1) alpha-blended shader with no stencil write
// (_StencilOp == 0). Custom UI shaders (e.g. particle/multiply/overlay shaders) may ignore vertex
// alpha or use non-zero destination blends and must not be skipped on vertex alpha alone.
bool can_cull_zero_vertex_alpha(const std::vector<Material*>& mats) {
    if (mats.empty()) return false;
    const int32_t st_op = ui_props().stencil_op;
    for (Material* m : mats) {
        if (!m || m->is_destroyed()) return false;
        Shader* s = m->shader;
        if (!s || s->is_destroyed()) return false;
        if (s->name != "UI/Default" && s->name != "UI/DefaultETC1") return false;
        if (const PropValue* pv = m->props.find(st_op); pv && pv->as_float() != 0.0f) return false;
    }
    return true;
}

inline Matrix4 mul_affine_ui(const Matrix4& a, const Matrix4& b) {
    Matrix4 o;
    const float* am = a.m;
    const float* bm = b.m;
    for (int col = 0; col < 3; col++) {
        const float b0 = bm[col * 4 + 0], b1 = bm[col * 4 + 1], b2 = bm[col * 4 + 2];
        o.m[col * 4 + 0] = am[0] * b0 + am[4] * b1 + am[8] * b2;
        o.m[col * 4 + 1] = am[1] * b0 + am[5] * b1 + am[9] * b2;
        o.m[col * 4 + 2] = am[2] * b0 + am[6] * b1 + am[10] * b2;
        o.m[col * 4 + 3] = 0.0f;
    }
    const float t0 = bm[12], t1 = bm[13], t2 = bm[14];
    o.m[12] = am[0] * t0 + am[4] * t1 + am[8] * t2 + am[12];
    o.m[13] = am[1] * t0 + am[5] * t1 + am[9] * t2 + am[13];
    o.m[14] = am[2] * t0 + am[6] * t1 + am[10] * t2 + am[14];
    o.m[15] = 1.0f;
    return o;
}

inline Matrix4 compose_local_affine_with_pos(const Matrix4& m, const Vector3& p, const Quaternion& q, const Vector3& s) {
    if (q.x == 0.0f && q.y == 0.0f && q.z == 0.0f && s.x == 1.0f && s.y == 1.0f && s.z == 1.0f) {
        if (p.x == 0.0f && p.y == 0.0f && p.z == 0.0f) return m;
        Matrix4 o = m;
        o.m[12] += m.m[0] * p.x + m.m[4] * p.y + m.m[8] * p.z;
        o.m[13] += m.m[1] * p.x + m.m[5] * p.y + m.m[9] * p.z;
        o.m[14] += m.m[2] * p.x + m.m[6] * p.y + m.m[10] * p.z;
        return o;
    }
    return mul_affine_ui(m, Matrix4::trs(p, q, s));
}

inline Vector3 child_local_pos_and_rect(const Transform* c, bool parent_is_rt, const Rect& parent_rect,
                                        bool& out_is_rt, Rect& out_rect) {
    if (c->class_id == ClassID::RectTransform) {
        const auto* rt = static_cast<const RectTransform*>(c);
        out_is_rt = true;
        if (parent_is_rt) {
            const float apx = parent_rect.x +
                              (rt->anchor_min.x * (1.0f - rt->pivot.x) + rt->anchor_max.x * rt->pivot.x) * parent_rect.width;
            const float apy = parent_rect.y +
                              (rt->anchor_min.y * (1.0f - rt->pivot.y) + rt->anchor_max.y * rt->pivot.y) * parent_rect.height;
            const float w = rt->size_delta.x + (rt->anchor_max.x - rt->anchor_min.x) * parent_rect.width;
            const float h = rt->size_delta.y + (rt->anchor_max.y - rt->anchor_min.y) * parent_rect.height;
            out_rect = {-rt->pivot.x * w, -rt->pivot.y * h, w, h};
            return {apx + rt->anchored_position.x, apy + rt->anchored_position.y, rt->local_position.z};
        }
        const float w = rt->size_delta.x;
        const float h = rt->size_delta.y;
        out_rect = {-rt->pivot.x * w, -rt->pivot.y * h, w, h};
        return {rt->anchored_position.x, rt->anchored_position.y, rt->local_position.z};
    }
    out_is_rt = false;
    out_rect = {0.0f, 0.0f, 0.0f, 0.0f};
    return c->local_position;
}

std::atomic<uint64_t> g_canvas_mesh_version{1};
inline uint64_t next_canvas_mesh_version() {
    return g_canvas_mesh_version.fetch_add(1, std::memory_order_relaxed) + 1;
}

int g_canvas_cache_override = -1;
CanvasCacheStats g_canvas_cache_stats{};
PrepareCanvasCallbackForTest g_prepare_canvas_cb_for_test = nullptr;

bool canvas_cache_enabled() {
    if (g_canvas_cache_override >= 0) return g_canvas_cache_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_CANVAS_CACHE", true);
        if (!on) RLOG("render", "canvas batch cache off (RADICAL_CANVAS_CACHE=0)");
    }
    return on != 0;
}

inline int32_t texture_format_key(const Texture* t) {
    return (t && !t->is_destroyed() && t->class_id == ClassID::Texture2D)
               ? static_cast<const Texture2D*>(t)->texture_format
               : -1;
}

inline void pack_trs_bits(const Transform* t, uint32_t out[10]) {
    std::memcpy(out + 0, &t->local_position, 12);
    std::memcpy(out + 3, &t->local_rotation, 16);
    std::memcpy(out + 7, &t->local_scale, 12);
}

inline bool trs_bits_equal(const Transform* t, const uint32_t cached[10]) {
    uint32_t cur[10];
    pack_trs_bits(t, cur);
    uint32_t diff = 0;
    for (int i = 0; i < 10; ++i) diff |= (cur[i] ^ cached[i]);
    return diff == 0;
}

inline void pack_rt_bits(const RectTransform* rt, uint32_t out[10]) {
    std::memcpy(out + 0, &rt->anchor_min, 8);
    std::memcpy(out + 2, &rt->anchor_max, 8);
    std::memcpy(out + 4, &rt->anchored_position, 8);
    std::memcpy(out + 6, &rt->size_delta, 8);
    std::memcpy(out + 8, &rt->pivot, 8);
}

inline bool rt_bits_equal(const RectTransform* rt, const uint32_t cached[10]) {
    uint32_t cur[10];
    pack_rt_bits(rt, cur);
    uint32_t diff = 0;
    for (int i = 0; i < 10; ++i) diff |= (cur[i] ^ cached[i]);
    return diff == 0;
}

inline void pack_color_bits(const Color& c, uint32_t out[4]) { std::memcpy(out, &c, 16); }

inline bool rect_bits_equal(const Rect& a, const Rect& b) {
    uint32_t ua[4], ub[4];
    std::memcpy(ua, &a, 16);
    std::memcpy(ub, &b, 16);
    return ((ua[0] ^ ub[0]) | (ua[1] ^ ub[1]) | (ua[2] ^ ub[2]) | (ua[3] ^ ub[3])) == 0;
}

inline bool vec2_bits_equal(const Vector2& a, const Vector2& b) {
    uint32_t ua[2], ub[2];
    std::memcpy(ua, &a, 8);
    std::memcpy(ub, &b, 8);
    return ((ua[0] ^ ub[0]) | (ua[1] ^ ub[1])) == 0;
}

}  // namespace

struct CanvasExtraLayout {
    uint8_t ch = 0;
    gfx::AttribFormat format = gfx::AttribFormat::Float32;
    uint8_t dim = 0;
    uint32_t raw_stride = 0;
    uint32_t gpu_stride = 0;
    uint32_t offset = 0;
};

struct CanvasInterleavedLayout {
    uint32_t vertex_stride = 28;  // pos (12) + color (4 UNorm8 or 16 Float32) + extras (each 4-byte aligned)
    int attrib_count = 2;
    gfx::VertexAttrib attribs[Mesh::kChannels]{};
    int extra_count = 0;
    uint16_t vs_channel_mask = 0xffffu;
    bool color_unorm8 = false;
    CanvasExtraLayout extras[Mesh::kChannels]{};
};

struct CanvasDrawCache {
    struct WatchedSubCanvas {
        Canvas* canvas = nullptr;
        bool enabled = false;
        bool override_sorting = false;
    };
    struct WatchedGroup {
        CanvasGroup* cg = nullptr;
        float alpha = 1.0f;
        bool enabled = true;
        bool ignore_parent_groups = false;
    };
    // Compact 16-byte hot validation entry for each active transform in pre-order DFS.
    // Unchanged transforms hit a single transform_version compare without touching cold TRS/Rect bits.
    struct WatchedTransformHot {
        Transform* t = nullptr;
        uint64_t transform_version = 0;
    };
    // Parallel cold payload (indexed identically to transforms), touched only on build or when dirty.
    struct TransformNodeData {
        uint32_t child_count = 0;
        uint32_t subtree_end = 0;
        int32_t parent_idx = -1;
        uint8_t is_rect = 0;
        uint8_t has_unlinked_cr = 0;
        uint32_t trs_bits[10]{};
        uint32_t rt_bits[10]{};
        Matrix4 node_to_canvas = Matrix4::identity();
        Rect node_rect{0, 0, 0, 0};
        int32_t single_draw_idx = -1;
        int32_t pop_draw_idx = -1;
        int32_t merged_draw_idx = -1;
        int32_t merged_item_idx = -1;
    };
    // Compact validation entry for CanvasRenderers that emitted no draw during build because they were
    // empty, culled, or transparent-culled. Avoids watching their Transform subtrees and avoids chasing
    // Texture/Material/Mesh state unless their skip condition stops holding.
    struct SkippedRenderer {
        enum class Reason : uint8_t {
            Culled,           // cr->cull() == true
            NoData,           // cr->data() == nullptr
            EmptyMeshOrMat,   // d != nullptr && (mesh_data.empty() || materials.empty())
            ParentAlphaZero,  // cr->cull_transparent_mesh() && parent_alpha <= 0
            SelfAlphaZero,    // cr->cull_transparent_mesh() && cr->color().a <= 0
        };
        CanvasRenderer* cr = nullptr;
        const CanvasRenderer::Data* data_ptr = nullptr;
        uint64_t mesh_version = 0;
        uint32_t mat_count = 0;
        int32_t depth = 0;
        Reason reason = Reason::NoData;
    };
    // Cold per-renderer data allocated only for renderers with clipping, multiple materials, pop mats, or secondary textures.
    struct ColdRendererData {
        Rect clip_rect{0, 0, 0, 0};
        Vector2 clip_softness{0, 0};
        std::vector<Material*> extra_mats;
        std::vector<Material*> pop_mats;
        std::vector<CanvasRenderer::SecondaryTexture> sec_textures;
    };
    struct WatchedRenderer {
        static constexpr uint8_t kCull = 1u << 0;
        static constexpr uint8_t kCullTransparent = 1u << 1;
        static constexpr uint8_t kHasPop = 1u << 2;
        static constexpr uint8_t kHasClip = 1u << 3;
        static constexpr uint8_t kSingleVcLe65535 = 1u << 4;
        static constexpr uint8_t kEmittedDraw = 1u << 5;
        static constexpr uint8_t kTexIs2D = 1u << 6;

        CanvasRenderer* cr = nullptr;
        const CanvasRenderer::Data* data_ptr = nullptr;
        uint64_t mesh_version = 0;
        Texture* texture = nullptr;
        Texture* alpha_texture = nullptr;
        Material* mat0 = nullptr;
        uint32_t color_bits[4]{};
        float parent_alpha = 1.0f;
        int32_t depth = 0;
        int32_t tex_format = -1;
        int32_t single_draw_idx = -1;
        int32_t pop_draw_idx = -1;
        int32_t merged_draw_idx = -1;
        int32_t merged_item_idx = -1;
        int32_t cold_idx = -1;
        uint16_t mat_count = 0;
        uint8_t flags = 0;
    };
    struct WatchedMaterial {
        Material* mat = nullptr;
        Shader* shader = nullptr;
        const ShaderData* shader_data = nullptr;
        uint64_t keywords_version = 0;
        size_t keywords_count = 0;
        bool check_main_tex = false;
        bool check_stencil_op = false;
        bool check_depth_stencil_write = false;
        bool writes_depth_or_stencil = false;
        bool check_vertex_offset = false;
        uint64_t mat_props_ver = 0;
        Texture* main_tex = nullptr;
        int32_t main_tex_format = -1;
        float stencil_op = 0.0f;
        float vertex_offset_x = 0.0f;
        float vertex_offset_y = 0.0f;
    };
    struct MergedItem {
        const CanvasRenderer* cr = nullptr;
        Matrix4 to_canvas = Matrix4::identity();
        float eff_a = 1.0f;
    };
    struct CachedDraw {
        enum class Kind : uint8_t { SingleSubmesh, MergedBatch, RawTransient };
        Kind kind = Kind::MergedBatch;
        Material* mat = nullptr;
        Texture* main_tex = nullptr;
        Texture* alpha_tex = nullptr;
        std::vector<CanvasRenderer::SecondaryTexture> secondary_textures;
        bool has_rect_clipping = false;
        Rect clip_rect{0, 0, 0, 0};
        Vector2 clip_softness{0, 0};
        bool is_alpha8 = false;
        CanvasInterleavedLayout layout;
        gfx::Topology topology = gfx::Topology::Triangles;
        bool index32 = false;
        uint32_t index_count = 0;
        uint32_t item_count = 1;

        const CanvasRenderer* single_cr = nullptr;
        Matrix4 single_to_canvas = Matrix4::identity();
        float single_eff_a = 1.0f;
        bool single_gpu_synced = false;
        bool env_synced = false;
        std::vector<MergedItem> merged_items;
        bool merged_dirty = false;
        uint32_t merged_stable_frames = 0;
        int32_t raw_vb_id = -1;
        int32_t mask_id = -1;
        bool is_mask_pop = false;

        CachedDrawBinding binding;

        std::vector<uint8_t> cpu_indices;  // used only by RawTransient
        geometry::Span vb;
        geometry::Span ib;
        uint32_t vb_bytes = 0;
        uint32_t ib_bytes = 0;
        bool promote_tried = false;

        void release_vb_ib() {
            if (vb.valid()) {
                geometry::release(gfx::BufferKind::Vertex, vb, vb_bytes);
                vb = {};
            }
            if (ib.valid()) {
                geometry::release(gfx::BufferKind::Index, ib, ib_bytes);
                ib = {};
            }
            vb_bytes = 0;
            ib_bytes = 0;
            promote_tried = false;
        }

        void release_gpu() {
            release_vb_ib();
            binding.clear();
            single_gpu_synced = false;
            env_synced = false;
        }
    };

    struct ReorderGuard {
        const CanvasRenderer* cr = nullptr;
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        uint16_t span_id = 0;
        uint16_t orig_idx = 0;
        uint16_t emitted_idx = 0;
    };

    Canvas* owner = nullptr;
    const gfx::Device* dev = nullptr;
    uint64_t build_serial = 0;
    uint64_t structure_gen = 0;
    uint64_t root_structure_gen = 0;
    uint64_t owner_structure_gen = 0;
    uint64_t global_kw_gen = 0;
    uint64_t ui_transform_gen = 0;
    uint64_t canvas_transform_gen = 0;
    uint64_t renderer_gen = 0;
    uint64_t tex_state_gen = 0;
    const Transform* start_transform = nullptr;  // pointer identity only; never dereferenced
    uint32_t start_subtree_structure_version = 0;
    bool batching_on = true;
    bool is_overlay = false;
    bool valid = false;
    bool building = false;
    bool build_incomplete = false;
    bool has_reordered_draws = false;
    bool has_non_asset_tex = false;
    std::vector<uint8_t> mask_pushed;
    uint32_t stable_frames = 0;
    uint32_t miss_streak = 0;
    uint32_t cooldown = 0;
    Canvas* root_canvas = nullptr;
    Matrix4 start_to_canvas = Matrix4::identity();
    Rect start_rect{0, 0, 0, 0};
    bool start_is_rt = false;
    size_t start_child_count = 0;
    float parent_alpha = 1.0f;
    RenderEnvKey last_env_key;
    Matrix4 last_replay_c2w = Matrix4::identity();
    bool last_replay_c2w_valid = false;

    struct SharedRawVB {
        std::vector<uint8_t> verts;
        // Shared by the submeshes of one renderer, valid for the current replay only.
        gfx::Buffer* buf = nullptr;
        uint32_t off = 0;
        uint8_t state = 0;  // 0 pending, 1 uploaded, 2 failed
    };

    // Bounded owner-local pointer-identity set built from `transforms` when a cache becomes valid.
    // Small caches (<= 8 watched transforms) scan `transforms` inline with zero extra allocation;
    // larger caches use a flat power-of-2 open-addressed table (load <= 0.5) for O(1) lookup from
    // on_ui_transform_changed(). Never dereferences stored Transform* pointers.
    struct WatchedTransformSet {
        static constexpr size_t kInlineMax = 8;
        struct Slot {
            const Transform* ptr = nullptr;
            uint32_t idx = 0;
        };
        std::vector<Slot> slots;
        size_t mask = 0;

        static size_t hash_ptr(const Transform* p) noexcept {
            uintptr_t x = reinterpret_cast<uintptr_t>(p) >> 3;
            if constexpr (sizeof(uintptr_t) >= 8) {
                x ^= x >> 30;
                x *= UINT64_C(0xbf58476d1ce4e5b9);
                x ^= x >> 27;
                x *= UINT64_C(0x94d049bb133111eb);
                x ^= x >> 31;
            } else {
                x ^= x >> 16;
                x *= UINT32_C(0x7feb352d);
                x ^= x >> 15;
                x *= UINT32_C(0x846ca68b);
                x ^= x >> 16;
            }
            return size_t(x);
        }

        void clear() noexcept {
            if (slots.capacity() > 1024) {
                std::vector<Slot>().swap(slots);
            } else {
                slots.clear();
            }
            mask = 0;
        }

        void build(const std::vector<WatchedTransformHot>& watched) {
            const size_t n = watched.size();
            if (n <= kInlineMax) {
                clear();
                return;
            }
            size_t cap = 16;
            while (cap < n * 2 && cap <= (SIZE_MAX >> 1)) cap <<= 1;
            if (cap <= n) {
                clear();
                return;
            }
            if (slots.capacity() > cap * 4 && slots.capacity() > 256) {
                std::vector<Slot>(cap).swap(slots);
            } else {
                slots.assign(cap, Slot{});
            }
            mask = cap - 1;
            for (size_t i = 0; i < n; ++i) {
                const Transform* p = watched[i].t;
                if (!p) continue;
                size_t idx = hash_ptr(p) & mask;
                while (slots[idx].ptr != nullptr && slots[idx].ptr != p) {
                    idx = (idx + 1) & mask;
                }
                slots[idx] = {p, uint32_t(i)};
            }
        }

        uint32_t find_index(const Transform* p, const std::vector<WatchedTransformHot>& watched) const noexcept {
            if (!p) return UINT32_MAX;
            if (slots.empty()) {
                for (size_t i = 0; i < watched.size(); ++i) {
                    if (watched[i].t == p) return uint32_t(i);
                }
                return UINT32_MAX;
            }
            size_t idx = hash_ptr(p) & mask;
            for (;;) {
                const Slot& cur = slots[idx];
                if (cur.ptr == p) return cur.idx;
                if (cur.ptr == nullptr) return UINT32_MAX;
                idx = (idx + 1) & mask;
            }
        }

        bool contains(const Transform* p, const std::vector<WatchedTransformHot>& watched) const noexcept {
            return find_index(p, watched) != UINT32_MAX;
        }
    };

    std::vector<WatchedSubCanvas> sub_canvases;
    std::vector<WatchedGroup> groups;
    std::vector<WatchedTransformHot> transforms;
    WatchedTransformSet watched_set;
    std::vector<TransformNodeData> xform_nodes;

    bool watches_transform(const Transform* t) const noexcept {
        if (!valid || transforms.empty()) return false;
        return watched_set.contains(t, transforms);
    }
    std::vector<SkippedRenderer> skipped_renderers;
    std::vector<WatchedRenderer> renderers;
    std::vector<ColdRendererData> cold_renderers;
    std::vector<WatchedMaterial> materials;
    std::vector<SharedRawVB> shared_raw_vbs;
    std::vector<CachedDraw> draws;
    std::vector<ReorderGuard> reorder_guards;

    explicit CanvasDrawCache(Canvas* owner_canvas = nullptr) : owner(owner_canvas) {
        if (owner) register_cached_canvas(owner);
    }
    ~CanvasDrawCache();

    void release_gpu() {
        for (CachedDraw& d : draws) d.release_gpu();
        last_env_key.valid = false;
        last_env_key.mvp_valid = false;
        last_replay_c2w_valid = false;
    }

    void clear();
};

namespace {

// Cross-canvas overlay composite cache: merges non-overlapping compatible draws across consecutive
// ScreenSpaceOverlay canvases sharing the exact same canvas_to_world matrix once all participating
// canvases are valid and unmutated. Immediately cleared on any canvas clear/retire or asset forget.
struct OverlayCompositeEntry {
    const gfx::Device* dev = nullptr;
    Matrix4 canvas_to_world = Matrix4::identity();
    std::vector<const Canvas*> canvases;
    std::vector<uint64_t> build_serials;
    std::vector<CanvasDrawCache::CachedDraw> draws;
    RenderEnvKey last_env_key;
    Matrix4 last_replay_c2w = Matrix4::identity();
    bool last_replay_c2w_valid = false;
    std::vector<uint8_t> mask_pushed;
    bool valid = false;
    bool no_gain = false;

    void clear() {
        for (auto& d : draws) d.release_gpu();
        draws.clear();
        canvases.clear();
        build_serials.clear();
        last_env_key.valid = false;
        last_env_key.mvp_valid = false;
        last_replay_c2w_valid = false;
        mask_pushed.clear();
        dev = nullptr;
        valid = false;
        no_gain = false;
    }
    OverlayCompositeEntry() = default;
    OverlayCompositeEntry(const OverlayCompositeEntry&) = delete;
    OverlayCompositeEntry& operator=(const OverlayCompositeEntry&) = delete;
    ~OverlayCompositeEntry() { clear(); }
};

std::vector<std::unique_ptr<OverlayCompositeEntry>> g_overlay_composites;
uint64_t g_canvas_build_serial = 1;

void clear_overlay_composite_caches() {
    g_overlay_composites.clear();
}

void clear_overlay_composite_caches_for_canvas(const Canvas* c) {
    if (!c || g_overlay_composites.empty()) return;
    g_overlay_composites.erase(
        std::remove_if(g_overlay_composites.begin(), g_overlay_composites.end(),
                       [c](const std::unique_ptr<OverlayCompositeEntry>& e) {
                           if (!e) return true;
                           for (const Canvas* ec : e->canvases)
                               if (ec == c) return true;
                           return false;
                       }),
        g_overlay_composites.end());
}

}  // namespace

CanvasDrawCache::~CanvasDrawCache() {
    if (is_overlay && valid) clear_overlay_composite_caches();
    release_gpu();
    if (owner) unregister_cached_canvas(owner);
}

void CanvasDrawCache::clear() {
    if (is_overlay && valid) clear_overlay_composite_caches();
    release_gpu();
    valid = false;
    build_incomplete = false;
    has_reordered_draws = false;
    has_non_asset_tex = false;
    mask_pushed.clear();
    stable_frames = 0;
    dev = nullptr;
    owner_structure_gen = 0;
    start_transform = nullptr;
    start_subtree_structure_version = 0;
    sub_canvases.clear();
    groups.clear();
    transforms.clear();
    watched_set.clear();
    xform_nodes.clear();
    skipped_renderers.clear();
    renderers.clear();
    cold_renderers.clear();
    materials.clear();
    shared_raw_vbs.clear();
    draws.clear();
    reorder_guards.clear();
}

namespace {

bool canvas_cache_watches_transform(const Canvas* cv, const Transform* t) noexcept {
    if (!cv || !cv->draw_cache) return false;
    const CanvasDrawCache& dc = *cv->draw_cache;
    if (dc.building) return true;
    return dc.watches_transform(t);
}

// True when the item's vertex color can be packed directly as 4-byte UNorm8x4 with visually
// identical native GPU UNorm8 unpacking (c / 255.0f): unit CanvasRenderer tint, unit inherited
// alpha, and either a UNorm8x4 color channel or no color channel (constant opaque white).
inline bool canvas_item_allows_unorm8_color(const CanvasMesh& mesh, const Color& tint, float eff_a) {
    if (tint.r != 1.0f || tint.g != 1.0f || tint.b != 1.0f || eff_a != 1.0f) return false;
    const CanvasMesh::Channel* col_ch = mesh.find_channel(3);
    if (!col_ch || col_ch->dim < 3 || col_ch->data.empty()) return true;
    const int32_t vc = mesh.vertex_count;
    return col_ch->format == gfx::AttribFormat::UNorm8 && col_ch->dim == 4 &&
           size_t(vc) * 4u <= col_ch->data.size();
}

CanvasInterleavedLayout build_canvas_layout(const CanvasMesh::Channel* const* ex_chs, const uint32_t* ex_strides,
                                            int ex_n, uint16_t vs_channel_mask = 0xffffu,
                                            bool color_unorm8 = false) {
    CanvasInterleavedLayout lay;
    lay.attribs[0] = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
    lay.attribs[1] = {gfx::Semantic::Color, 0,
                      color_unorm8 ? gfx::AttribFormat::UNorm8 : gfx::AttribFormat::Float32, 4, 0, 12};
    lay.attrib_count = 2;
    lay.extra_count = ex_n;
    lay.vs_channel_mask = vs_channel_mask;
    lay.color_unorm8 = color_unorm8;
    uint32_t off = color_unorm8 ? 16u : 28u;
    for (int i = 0; i < ex_n; ++i) {
        const CanvasMesh::Channel* c = ex_chs[i];
        uint8_t idx = 0;
        const gfx::Semantic sem = mesh_channel_semantic(c->ch, idx);
        const uint32_t gstride = (ex_strides[i] + 3u) & ~3u;
        lay.extras[i] = {uint8_t(c->ch), c->format, c->dim, ex_strides[i], gstride, off};
        lay.attribs[lay.attrib_count++] = {sem, idx, c->format, c->dim, 0, uint16_t(off)};
        off += gstride;
    }
    lay.vertex_stride = off;
    return lay;
}

void upgrade_canvas_layout_to_float32(CanvasInterleavedLayout& lay) {
    if (!lay.color_unorm8) return;
    lay.color_unorm8 = false;
    lay.attribs[1].format = gfx::AttribFormat::Float32;
    for (int i = 0; i < lay.extra_count; ++i) {
        lay.extras[i].offset += 12u;
        lay.attribs[2 + i].offset = uint16_t(lay.extras[i].offset);
    }
    lay.vertex_stride += 12u;
}

inline int gather_canvas_extra_channels(const CanvasMesh& mesh, uint16_t vs_channel_mask,
                                        const CanvasMesh::Channel** out_chs, uint32_t* out_strides, int max_n) {
    const int32_t vc = mesh.vertex_count;
    int n = 0;
    for (const CanvasMesh::Channel& c : mesh.channels) {
        if (c.ch == 0 || c.ch == 3 || c.data.empty() || n >= max_n) continue;
        if (c.ch >= 0 && c.ch < 16 && !(vs_channel_mask & uint16_t(1u << c.ch))) continue;
        const uint32_t stride = uint32_t(gfx::attrib_format_bytes(c.format) * size_t(c.dim));
        if (size_t(vc) * stride > c.data.size()) continue;
        out_chs[n] = &c;
        if (out_strides) out_strides[n] = stride;
        n++;
    }
    return n;
}

void pack_canvas_interleaved(const CanvasMesh& mesh, const CanvasMesh::Channel* pos_ch, int32_t vc,
                             const Matrix4& to_canvas, const Color& tint, float eff_a,
                             const CanvasInterleavedLayout& lay, const CanvasMesh::Channel* const* ex_chs,
                             uint8_t* dst_base) {
    const uint32_t vstride = lay.vertex_stride;
    const size_t pos_elem = size_t(pos_ch->dim) * 4;
    const bool has_z = pos_ch->dim >= 3;
    const CanvasMesh::Channel* col_ch = mesh.find_channel(3);
    const bool unorm8_col =
        col_ch && col_ch->format == gfx::AttribFormat::UNorm8 && col_ch->dim == 4 && size_t(vc) * 4 <= col_ch->data.size();
    const bool f32_col =
        col_ch && col_ch->format == gfx::AttribFormat::Float32 && col_ch->dim == 4 && size_t(vc) * 16 <= col_ch->data.size();
    const bool no_col = !col_ch || col_ch->dim < 3 || col_ch->data.empty();

    const uint8_t* psrc = pos_ch->data.data();
    const bool identity = to_canvas.is_identity();
    const float m0 = to_canvas.m[0], m1 = to_canvas.m[1], m2 = to_canvas.m[2];
    const float m4 = to_canvas.m[4], m5 = to_canvas.m[5], m6 = to_canvas.m[6];
    const float m8 = to_canvas.m[8], m9 = to_canvas.m[9], m10 = to_canvas.m[10];
    const float m12 = to_canvas.m[12], m13 = to_canvas.m[13], m14 = to_canvas.m[14];

    // Fast specialized 1-pass packer for compact 24-byte UNorm8x4 UI layout:
    // pos(f32x3) + color(UNorm8x4, bit-exact copy) + single 8-byte UV0.
    if (lay.color_unorm8) {
        if (unorm8_col && lay.extra_count == 1 && lay.extras[0].raw_stride == 8 && lay.extras[0].gpu_stride == 8 &&
            vstride == 24) {
            const uint8_t* csrc = col_ch->data.data();
            const uint8_t* usrc = ex_chs[0]->data.data();
            uint8_t* out = dst_base;
            for (int32_t i = 0; i < vc; ++i, psrc += pos_elem, csrc += 4, usrc += 8, out += 24) {
                const auto* fp = reinterpret_cast<const float*>(psrc);
                auto* fo = reinterpret_cast<float*>(out);
                const float px = fp[0], py = fp[1], pz = has_z ? fp[2] : 0.0f;
                if (identity) {
                    fo[0] = px;
                    fo[1] = py;
                    fo[2] = pz;
                } else {
                    fo[0] = m0 * px + m4 * py + m8 * pz + m12;
                    fo[1] = m1 * px + m5 * py + m9 * pz + m13;
                    fo[2] = m2 * px + m6 * py + m10 * pz + m14;
                }
                std::memcpy(out + 12, csrc, 4);
                std::memcpy(out + 16, usrc, 8);
            }
            return;
        }
        static constexpr uint8_t kWhiteU8[4] = {255u, 255u, 255u, 255u};
        const uint8_t* csrc_u8 = unorm8_col ? col_ch->data.data() : nullptr;
        uint8_t* out = dst_base;
        for (int32_t i = 0; i < vc; ++i, psrc += pos_elem, out += vstride) {
            const auto* fp = reinterpret_cast<const float*>(psrc);
            auto* fo = reinterpret_cast<float*>(out);
            const float px = fp[0], py = fp[1], pz = has_z ? fp[2] : 0.0f;
            if (identity) {
                fo[0] = px;
                fo[1] = py;
                fo[2] = pz;
            } else {
                fo[0] = m0 * px + m4 * py + m8 * pz + m12;
                fo[1] = m1 * px + m5 * py + m9 * pz + m13;
                fo[2] = m2 * px + m6 * py + m10 * pz + m14;
            }
            if (csrc_u8) {
                std::memcpy(out + 12, csrc_u8, 4);
                csrc_u8 += 4;
            } else {
                std::memcpy(out + 12, kWhiteU8, 4);
            }
        }
        for (int e = 0; e < lay.extra_count; ++e) {
            const CanvasExtraLayout& el = lay.extras[e];
            const uint8_t* src = ex_chs[e]->data.data();
            uint8_t* dst = dst_base + el.offset;
            const uint32_t raw = el.raw_stride;
            const uint32_t pad = el.gpu_stride - raw;
            if (pad == 0) {
                for (int32_t i = 0; i < vc; ++i, src += raw, dst += vstride) std::memcpy(dst, src, raw);
            } else {
                for (int32_t i = 0; i < vc; ++i, src += raw, dst += vstride) {
                    std::memcpy(dst, src, raw);
                    std::memset(dst + raw, 0, pad);
                }
            }
        }
        return;
    }

    // Fast specialized 1-pass packer for the dominant Float32-color UI layout: pos(f32x3) + color(UNorm8x4->f32x4) + UV0.
    if (unorm8_col && lay.extra_count == 1 && lay.extras[0].raw_stride == 8 && lay.extras[0].gpu_stride == 8 &&
        vstride == 36) {
        const float sr = tint.r * (1.0f / 255.0f);
        const float sg = tint.g * (1.0f / 255.0f);
        const float sb = tint.b * (1.0f / 255.0f);
        const float sa = eff_a * (1.0f / 255.0f);
        const uint8_t* csrc = col_ch->data.data();
        const uint8_t* usrc = ex_chs[0]->data.data();
        uint8_t* out = dst_base;
        for (int32_t i = 0; i < vc; ++i, psrc += pos_elem, csrc += 4, usrc += 8, out += 36) {
            const auto* fp = reinterpret_cast<const float*>(psrc);
            auto* fo = reinterpret_cast<float*>(out);
            const float px = fp[0], py = fp[1], pz = has_z ? fp[2] : 0.0f;
            if (identity) {
                fo[0] = px;
                fo[1] = py;
                fo[2] = pz;
            } else {
                fo[0] = m0 * px + m4 * py + m8 * pz + m12;
                fo[1] = m1 * px + m5 * py + m9 * pz + m13;
                fo[2] = m2 * px + m6 * py + m10 * pz + m14;
            }
            fo[3] = float(csrc[0]) * sr;
            fo[4] = float(csrc[1]) * sg;
            fo[5] = float(csrc[2]) * sb;
            fo[6] = float(csrc[3]) * sa;
            std::memcpy(out + 28, usrc, 8);
        }
        return;
    }

    // General interleaved packer for arbitrary channel combinations.
    const float sr = tint.r * (1.0f / 255.0f);
    const float sg = tint.g * (1.0f / 255.0f);
    const float sb = tint.b * (1.0f / 255.0f);
    const float sa = eff_a * (1.0f / 255.0f);
    const uint8_t* csrc_u8 = unorm8_col ? col_ch->data.data() : nullptr;
    const float* csrc_f32 = f32_col ? reinterpret_cast<const float*>(col_ch->data.data()) : nullptr;
    uint8_t* out = dst_base;
    for (int32_t i = 0; i < vc; ++i, psrc += pos_elem, out += vstride) {
        const auto* fp = reinterpret_cast<const float*>(psrc);
        auto* fo = reinterpret_cast<float*>(out);
        const float px = fp[0], py = fp[1], pz = has_z ? fp[2] : 0.0f;
        if (identity) {
            fo[0] = px;
            fo[1] = py;
            fo[2] = pz;
        } else {
            fo[0] = m0 * px + m4 * py + m8 * pz + m12;
            fo[1] = m1 * px + m5 * py + m9 * pz + m13;
            fo[2] = m2 * px + m6 * py + m10 * pz + m14;
        }
        if (unorm8_col) {
            fo[3] = float(csrc_u8[0]) * sr;
            fo[4] = float(csrc_u8[1]) * sg;
            fo[5] = float(csrc_u8[2]) * sb;
            fo[6] = float(csrc_u8[3]) * sa;
            csrc_u8 += 4;
        } else if (f32_col) {
            fo[3] = csrc_f32[0] * tint.r;
            fo[4] = csrc_f32[1] * tint.g;
            fo[5] = csrc_f32[2] * tint.b;
            fo[6] = csrc_f32[3] * eff_a;
            csrc_f32 += 4;
        } else if (no_col) {
            fo[3] = tint.r;
            fo[4] = tint.g;
            fo[5] = tint.b;
            fo[6] = eff_a;
        } else {
            float c[4];
            read_color(col_ch, i, c);
            fo[3] = c[0] * tint.r;
            fo[4] = c[1] * tint.g;
            fo[5] = c[2] * tint.b;
            fo[6] = c[3] * eff_a;
        }
    }
    for (int e = 0; e < lay.extra_count; ++e) {
        const CanvasExtraLayout& el = lay.extras[e];
        const uint8_t* src = ex_chs[e]->data.data();
        uint8_t* dst = dst_base + el.offset;
        const uint32_t raw = el.raw_stride;
        const uint32_t pad = el.gpu_stride - raw;
        if (pad == 0) {
            for (int32_t i = 0; i < vc; ++i, src += raw, dst += vstride) std::memcpy(dst, src, raw);
        } else {
            for (int32_t i = 0; i < vc; ++i, src += raw, dst += vstride) {
                std::memcpy(dst, src, raw);
                std::memset(dst + raw, 0, pad);
            }
        }
    }
}

// Pre-seeded PropertySheet helper for plain UI draws (no alpha texture, no secondary textures):
// avoids clearing and re-inserting 5-6 properties on every CanvasRenderer flush.
PropertySheet* prepare_ui_override_sheet(Texture* main_tex, Texture* alpha_tex,
                                         const std::vector<CanvasRenderer::SecondaryTexture>* secondary,
                                         bool has_clip, const Rect& clip_rect, const Vector2& clip_soft,
                                         bool is_alpha8, bool& used_main_tex_sheet) {
    const UIPropIds& up = ui_props();
    const bool has_alpha = alpha_tex && !alpha_tex->is_destroyed();
    const bool has_sec = secondary && !secondary->empty();
    const float huge[4] = {-32767.0f, -32767.0f, 32767.0f, 32767.0f};
    const float rect4[4] = {clip_rect.x, clip_rect.y, clip_rect.x + clip_rect.width, clip_rect.y + clip_rect.height};
    const float add[4] = {is_alpha8 ? 1.0f : 0.0f, is_alpha8 ? 1.0f : 0.0f, is_alpha8 ? 1.0f : 0.0f, 0.0f};

    if (!has_alpha && !has_sec) {
        if (main_tex && !main_tex->is_destroyed()) {
            static PropertySheet sheet_with_tex;
            static bool ready_with_tex = false;
            if (!ready_with_tex) {
                ready_with_tex = true;
                sheet_with_tex.set_texture(up.main_tex, nullptr);
                sheet_with_tex.set_vector(up.clip_rect, huge);
                sheet_with_tex.set_float(up.ui_soft_x, 0.0f);
                sheet_with_tex.set_float(up.ui_soft_y, 0.0f);
                sheet_with_tex.set_vector(up.tex_sample_add, add);
            }
            sheet_with_tex.set_texture(up.main_tex, main_tex);
            sheet_with_tex.set_vector(up.clip_rect, has_clip ? rect4 : huge);
            sheet_with_tex.set_float(up.ui_soft_x, has_clip ? clip_soft.x : 0.0f);
            sheet_with_tex.set_float(up.ui_soft_y, has_clip ? clip_soft.y : 0.0f);
            sheet_with_tex.set_vector(up.tex_sample_add, add);
            used_main_tex_sheet = true;
            return &sheet_with_tex;
        }
        static PropertySheet sheet_no_tex;
        static bool ready_no_tex = false;
        if (!ready_no_tex) {
            ready_no_tex = true;
            sheet_no_tex.set_vector(up.clip_rect, huge);
            sheet_no_tex.set_float(up.ui_soft_x, 0.0f);
            sheet_no_tex.set_float(up.ui_soft_y, 0.0f);
            sheet_no_tex.set_vector(up.tex_sample_add, add);
        }
        sheet_no_tex.set_vector(up.clip_rect, has_clip ? rect4 : huge);
        sheet_no_tex.set_float(up.ui_soft_x, has_clip ? clip_soft.x : 0.0f);
        sheet_no_tex.set_float(up.ui_soft_y, has_clip ? clip_soft.y : 0.0f);
        sheet_no_tex.set_vector(up.tex_sample_add, add);
        used_main_tex_sheet = false;
        return &sheet_no_tex;
    }

    static PropertySheet general;
    general.clear();
    if (main_tex && !main_tex->is_destroyed()) general.set_texture(up.main_tex, main_tex);
    if (has_alpha) general.set_texture(up.alpha_tex, alpha_tex);
    if (secondary) {
        for (const auto& st : *secondary)
            if (st.texture && !st.texture->is_destroyed()) general.set_texture(property_id(st.name), st.texture);
    }
    general.set_vector(up.clip_rect, has_clip ? rect4 : huge);
    general.set_float(up.ui_soft_x, has_clip ? clip_soft.x : 0.0f);
    general.set_float(up.ui_soft_y, has_clip ? clip_soft.y : 0.0f);
    general.set_vector(up.tex_sample_add, add);
    used_main_tex_sheet = false;
    return &general;
}

struct CanvasBatch {
    struct PendingSingle {
        CanvasRenderer* cr = nullptr;
        Matrix4 to_canvas = Matrix4::identity();
        float eff_a = 1.0f;
    };

    Material* mat = nullptr;
    Texture* main_tex = nullptr;
    Texture* alpha_tex = nullptr;
    bool has_rect_clipping = false;
    Rect clip_rect{};
    Vector2 clip_softness{};
    bool is_alpha8 = false;
    CanvasInterleavedLayout layout;
    PendingSingle pending;
    std::vector<CanvasDrawCache::MergedItem> items;
    std::vector<uint8_t> verts;
    std::vector<uint16_t> indices;
    uint32_t vertex_count = 0;
    uint32_t item_count = 0;

    void clear_data() {
        mat = nullptr;
        main_tex = nullptr;
        alpha_tex = nullptr;
        pending.cr = nullptr;
        items.clear();
        verts.clear();
        indices.clear();
        vertex_count = 0;
        item_count = 0;
    }
};

void append_cr_to_interleaved_buffers(const CanvasInterleavedLayout& layout, std::vector<uint8_t>& verts,
                                      std::vector<uint16_t>& indices, const CanvasRenderer* cr,
                                      const Matrix4& to_canvas, float eff_a, uint32_t base_v) {
    const CanvasRenderer::Data* d = cr->data();
    const CanvasMesh::Channel* pos_ch = d->mesh_data.find_channel(0);
    const int32_t vc = d->mesh_data.vertex_count;
    const CanvasMesh::Channel* ex_chs[Mesh::kChannels]{};
    gather_canvas_extra_channels(d->mesh_data, layout.vs_channel_mask, ex_chs, nullptr, layout.extra_count);
    const size_t voff = verts.size();
    verts.resize(voff + size_t(vc) * layout.vertex_stride);
    pack_canvas_interleaved(d->mesh_data, pos_ch, vc, to_canvas, cr->color(), eff_a, layout, ex_chs,
                            verts.data() + voff);

    const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
    const size_t idx_off = indices.size();
    const size_t ic = sm.index_count;
    indices.resize(idx_off + ic);
    const auto* isrc = reinterpret_cast<const uint16_t*>(sm.data.data());
    uint16_t* idst = indices.data() + idx_off;
    if (base_v == 0) {
        std::memcpy(idst, isrc, ic * 2);
    } else {
        const uint16_t bv = uint16_t(base_v);
        for (size_t i = 0; i < ic; i++) idst[i] = uint16_t(isrc[i] + bv);
    }
}

void upgrade_canvas_batch_to_float32_color(CanvasBatch& batch) {
    if (!batch.layout.color_unorm8) return;
    const uint32_t old_stride = batch.layout.vertex_stride;
    upgrade_canvas_layout_to_float32(batch.layout);
    const uint32_t new_stride = batch.layout.vertex_stride;
    if (batch.pending.cr != nullptr || batch.verts.empty() || batch.vertex_count == 0) return;
    const uint32_t n = batch.vertex_count;
    const uint32_t extra_bytes = old_stride - 16u;
    batch.verts.resize(size_t(n) * new_stride);
    // Widen backward in place so source and destination ranges never overwrite unread vertices.
    constexpr float kInv255 = 1.0f / 255.0f;
    for (uint32_t i = n; i-- > 0;) {
        const uint8_t* src = batch.verts.data() + size_t(i) * old_stride;
        uint8_t* dst = batch.verts.data() + size_t(i) * new_stride;
        uint8_t col_u8[4];
        std::memcpy(col_u8, src + 12, 4);
        if (extra_bytes > 0) std::memmove(dst + 28, src + 16, extra_bytes);
        if (dst != src) std::memmove(dst, src, 12);
        const float col_f[4] = {float(col_u8[0]) * kInv255, float(col_u8[1]) * kInv255, float(col_u8[2]) * kInv255,
                                float(col_u8[3]) * kInv255};
        std::memcpy(dst + 12, col_f, 16);
    }
}

void append_cr_to_interleaved_batch(CanvasBatch& batch, const CanvasRenderer* cr, const Matrix4& to_canvas,
                                    float eff_a, uint32_t base_v) {
    append_cr_to_interleaved_buffers(batch.layout, batch.verts, batch.indices, cr, to_canvas, eff_a, base_v);
}

inline uint16_t packed_layout_channel_mask(const CanvasInterleavedLayout& lay) {
    uint16_t mask = uint16_t((1u << 0) | (1u << 3));
    for (int i = 0; i < lay.extra_count; ++i) {
        if (lay.extras[i].ch < 16) mask |= uint16_t(1u << lay.extras[i].ch);
    }
    return mask;
}

bool draw_single_canvas_submesh_cached(const CanvasRenderer* cr, const CanvasRenderer::Data* d,
                                       const Matrix4& to_canvas, const Matrix4& canvas_to_world, float eff_a,
                                       Material* mat, const PropertySheet* overrides,
                                       const std::vector<std::string>* extra_kw, const CanvasInterleavedLayout& lay,
                                       const CanvasMesh::Channel* pos_ch, const CanvasMesh::Channel* const* ex_chs,
                                       CachedDrawBinding* binding = nullptr, bool* upload_failed = nullptr,
                                       bool binding_prevalidated = false, bool env_unchanged = false,
                                       bool allow_promote = true) {
    gfx::Device* dev = device();
    if (!dev) {
        if (upload_failed) *upload_failed = true;
        return false;
    }
    const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
    const int32_t vc = d->mesh_data.vertex_count;
    const uint16_t lay_ch_mask = packed_layout_channel_mask(lay);
    if (!d->gpu_cache) d->gpu_cache = std::make_unique<CanvasRenderer::Data::GpuCache>();
    CanvasRenderer::Data::GpuCache& gc = *d->gpu_cache;
    if (gc.dev != dev) gc.release_all();
    gc.dev = dev;

    const bool same_state = gc.has_state && gc.mesh_version == d->mesh_version &&
                            gc.vb_vertex_count == uint32_t(vc) && gc.vb_stride == lay.vertex_stride &&
                            gc.vb_channel_mask == lay_ch_mask &&
                            std::memcmp(gc.to_canvas.m, to_canvas.m, sizeof(to_canvas.m)) == 0 &&
                            std::memcmp(&gc.color, &cr->color(), sizeof(Color)) == 0 &&
                            std::memcmp(&gc.eff_a, &eff_a, sizeof(float)) == 0;

    gfx::Buffer* ib_buf = nullptr;
    uint32_t ib_off = 0;
    gfx::Buffer* vb_buf = nullptr;
    uint32_t vb_off = 0;

    // 1. Fast path: both VB and IB are already promoted for this exact state and packed layout.
    if (same_state && gc.vb.valid() && gc.ib.valid()) {
        vb_buf = geometry::buffer(gfx::BufferKind::Vertex, gc.vb.page);
        vb_off = gc.vb.offset;
        ib_buf = geometry::buffer(gfx::BufferKind::Index, gc.ib.page);
        ib_off = gc.ib.offset;
    } else {
        const size_t vbytes = size_t(vc) * lay.vertex_stride;
        const size_t ib_bytes = size_t(sm.index_count) * (sm.index32 ? 4u : 2u);
        static std::vector<uint8_t> scratch_vb;
        scratch_vb.resize(vbytes);
        pack_canvas_interleaved(d->mesh_data, pos_ch, vc, to_canvas, cr->color(), eff_a, lay, ex_chs, scratch_vb.data());

        // 2. Promotion path: 2nd consecutive identical draw promotes VB and IB together into geometry_pool.
        if (same_state) {
            if (allow_promote && !gc.promote_tried) {
                gc.promote_tried = true;
                gc.release_vb();
                bool allocated_ib_now = false;
                if (!gc.ib.valid() && ib_bytes > 0 && sm.data.size() >= ib_bytes) {
                    if (geometry::alloc(gfx::BufferKind::Index, sm.data.data(), ib_bytes, gc.ib)) {
                        gc.ib_bytes = uint32_t(ib_bytes);
                        allocated_ib_now = true;
                    }
                }
                if (gc.ib.valid()) {
                    if (geometry::alloc(gfx::BufferKind::Vertex, scratch_vb.data(), vbytes, gc.vb)) {
                        gc.vb_bytes = uint32_t(vbytes);
                        gc.vb_stride = lay.vertex_stride;
                        gc.vb_vertex_count = uint32_t(vc);
                        gc.vb_channel_mask = lay_ch_mask;
                        vb_buf = geometry::buffer(gfx::BufferKind::Vertex, gc.vb.page);
                        vb_off = gc.vb.offset;
                        ib_buf = geometry::buffer(gfx::BufferKind::Index, gc.ib.page);
                        ib_off = gc.ib.offset;
                    } else if (allocated_ib_now) {
                        gc.release_ib();
                    }
                }
            }
            if (!ib_buf && gc.ib.valid()) {
                ib_buf = geometry::buffer(gfx::BufferKind::Index, gc.ib.page);
                ib_off = gc.ib.offset;
            }
        } else {
            // First draw or state/layout changed: keep IB only if mesh_version is unchanged (e.g. animating
            // transform/alpha or switching material/shader); animated SetMesh never enters promotion and stays
            // on the transient ring for both VB and IB.
            if (gc.vb.valid()) gc.release_vb();
            if (gc.ib.valid() && gc.mesh_version != d->mesh_version) gc.release_ib();
            gc.mesh_version = d->mesh_version;
            gc.to_canvas = to_canvas;
            gc.color = cr->color();
            gc.eff_a = eff_a;
            gc.vb_stride = lay.vertex_stride;
            gc.vb_vertex_count = uint32_t(vc);
            gc.vb_channel_mask = lay_ch_mask;
            gc.has_state = true;
            gc.promote_tried = false;
            if (gc.ib.valid()) {
                ib_buf = geometry::buffer(gfx::BufferKind::Index, gc.ib.page);
                ib_off = gc.ib.offset;
            }
        }

        if (!vb_buf) {
            if (!upload_transient_bytes(gfx::BufferKind::Vertex, scratch_vb.data(), vbytes, vb_buf, vb_off)) {
                if (upload_failed) *upload_failed = true;
                return false;
            }
        }
        if (!ib_buf) {
            if (!upload_transient_bytes(gfx::BufferKind::Index, sm.data.data(), ib_bytes, ib_buf, ib_off)) {
                if (upload_failed) *upload_failed = true;
                return false;
            }
        }
    }

    gfx::DrawCall call;
    call.streams[0] = {vb_buf, lay.vertex_stride, vb_off};
    call.stream_count = 1;
    call.attribs = lay.attribs;
    call.attrib_count = lay.attrib_count;
    call.index_buffer = ib_buf;
    call.index32 = sm.index32;
    call.first_index = ib_off / (sm.index32 ? 4u : 2u);
    call.index_count = sm.index_count;
    call.topology = gfx::Topology::Triangles;
    if (binding)
        return submit_draw_call_cached(*binding, mat, overrides, extra_kw, canvas_to_world, false, call,
                                       binding_prevalidated, env_unchanged);
    return submit_draw_call(mat, overrides, extra_kw, canvas_to_world, false, call);
}

void record_watched_material(CanvasDrawCache& cache, Material* mat, bool check_main_tex,
                             bool check_stencil_op = false, bool check_depth_stencil_write = false,
                             bool check_vertex_offset = false) {
    if (!mat || mat->is_destroyed()) return;
    auto read_st_op = [](Material* m) -> float {
        const PropValue* pv = m->props.find(ui_props().stencil_op);
        return pv ? pv->as_float() : 0.0f;
    };
    for (auto& wm : cache.materials) {
        if (wm.mat == mat) {
            if (check_main_tex && !wm.check_main_tex) {
                wm.check_main_tex = true;
                wm.mat_props_ver = mat->props.version();
                Texture* mt = nullptr;
                if (const PropValue* pv = mat->props.find(ui_props().main_tex))
                    if (Texture* t = pv->texture(); t && !t->is_destroyed()) mt = t;
                wm.main_tex = mt;
                wm.main_tex_format = texture_format_key(mt);
            }
            if (check_stencil_op && !wm.check_stencil_op) {
                wm.check_stencil_op = true;
                wm.mat_props_ver = mat->props.version();
                wm.stencil_op = read_st_op(mat);
            }
            if (check_depth_stencil_write && !wm.check_depth_stencil_write) {
                wm.check_depth_stencil_write = true;
                wm.writes_depth_or_stencil = material_writes_depth_or_stencil(mat, false);
                wm.mat_props_ver = mat->props.version();
            }
            if (check_vertex_offset && !wm.check_vertex_offset) {
                wm.check_vertex_offset = true;
                material_vertex_offset(mat, wm.vertex_offset_x, wm.vertex_offset_y);
                wm.mat_props_ver = mat->props.version();
            }
            return;
        }
    }
    CanvasDrawCache::WatchedMaterial wm;
    wm.mat = mat;
    wm.shader = mat->shader;
    wm.shader_data = (mat->shader && !mat->shader->is_destroyed()) ? mat->shader->data.get() : nullptr;
    wm.keywords_version = mat->keywords_version;
    wm.keywords_count = mat->keywords.size();
    wm.check_main_tex = check_main_tex;
    wm.check_stencil_op = check_stencil_op;
    wm.check_depth_stencil_write = check_depth_stencil_write;
    wm.check_vertex_offset = check_vertex_offset;
    if (check_main_tex || check_stencil_op || check_depth_stencil_write || check_vertex_offset)
        wm.mat_props_ver = mat->props.version();
    if (check_main_tex) {
        Texture* mt = nullptr;
        if (const PropValue* pv = mat->props.find(ui_props().main_tex))
            if (Texture* t = pv->texture(); t && !t->is_destroyed()) mt = t;
        wm.main_tex = mt;
        wm.main_tex_format = texture_format_key(mt);
    }
    if (check_stencil_op) wm.stencil_op = read_st_op(mat);
    if (check_depth_stencil_write) wm.writes_depth_or_stencil = material_writes_depth_or_stencil(mat, false);
    if (check_vertex_offset) material_vertex_offset(mat, wm.vertex_offset_x, wm.vertex_offset_y);
    cache.materials.push_back(wm);
}

size_t record_watched_renderer(CanvasDrawCache& cache, CanvasRenderer* cr, float parent_alpha, int32_t depth) {
    CanvasDrawCache::WatchedRenderer wr;
    wr.cr = cr;
    wr.depth = depth;
    pack_color_bits(cr->color(), wr.color_bits);
    wr.parent_alpha = parent_alpha;
    uint8_t flags = 0;
    if (cr->cull()) flags |= CanvasDrawCache::WatchedRenderer::kCull;
    if (cr->cull_transparent_mesh()) flags |= CanvasDrawCache::WatchedRenderer::kCullTransparent;
    if (cr->has_pop_instruction()) flags |= CanvasDrawCache::WatchedRenderer::kHasPop;
    if (cr->has_rect_clipping()) flags |= CanvasDrawCache::WatchedRenderer::kHasClip;
    const CanvasRenderer::Data* d = cr->data();
    wr.data_ptr = d;
    if (d) {
        wr.mesh_version = d->mesh_version;
        auto note_cache_tex = [&](const Texture* tex) {
            if (tex && (tex->is_destroyed() ||
                        (tex->class_id != ClassID::Texture2D && tex->class_id != ClassID::Cubemap))) {
                cache.has_non_asset_tex = true;
            }
        };
        wr.texture = d->texture;
        wr.alpha_texture = d->alpha_texture;
        note_cache_tex(d->texture);
        note_cache_tex(d->alpha_texture);
        if (d->texture && !d->texture->is_destroyed() && d->texture->class_id == ClassID::Texture2D) {
            flags |= CanvasDrawCache::WatchedRenderer::kTexIs2D;
            wr.tex_format = static_cast<const Texture2D*>(d->texture)->texture_format;
        }
        wr.mat_count = uint16_t(std::min<size_t>(d->materials.size(), 65535u));
        if (!d->materials.empty()) wr.mat0 = d->materials[0];
        const bool need_cold = cr->has_rect_clipping() || d->materials.size() > 1 || !d->pop_materials.empty() ||
                               !d->secondary_textures.empty();
        if (need_cold) {
            wr.cold_idx = int32_t(cache.cold_renderers.size());
            CanvasDrawCache::ColdRendererData cold;
            cold.clip_rect = d->clip_rect;
            cold.clip_softness = d->clipping_softness;
            if (d->materials.size() > 1) cold.extra_mats.assign(d->materials.begin() + 1, d->materials.end());
            if (!d->pop_materials.empty()) cold.pop_mats = d->pop_materials;
            if (!d->secondary_textures.empty()) {
                cold.sec_textures = d->secondary_textures;
                for (const auto& st : d->secondary_textures) note_cache_tex(st.texture);
            }
            cache.cold_renderers.push_back(std::move(cold));
        }
    }
    wr.flags = flags;
    const size_t idx = cache.renderers.size();
    cache.renderers.push_back(wr);
    return idx;
}

inline const CanvasMesh::Channel* valid_canvas_position_channel(const CanvasMesh& mesh) {
    const CanvasMesh::Channel* pos_ch = mesh.find_channel(0);
    if (!pos_ch || pos_ch->format != gfx::AttribFormat::Float32 || pos_ch->dim < 2) return nullptr;
    const int32_t vc = mesh.vertex_count;
    const size_t pos_elem = size_t(pos_ch->dim) * 4;
    if (vc <= 0 || size_t(vc) * pos_elem > pos_ch->data.size()) return nullptr;
    return pos_ch;
}

bool pack_merged_batch_items(const CanvasDrawCache::CachedDraw& cmd, std::vector<uint8_t>& out_verts,
                             std::vector<uint16_t>& out_indices) {
    out_verts.clear();
    out_indices.clear();
    uint32_t base_v = 0;
    for (const auto& mi : cmd.merged_items) {
        const CanvasRenderer* cr = mi.cr;
        const CanvasRenderer::Data* d = (cr && !cr->is_destroyed()) ? cr->data() : nullptr;
        if (!d || d->mesh_data.empty() || d->mesh_data.submeshes.size() != 1) return false;
        const int32_t vc = d->mesh_data.vertex_count;
        const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
        if (vc <= 0 || base_v + uint32_t(vc) > 65535u || sm.topology != 0 || sm.index32 || sm.index_count == 0 ||
            sm.data.size() < size_t(sm.index_count) * 2u || !valid_canvas_position_channel(d->mesh_data)) {
            return false;
        }
        append_cr_to_interleaved_buffers(cmd.layout, out_verts, out_indices, cr, mi.to_canvas, mi.eff_a, base_v);
        base_v += uint32_t(vc);
    }
    return !out_verts.empty() && !out_indices.empty();
}

bool layout_matches_canvas_mesh(const CanvasMesh& mesh, const CanvasInterleavedLayout& lay) {
    const int32_t vc = mesh.vertex_count;
    if (lay.color_unorm8) {
        const CanvasMesh::Channel* col_ch = mesh.find_channel(3);
        if (col_ch && col_ch->dim >= 3 && !col_ch->data.empty()) {
            if (col_ch->format != gfx::AttribFormat::UNorm8 || col_ch->dim != 4 ||
                size_t(vc) * 4u > col_ch->data.size()) {
                return false;
            }
        }
    }
    int ex_n = 0;
    for (const CanvasMesh::Channel& c : mesh.channels) {
        if (c.ch == 0 || c.ch == 3 || c.data.empty()) continue;
        if (c.ch >= 0 && c.ch < 16 && !(lay.vs_channel_mask & uint16_t(1u << c.ch))) continue;
        if (ex_n + 2 >= Mesh::kChannels) break;
        const uint32_t stride = uint32_t(gfx::attrib_format_bytes(c.format) * size_t(c.dim));
        if (size_t(vc) * stride > c.data.size()) continue;
        if (ex_n >= lay.extra_count) return false;
        if (lay.extras[ex_n].ch != c.ch || lay.extras[ex_n].format != c.format || lay.extras[ex_n].dim != c.dim)
            return false;
        ex_n++;
    }
    return ex_n == lay.extra_count;
}

bool draws_share_batch_state(const CanvasDrawCache::CachedDraw& a, const CanvasDrawCache::CachedDraw& b) {
    if (a.mat != b.mat || a.main_tex != b.main_tex || a.alpha_tex != b.alpha_tex ||
        a.has_rect_clipping != b.has_rect_clipping || a.is_alpha8 != b.is_alpha8 ||
        a.secondary_textures.size() != b.secondary_textures.size()) {
        return false;
    }
    if (a.has_rect_clipping && (std::memcmp(&a.clip_rect, &b.clip_rect, sizeof(Rect)) != 0 ||
                                std::memcmp(&a.clip_softness, &b.clip_softness, sizeof(Vector2)) != 0)) {
        return false;
    }
    return true;
}

bool draws_have_same_layout(const CanvasInterleavedLayout& a, const CanvasInterleavedLayout& b) {
    if (a.vs_channel_mask != b.vs_channel_mask || a.extra_count != b.extra_count) return false;
    for (int i = 0; i < a.extra_count; ++i) {
        if (a.extras[i].ch != b.extras[i].ch || a.extras[i].format != b.extras[i].format ||
            a.extras[i].dim != b.extras[i].dim) {
            return false;
        }
    }
    return true;
}

bool draws_can_merge_in_aabb_opt(const CanvasDrawCache::CachedDraw& a, const CanvasDrawCache::CachedDraw& b) {
    if (!a.secondary_textures.empty() || !b.secondary_textures.empty() || a.index32 || b.index32 ||
        a.topology != gfx::Topology::Triangles || b.topology != gfx::Topology::Triangles) {
        return false;
    }
    return draws_share_batch_state(a, b) && draws_have_same_layout(a.layout, b.layout);
}

struct Box2D {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
};

inline bool boxes_overlap_padded(const Box2D& a, const Box2D& b) {
    constexpr float kPad = 1.0f;
    return a.x0 < b.x1 + kPad && b.x0 < a.x1 + kPad && a.y0 < b.y1 + kPad && b.y0 < a.y1 + kPad;
}

bool compute_cr_canvas_aabb(const CanvasRenderer* cr, const Matrix4& to_canvas, Box2D& out) {
    if (!cr || cr->is_destroyed()) return false;
    const CanvasRenderer::Data* d = cr->data();
    if (!d || d->mesh_data.empty()) return false;
    const CanvasMesh::Channel* pos_ch = valid_canvas_position_channel(d->mesh_data);
    if (!pos_ch) return false;
    const int32_t vc = d->mesh_data.vertex_count;
    if (vc <= 0) return false;
    const size_t pos_elem = size_t(pos_ch->dim) * 4u;
    const bool has_z = pos_ch->dim >= 3;
    const uint8_t* p = pos_ch->data.data();
    const float* m = to_canvas.m;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int32_t i = 0; i < vc; ++i, p += pos_elem) {
        float lx, ly, lz = 0.0f;
        std::memcpy(&lx, p + 0, 4);
        std::memcpy(&ly, p + 4, 4);
        if (has_z) std::memcpy(&lz, p + 8, 4);
        const float wx = m[0] * lx + m[4] * ly + m[8] * lz + m[12];
        const float wy = m[1] * lx + m[5] * ly + m[9] * lz + m[13];
        if (!std::isfinite(wx) || !std::isfinite(wy)) return false;
        if (wx < x0) x0 = wx;
        if (wx > x1) x1 = wx;
        if (wy < y0) y0 = wy;
        if (wy > y1) y1 = wy;
    }
    out = {x0, y0, x1, y1};
    return true;
}

bool compute_cached_draw_aabb_and_vc(const CanvasDrawCache::CachedDraw& cmd, Box2D& out_box, uint32_t& out_vc) {
    using Kind = CanvasDrawCache::CachedDraw::Kind;
    if (cmd.kind == Kind::SingleSubmesh) {
        if (!compute_cr_canvas_aabb(cmd.single_cr, cmd.single_to_canvas, out_box)) return false;
        out_vc = uint32_t(cmd.single_cr->data()->mesh_data.vertex_count);
        return true;
    }
    if (cmd.kind == Kind::MergedBatch && !cmd.merged_items.empty()) {
        Box2D u{1e30f, 1e30f, -1e30f, -1e30f};
        uint32_t total_vc = 0;
        for (const auto& mi : cmd.merged_items) {
            Box2D ib;
            if (!compute_cr_canvas_aabb(mi.cr, mi.to_canvas, ib)) return false;
            if (ib.x0 < u.x0) u.x0 = ib.x0;
            if (ib.y0 < u.y0) u.y0 = ib.y0;
            if (ib.x1 > u.x1) u.x1 = ib.x1;
            if (ib.y1 > u.y1) u.y1 = ib.y1;
            total_vc += uint32_t(mi.cr->data()->mesh_data.vertex_count);
        }
        out_box = u;
        out_vc = total_vc;
        return true;
    }
    return false;
}

void append_draw_to_merged(CanvasDrawCache::CachedDraw& dst, CanvasDrawCache::CachedDraw&& src) {
    using Kind = CanvasDrawCache::CachedDraw::Kind;
    if (dst.layout.color_unorm8 && !src.layout.color_unorm8) {
        upgrade_canvas_layout_to_float32(dst.layout);
    }
    if (dst.kind == Kind::SingleSubmesh) {
        dst.merged_items.clear();
        dst.merged_items.push_back({dst.single_cr, dst.single_to_canvas, dst.single_eff_a});
        dst.single_cr = nullptr;
        dst.single_gpu_synced = false;
        dst.kind = Kind::MergedBatch;
    }
    if (src.kind == Kind::SingleSubmesh) {
        dst.merged_items.push_back({src.single_cr, src.single_to_canvas, src.single_eff_a});
    } else if (src.kind == Kind::MergedBatch) {
        dst.merged_items.insert(dst.merged_items.end(), src.merged_items.begin(), src.merged_items.end());
    }
    dst.item_count = uint32_t(dst.merged_items.size());
    dst.index_count += src.index_count;
    dst.merged_dirty = false;
    dst.merged_stable_frames = 1;
    dst.release_gpu();
    src.release_gpu();
}

// Reorders non-overlapping 2D overlay draws within mask-free spans using Unity's depth-layer
// algorithm plus a conservative layer-sinking pass, grouping compatible draws to merge them into
// fewer MergedBatch draw calls and grouping same-shader draws together to reduce shader switches.
// Preserves exact painter's order for every pair whose padded 2D canvas AABBs overlap.
void optimize_draw_list_by_aabb(std::vector<CanvasDrawCache::CachedDraw>& draws,
                                std::vector<CanvasDrawCache::ReorderGuard>* out_guards, bool* out_reordered,
                                std::vector<Material*>* out_watch_voff_mats = nullptr) {
    if (out_guards) out_guards->clear();
    if (out_reordered) *out_reordered = false;
    if (out_watch_voff_mats) out_watch_voff_mats->clear();
    if (draws.size() < 2 || !draw_batching_enabled()) return;

    using CachedDraw = CanvasDrawCache::CachedDraw;
    using Kind = CachedDraw::Kind;
    static const std::vector<std::string> kClipRectKeyword = {"UNITY_UI_CLIP_RECT"};

    const size_t total = draws.size();
    std::vector<uint8_t> is_barrier(total, 0);
    std::vector<uint8_t> can_merge(total, 0);
    std::vector<Box2D> boxes(total);
    std::vector<uint32_t> vcs(total, 0);

    for (size_t i = 0; i < total; ++i) {
        const CachedDraw& d = draws[i];
        if (d.mask_id >= 0 || d.kind == Kind::RawTransient || !d.mat || d.mat->is_destroyed()) {
            is_barrier[i] = 1;
            continue;
        }
        const std::vector<std::string>* extra_kw = d.has_rect_clipping ? &kClipRectKeyword : nullptr;
        bool watch_voff = false;
        const bool may_displace = material_may_displace_ui_vertices(d.mat, extra_kw, &watch_voff);
        if (watch_voff && out_watch_voff_mats) out_watch_voff_mats->push_back(d.mat);
        if (!material_allows_geometry_batching(d.mat, extra_kw, false) ||
            material_writes_depth_or_stencil(d.mat, false) || may_displace ||
            !compute_cached_draw_aabb_and_vc(d, boxes[i], vcs[i])) {
            is_barrier[i] = 1;
            continue;
        }
        can_merge[i] =
            (!d.index32 && d.secondary_textures.empty() && d.topology == gfx::Topology::Triangles && vcs[i] <= 65535u)
                ? 1u
                : 0u;
    }

    constexpr size_t kMaxSpan = 128;
    std::vector<CachedDraw> output;
    output.reserve(total);
    uint16_t next_span_id = 1;
    bool any_changed = false;

    size_t pos = 0;
    while (pos < total) {
        if (is_barrier[pos]) {
            output.push_back(std::move(draws[pos++]));
            continue;
        }
        size_t end = pos;
        while (end < total && !is_barrier[end] && (end - pos) < kMaxSpan) ++end;
        const size_t n = end - pos;
        if (n < 2) {
            output.push_back(std::move(draws[pos++]));
            continue;
        }

        // Step 1: Assign minimal 2D depth layers (overlapping earlier draws strictly precede later ones).
        int layer[kMaxSpan]{};
        int max_layer = 0;
        for (size_t i = 0; i < n; ++i) {
            int l = 0;
            for (size_t j = 0; j < i; ++j) {
                if (boxes_overlap_padded(boxes[pos + i], boxes[pos + j])) {
                    if (layer[j] + 1 > l) l = layer[j] + 1;
                }
            }
            layer[i] = l;
            if (l > max_layer) max_layer = l;
        }

        // Step 2: Layer-sinking pass — move a mergeable draw up into the layer of a matching later
        // draw when no overlapping later draw sits at or below that target layer.
        for (size_t ri = n; ri-- > 0;) {
            if (!can_merge[pos + ri]) continue;
            int upper = max_layer;
            for (size_t m = ri + 1; m < n; ++m) {
                if (boxes_overlap_padded(boxes[pos + ri], boxes[pos + m])) {
                    if (layer[m] - 1 < upper) upper = layer[m] - 1;
                }
            }
            if (upper <= layer[ri]) continue;
            int best_l = -1;
            for (size_t k = 0; k < n; ++k) {
                if (k == ri || !can_merge[pos + k]) continue;
                if (layer[k] > layer[ri] && layer[k] <= upper &&
                    draws_can_merge_in_aabb_opt(draws[pos + ri], draws[pos + k])) {
                    if (best_l < 0 || layer[k] < best_l) best_l = layer[k];
                }
            }
            if (best_l > layer[ri]) layer[ri] = best_l;
        }

        // Step 3: Within each layer (all pairwise disjoint), group by Shader* then exact merge key
        // in ascending original index order so every merged batch preserves original DFS order.
        size_t order[kMaxSpan]{};
        size_t ord_n = 0;
        uint8_t used[kMaxSpan]{};
        Shader* prev_shader = nullptr;
        for (int l = 0; l <= max_layer; ++l) {
            auto emit_shader_group = [&](Shader* sh) {
                for (size_t i = 0; i < n; ++i) {
                    if (used[i] || layer[i] != l) continue;
                    if (draws[pos + i].mat->shader != sh) continue;
                    // Emit i and all subsequent draws in this layer that share its exact merge key.
                    used[i] = 1;
                    order[ord_n++] = i;
                    if (can_merge[pos + i]) {
                        for (size_t j = i + 1; j < n; ++j) {
                            if (used[j] || layer[j] != l || !can_merge[pos + j]) continue;
                            if (draws_can_merge_in_aabb_opt(draws[pos + i], draws[pos + j])) {
                                used[j] = 1;
                                order[ord_n++] = j;
                            }
                        }
                    }
                    prev_shader = sh;
                }
            };
            if (prev_shader) emit_shader_group(prev_shader);
            for (size_t i = 0; i < n; ++i) {
                if (!used[i] && layer[i] == l) emit_shader_group(draws[pos + i].mat->shader);
            }
        }

        bool span_reordered = false;
        for (size_t k = 0; k < n; ++k) {
            if (order[k] != k) {
                span_reordered = true;
                break;
            }
        }
        bool span_merges = false;
        for (size_t k = 1; k < n; ++k) {
            const size_t a = order[k - 1], b = order[k];
            if (can_merge[pos + a] && can_merge[pos + b] && a < b &&
                draws_can_merge_in_aabb_opt(draws[pos + a], draws[pos + b]) && vcs[pos + a] + vcs[pos + b] <= 65535u) {
                span_merges = true;
                break;
            }
        }

        if (!span_reordered && !span_merges) {
            for (size_t i = 0; i < n; ++i) output.push_back(std::move(draws[pos + i]));
            pos = end;
            continue;
        }

        any_changed = true;
        uint32_t orig_item_counts[kMaxSpan]{};
        for (size_t i = 0; i < n; ++i) {
            const CachedDraw& d = draws[pos + i];
            orig_item_counts[i] =
                (d.kind == Kind::MergedBatch) ? uint32_t(d.merged_items.size()) : 1u;
        }
        uint16_t emitted_idx[kMaxSpan]{};
        const size_t span_out_base = output.size();
        uint32_t cur_vc = 0;
        size_t cur_last_orig = 0;
        bool cur_mergeable = false;

        for (size_t k = 0; k < n; ++k) {
            const size_t orig = order[k];
            const bool merge_with_prev =
                output.size() > span_out_base && cur_mergeable && can_merge[pos + orig] && cur_last_orig < orig &&
                cur_vc + vcs[pos + orig] <= 65535u && draws_can_merge_in_aabb_opt(output.back(), draws[pos + orig]);
            if (merge_with_prev) {
                append_draw_to_merged(output.back(), std::move(draws[pos + orig]));
                cur_vc += vcs[pos + orig];
                cur_last_orig = orig;
                emitted_idx[orig] = uint16_t(output.size() - 1 - span_out_base);
            } else {
                output.push_back(std::move(draws[pos + orig]));
                cur_vc = vcs[pos + orig];
                cur_last_orig = orig;
                cur_mergeable = (can_merge[pos + orig] != 0);
                emitted_idx[orig] = uint16_t(output.size() - 1 - span_out_base);
            }
        }

        if (span_reordered) {
            if (out_reordered) *out_reordered = true;
            if (out_guards) {
                const uint16_t sid = next_span_id++;
                size_t merged_cursor[kMaxSpan]{};
                for (size_t k = 0; k < n; ++k) {
                    const size_t oi = order[k];
                    const size_t local_ei = size_t(emitted_idx[oi]);
                    const CachedDraw& out_d = output[span_out_base + local_ei];
                    if (out_d.kind == Kind::SingleSubmesh) {
                        const Box2D& bx = boxes[pos + oi];
                        out_guards->push_back(
                            {out_d.single_cr, bx.x0, bx.y0, bx.x1, bx.y1, sid, uint16_t(oi), emitted_idx[oi]});
                    } else if (out_d.kind == Kind::MergedBatch) {
                        const size_t begin_mi = merged_cursor[local_ei];
                        const size_t end_mi = std::min(begin_mi + size_t(orig_item_counts[oi]), out_d.merged_items.size());
                        merged_cursor[local_ei] = end_mi;
                        for (size_t mi = begin_mi; mi < end_mi; ++mi) {
                            const auto& item = out_d.merged_items[mi];
                            Box2D ib{};
                            if (compute_cr_canvas_aabb(item.cr, item.to_canvas, ib)) {
                                out_guards->push_back(
                                    {item.cr, ib.x0, ib.y0, ib.x1, ib.y1, sid, uint16_t(oi), emitted_idx[oi]});
                            }
                        }
                    }
                }
            }
        }
        pos = end;
    }

    draws = std::move(output);
    (void)any_changed;
}

void optimize_canvas_draws(CanvasDrawCache& cache) {
    if (!cache.is_overlay || cache.draws.size() < 2) return;
    std::vector<Material*> watch_voff_mats;
    optimize_draw_list_by_aabb(cache.draws, &cache.reorder_guards, &cache.has_reordered_draws, &watch_voff_mats);
    for (Material* m : watch_voff_mats) {
        if (m && !m->is_destroyed()) record_watched_material(cache, m, false, false, false, true);
    }
    if (cache.has_reordered_draws) {
        for (const auto& d : cache.draws)
            if (d.mat && !d.mat->is_destroyed()) record_watched_material(cache, d.mat, false, false, true);
    }
}

bool verify_mutated_reorder_guards(CanvasDrawCache& cache, const std::vector<const CanvasRenderer*>& mutated_crs) {
    if (!cache.has_reordered_draws || mutated_crs.empty()) return true;
    std::vector<size_t> touched;
    touched.reserve(mutated_crs.size());
    for (size_t gi = 0; gi < cache.reorder_guards.size(); ++gi) {
        auto& g = cache.reorder_guards[gi];
        bool hit = false;
        for (const CanvasRenderer* cr : mutated_crs) {
            if (g.cr == cr) {
                hit = true;
                break;
            }
        }
        if (!hit) continue;
        // Find current to_canvas matrix for g.cr from its linked draw.
        const Matrix4* cur_m = nullptr;
        for (const auto& wr : cache.renderers) {
            if (wr.cr == g.cr) {
                if (wr.single_draw_idx >= 0) {
                    cur_m = &cache.draws[size_t(wr.single_draw_idx)].single_to_canvas;
                } else if (wr.merged_draw_idx >= 0) {
                    cur_m = &cache.draws[size_t(wr.merged_draw_idx)].merged_items[size_t(wr.merged_item_idx)].to_canvas;
                }
                break;
            }
        }
        if (!cur_m) return false;
        Box2D nb{};
        if (!compute_cr_canvas_aabb(g.cr, *cur_m, nb)) return false;
        g.x0 = nb.x0;
        g.y0 = nb.y0;
        g.x1 = nb.x1;
        g.y1 = nb.y1;
        touched.push_back(gi);
    }
    for (size_t gi : touched) {
        const auto& g = cache.reorder_guards[gi];
        const Box2D gb{g.x0, g.y0, g.x1, g.y1};
        for (size_t oi = 0; oi < cache.reorder_guards.size(); ++oi) {
            if (oi == gi) continue;
            const auto& o = cache.reorder_guards[oi];
            if (o.span_id != g.span_id || o.emitted_idx == g.emitted_idx) continue;
            if (boxes_overlap_padded(gb, {o.x0, o.y0, o.x1, o.y1})) {
                if ((g.orig_idx < o.orig_idx) != (g.emitted_idx < o.emitted_idx)) return false;
            }
        }
    }
    return true;
}

// Links standalone SingleSubmesh draws (including UI.Mask push+pop pairs) and MergedBatch
// constituent items back to their WatchedRenderer and WatchedTransform (leaf or non-leaf) so
// in-place mesh/color/transform updates update only the affected draws without rebuilding the
// canvas tree or entering cache cooldown.
void link_updatable_draws(CanvasDrawCache& cache) {
    auto cr_draw_count = [&](const CanvasRenderer* target) {
        int count = 0;
        for (const auto& other : cache.draws) {
            if (other.kind == CanvasDrawCache::CachedDraw::Kind::SingleSubmesh) {
                if (other.single_cr == target) count++;
            } else if (other.kind == CanvasDrawCache::CachedDraw::Kind::MergedBatch) {
                for (const auto& mi : other.merged_items) {
                    if (mi.cr == target) count++;
                }
            }
        }
        return count;
    };

    for (size_t di = 0; di < cache.draws.size(); ++di) {
        const auto& cmd = cache.draws[di];
        // Skip if an adjacent draw shares batch state (e.g. >65535-vertex split) so mesh size
        // changes never miss a potential batch merge.
        if (cmd.mask_id < 0 &&
            ((di > 0 && draws_share_batch_state(cache.draws[di - 1], cmd)) ||
             (di + 1 < cache.draws.size() && draws_share_batch_state(cache.draws[di + 1], cmd)))) {
            continue;
        }
        if (cmd.kind == CanvasDrawCache::CachedDraw::Kind::SingleSubmesh && cmd.single_cr) {
            const int cnt = cr_draw_count(cmd.single_cr);
            if (cnt == 1) {
                for (auto& wr : cache.renderers) {
                    if (wr.cr == cmd.single_cr) {
                        if (!(wr.flags & CanvasDrawCache::WatchedRenderer::kHasPop) && wr.data_ptr &&
                            !wr.data_ptr->mesh_data.empty()) {
                            wr.single_draw_idx = int32_t(di);
                            if (wr.data_ptr->mesh_data.vertex_count <= 65535)
                                wr.flags |= CanvasDrawCache::WatchedRenderer::kSingleVcLe65535;
                        }
                        break;
                    }
                }
            } else if (cnt == 2 && !cmd.is_mask_pop && cmd.mask_id >= 0) {
                // UI.Mask push+pop pair: locate its matching pop SingleSubmesh so moving/updating the
                // mask updates both push and pop in place without forcing cache rebuild/cooldown.
                int32_t pop_idx = -1;
                for (size_t dj = di + 1; dj < cache.draws.size(); ++dj) {
                    const auto& other = cache.draws[dj];
                    if (other.kind == CanvasDrawCache::CachedDraw::Kind::SingleSubmesh &&
                        other.single_cr == cmd.single_cr && other.is_mask_pop && other.mask_id == cmd.mask_id) {
                        pop_idx = int32_t(dj);
                        break;
                    }
                }
                if (pop_idx >= 0) {
                    for (auto& wr : cache.renderers) {
                        if (wr.cr == cmd.single_cr) {
                            if ((wr.flags & CanvasDrawCache::WatchedRenderer::kHasPop) && wr.data_ptr &&
                                !wr.data_ptr->mesh_data.empty()) {
                                wr.single_draw_idx = int32_t(di);
                                wr.pop_draw_idx = pop_idx;
                                if (wr.data_ptr->mesh_data.vertex_count <= 65535)
                                    wr.flags |= CanvasDrawCache::WatchedRenderer::kSingleVcLe65535;
                            }
                            break;
                        }
                    }
                }
            }
        } else if (cmd.kind == CanvasDrawCache::CachedDraw::Kind::MergedBatch && !cmd.merged_items.empty()) {
            for (size_t mi_idx = 0; mi_idx < cmd.merged_items.size(); ++mi_idx) {
                const CanvasRenderer* cr = cmd.merged_items[mi_idx].cr;
                if (!cr || cr_draw_count(cr) != 1) continue;
                for (auto& wr : cache.renderers) {
                    if (wr.cr == cr) {
                        if (!(wr.flags & CanvasDrawCache::WatchedRenderer::kHasPop) && wr.data_ptr &&
                            !wr.data_ptr->mesh_data.empty()) {
                            wr.merged_draw_idx = int32_t(di);
                            wr.merged_item_idx = int32_t(mi_idx);
                        }
                        break;
                    }
                }
            }
        }
    }
    for (size_t ti = 0; ti < cache.transforms.size(); ++ti) {
        auto& wt = cache.transforms[ti];
        if (!wt.t || !wt.t->game_object) continue;
        GameObject* go = wt.t->game_object;
        for (const auto& wr : cache.renderers) {
            if (wr.cr && wr.cr->game_object == go) {
                if (wr.single_draw_idx >= 0) {
                    cache.xform_nodes[ti].single_draw_idx = wr.single_draw_idx;
                    cache.xform_nodes[ti].pop_draw_idx = wr.pop_draw_idx;
                } else if (wr.merged_draw_idx >= 0) {
                    cache.xform_nodes[ti].merged_draw_idx = wr.merged_draw_idx;
                    cache.xform_nodes[ti].merged_item_idx = wr.merged_item_idx;
                } else if (wr.flags & CanvasDrawCache::WatchedRenderer::kEmittedDraw) {
                    cache.xform_nodes[ti].has_unlinked_cr = 1;
                }
                break;
            }
        }
    }
}

bool validate_canvas_cache(CanvasDrawCache& cache, const gfx::Device* dev, const Canvas* root,
                           const Transform* start_transform, bool is_overlay, const Matrix4& start_to_canvas,
                           bool start_is_rt, const Rect& start_rect, size_t start_child_count, float parent_alpha,
                           bool* out_mutated = nullptr) {
    if (out_mutated) *out_mutated = false;
    if (!cache.valid || cache.dev != dev || cache.structure_gen != ui_structure_generation() ||
        cache.root_structure_gen != root->structure_gen ||
        (cache.owner && cache.owner_structure_gen != cache.owner->structure_gen) ||
        cache.start_transform != start_transform ||
        (start_transform && cache.start_subtree_structure_version != start_transform->subtree_structure_version) ||
        cache.global_kw_gen != global_keywords_generation() ||
        cache.batching_on != draw_batching_enabled() || cache.is_overlay != is_overlay || cache.root_canvas != root ||
        cache.start_is_rt != start_is_rt || cache.start_child_count != start_child_count ||
        !float_bits_equal(cache.parent_alpha, parent_alpha) ||
        !cache.start_to_canvas.bit_equals(start_to_canvas) ||
        (start_is_rt && !rect_bits_equal(cache.start_rect, start_rect))) {
        return false;
    }

    for (const auto& sc : cache.sub_canvases) {
        if (!sc.canvas || sc.canvas->is_destroyed() || sc.canvas->enabled != sc.enabled ||
            sc.canvas->override_sorting != sc.override_sorting) {
            return false;
        }
    }

    for (const auto& wg : cache.groups) {
        if (!wg.cg || wg.cg->is_destroyed() || wg.cg->enabled != wg.enabled ||
            wg.cg->ignore_parent_groups != wg.ignore_parent_groups ||
            !float_bits_equal(wg.cg->alpha, wg.alpha)) {
            return false;
        }
    }

    // Hierarchy changes were checked above. Setter notifications cover visible and skipped
    // renderers alike. Texture lifetime/format changes can happen without a renderer setter.
    const uint64_t cur_tex_gen =
        cache.has_non_asset_tex ? texture_state_generation() : texture_asset_state_generation();
    const bool check_tex_state = (cache.tex_state_gen != cur_tex_gen);
    const bool check_renderers = !cache.owner || cache.renderer_gen != cache.owner->renderer_gen;
    if (!check_renderers && !check_tex_state) g_canvas_cache_stats.renderer_scan_skips++;

    // Fast-check renderers that produced no draw at build time (empty, culled, or transparent-culled).
    using SR = CanvasDrawCache::SkippedRenderer;
    const size_t skipped_count = check_renderers ? cache.skipped_renderers.size() : 0;
    for (size_t idx = 0; idx < skipped_count; ++idx) {
        const auto& sr = cache.skipped_renderers[idx];
        CanvasRenderer* cr = sr.cr;
        if (__builtin_expect(!cr || cr->is_destroyed(), 0)) return false;
        cr->set_depth(sr.depth);
        switch (sr.reason) {
            case SR::Reason::Culled:
                if (!cr->cull()) return false;
                break;
            case SR::Reason::NoData:
                if (cr->data() != nullptr) return false;
                break;
            case SR::Reason::EmptyMeshOrMat: {
                const CanvasRenderer::Data* d = cr->data();
                if (d != sr.data_ptr || d->mesh_version != sr.mesh_version ||
                    d->materials.size() != sr.mat_count) {
                    return false;
                }
                break;
            }
            case SR::Reason::ParentAlphaZero:
                if (!cr->cull_transparent_mesh() || !(cr->color().a * 0.0f <= 0.0f)) return false;
                break;
            case SR::Reason::SelfAlphaZero:
                if (!cr->cull_transparent_mesh() || !(cr->color().a <= 0.0f)) return false;
                break;
        }
    }

    bool mutated = false;
    std::vector<const CanvasRenderer*> mutated_geom_crs;

    const uint64_t cur_ui_tgen = ui_transform_change_generation();
    const uint64_t cur_canvas_tgen = cache.owner ? cache.owner->transform_gen : 0;
    const size_t xform_n = cache.transforms.size();
    if (xform_n > 0) {
        if (cache.owner && cache.ui_transform_gen == cur_ui_tgen &&
            cache.canvas_transform_gen == cur_canvas_tgen) {
            g_canvas_cache_stats.xform_gen_skips++;
        } else {
            auto process_xform_node = [&](size_t ti, uint32_t& dirty_until) -> bool {
                auto& wt = cache.transforms[ti];
                const Transform* t = wt.t;
                if (__builtin_expect(!t || t->is_destroyed(), 0)) return false;
                const bool in_dirty_subtree = uint32_t(ti) < dirty_until;
                const uint64_t cur_ver = t->transform_version;
                if (__builtin_expect(!in_dirty_subtree && cur_ver == wt.transform_version, 1)) {
                    g_canvas_cache_stats.xform_version_skips++;
                    return true;
                }
                auto& nd = cache.xform_nodes[ti];
                if (t->children.size() != nd.child_count) return false;
                bool changed = false;
                if (cur_ver != wt.transform_version) {
                    changed = !trs_bits_equal(t, nd.trs_bits);
                    if (nd.is_rect) {
                        if (t->class_id != ClassID::RectTransform) return false;
                        const auto* rt = static_cast<const RectTransform*>(t);
                        if (!changed && !rt_bits_equal(rt, nd.rt_bits)) changed = true;
                    }
                    wt.transform_version = cur_ver;
                }
                if (changed || in_dirty_subtree) {
                    // Recompute this node (and propagate across its pre-order subtree via dirty_until) in place.
                    if (nd.has_unlinked_cr) return false;
                    const Matrix4& p_mat = (nd.parent_idx < 0)
                                               ? cache.start_to_canvas
                                               : cache.xform_nodes[size_t(nd.parent_idx)].node_to_canvas;
                    const Rect& p_rect = (nd.parent_idx < 0)
                                             ? cache.start_rect
                                             : cache.xform_nodes[size_t(nd.parent_idx)].node_rect;
                    const bool p_is_rt = (nd.parent_idx < 0)
                                             ? cache.start_is_rt
                                             : (cache.xform_nodes[size_t(nd.parent_idx)].is_rect != 0);
                    bool node_is_rt = false;
                    Rect node_rect{0.0f, 0.0f, 0.0f, 0.0f};
                    const Vector3 child_lp = child_local_pos_and_rect(t, p_is_rt, p_rect, node_is_rt, node_rect);
                    const Matrix4 m = compose_local_affine_with_pos(p_mat, child_lp, t->local_rotation, t->local_scale);
                    nd.node_to_canvas = m;
                    nd.node_rect = node_rect;
                    if (nd.single_draw_idx >= 0) {
                        auto& cmd = cache.draws[size_t(nd.single_draw_idx)];
                        cmd.single_to_canvas = m;
                        cmd.single_gpu_synced = false;
                        if (nd.pop_draw_idx >= 0) {
                            auto& pop_cmd = cache.draws[size_t(nd.pop_draw_idx)];
                            pop_cmd.single_to_canvas = m;
                            pop_cmd.single_gpu_synced = false;
                        }
                        mutated = true;
                        if (cache.has_reordered_draws && cmd.single_cr) mutated_geom_crs.push_back(cmd.single_cr);
                    } else if (nd.merged_draw_idx >= 0) {
                        auto& cmd = cache.draws[size_t(nd.merged_draw_idx)];
                        auto& mi = cmd.merged_items[size_t(nd.merged_item_idx)];
                        mi.to_canvas = m;
                        cmd.merged_dirty = true;
                        mutated = true;
                        if (cache.has_reordered_draws && mi.cr) mutated_geom_crs.push_back(mi.cr);
                    }
                    if (changed) {
                        pack_trs_bits(t, nd.trs_bits);
                        if (nd.is_rect) pack_rt_bits(static_cast<const RectTransform*>(t), nd.rt_bits);
                        if (nd.subtree_end > dirty_until) dirty_until = nd.subtree_end;
                    }
                }
                return true;
            };

            bool used_sparse = false;
            if (cache.owner && cache.ui_transform_gen == cur_ui_tgen &&
                xform_n > CanvasDrawCache::WatchedTransformSet::kInlineMax &&
                cache.owner->dirty_transform_count > 0 &&
                cache.owner->dirty_transform_count <= Canvas::kMaxDirtyTransforms) {
                uint32_t dirty_indices[Canvas::kMaxDirtyTransforms];
                const uint8_t dcount = cache.owner->dirty_transform_count;
                bool all_resolved = true;
                for (uint8_t di = 0; di < dcount; ++di) {
                    const uint32_t idx =
                        cache.watched_set.find_index(cache.owner->dirty_transforms[di], cache.transforms);
                    if (idx >= xform_n) {
                        all_resolved = false;
                        break;
                    }
                    dirty_indices[di] = idx;
                }
                if (all_resolved) {
                    // Sort ascending so pre-order ancestors always precede descendants.
                    for (uint8_t a = 1; a < dcount; ++a) {
                        const uint32_t v = dirty_indices[a];
                        uint8_t b = a;
                        while (b > 0 && dirty_indices[b - 1] > v) {
                            dirty_indices[b] = dirty_indices[b - 1];
                            --b;
                        }
                        dirty_indices[b] = v;
                    }
                    uint32_t cursor = 0;
                    for (uint8_t di = 0; di < dcount; ++di) {
                        const uint32_t start_ti = dirty_indices[di];
                        if (start_ti < cursor) continue;
                        uint32_t dirty_until = 0;
                        uint32_t ti = start_ti;
                        do {
                            if (!process_xform_node(ti, dirty_until)) return false;
                            ++ti;
                        } while (ti < dirty_until && ti < xform_n);
                        cursor = ti;
                    }
                    g_canvas_cache_stats.xform_sparse_skips++;
                    used_sparse = true;
                }
            }
            if (!used_sparse) {
                uint32_t dirty_until = 0;
                for (size_t ti = 0; ti < xform_n; ++ti) {
                    if (!process_xform_node(ti, dirty_until)) return false;
                }
            }
        }
    }

    using WR = CanvasDrawCache::WatchedRenderer;
    const size_t watched_count = (check_renderers || check_tex_state) ? cache.renderers.size() : 0;
    for (size_t idx = 0; idx < watched_count; ++idx) {
        auto& wr = cache.renderers[idx];
        CanvasRenderer* cr = wr.cr;
        if (!cr || cr->is_destroyed()) return false;
        cr->set_depth(wr.depth);
        const uint8_t cur_flags = (cr->cull() ? WR::kCull : 0u) |
                                  (cr->cull_transparent_mesh() ? WR::kCullTransparent : 0u) |
                                  (cr->has_pop_instruction() ? WR::kHasPop : 0u) |
                                  (cr->has_rect_clipping() ? WR::kHasClip : 0u);
        if ((wr.flags & (WR::kCull | WR::kCullTransparent | WR::kHasPop | WR::kHasClip)) != cur_flags) return false;
        const Color& tint = cr->color();
        if (!color_bits_equal(tint, wr.color_bits)) {
            if (wr.single_draw_idx < 0 && wr.merged_draw_idx < 0) return false;
            const float eff_a = wr.parent_alpha * tint.a;
            if (cr->cull_transparent_mesh() && eff_a <= 0.001f) return false;
            pack_color_bits(tint, wr.color_bits);
            if (wr.single_draw_idx >= 0) {
                auto& cmd = cache.draws[size_t(wr.single_draw_idx)];
                if (cmd.layout.color_unorm8 &&
                    (tint.r != 1.0f || tint.g != 1.0f || tint.b != 1.0f || eff_a != 1.0f)) {
                    return false;
                }
                cmd.single_eff_a = eff_a;
                cmd.single_gpu_synced = false;
                if (wr.pop_draw_idx >= 0) {
                    auto& pop_cmd = cache.draws[size_t(wr.pop_draw_idx)];
                    if (pop_cmd.layout.color_unorm8 &&
                        (tint.r != 1.0f || tint.g != 1.0f || tint.b != 1.0f || eff_a != 1.0f)) {
                        return false;
                    }
                    pop_cmd.single_eff_a = eff_a;
                    pop_cmd.single_gpu_synced = false;
                }
            } else {
                auto& cmd = cache.draws[size_t(wr.merged_draw_idx)];
                if (cmd.layout.color_unorm8 &&
                    (tint.r != 1.0f || tint.g != 1.0f || tint.b != 1.0f || eff_a != 1.0f)) {
                    return false;
                }
                cmd.merged_items[size_t(wr.merged_item_idx)].eff_a = eff_a;
                cmd.merged_dirty = true;
            }
            mutated = true;
        }
        const CanvasRenderer::Data* d = cr->data();
        if (d != wr.data_ptr) return false;
        if (d) {
            if (d->texture != wr.texture || d->alpha_texture != wr.alpha_texture) return false;
            if (check_tex_state) {
                if (wr.texture) {
                    if (wr.texture->is_destroyed()) return false;
                    if ((wr.flags & WR::kTexIs2D) &&
                        static_cast<const Texture2D*>(wr.texture)->texture_format != wr.tex_format) {
                        return false;
                    }
                }
                if (wr.alpha_texture && wr.alpha_texture->is_destroyed()) return false;
            }
            if (d->materials.size() != wr.mat_count) return false;
            if (wr.mat_count > 0 && d->materials[0] != wr.mat0) return false;
            if (wr.cold_idx < 0) {
                if (!d->pop_materials.empty() || !d->secondary_textures.empty()) return false;
            } else {
                const auto& cold = cache.cold_renderers[size_t(wr.cold_idx)];
                if (cr->has_rect_clipping() &&
                    (!rect_bits_equal(d->clip_rect, cold.clip_rect) ||
                     !vec2_bits_equal(d->clipping_softness, cold.clip_softness))) {
                    return false;
                }
                if (wr.mat_count > 1) {
                    for (size_t i = 1; i < d->materials.size(); ++i)
                        if (d->materials[i] != cold.extra_mats[i - 1]) return false;
                }
                if (d->pop_materials.size() != cold.pop_mats.size() ||
                    d->secondary_textures.size() != cold.sec_textures.size()) {
                    return false;
                }
                for (size_t i = 0; i < d->pop_materials.size(); ++i)
                    if (d->pop_materials[i] != cold.pop_mats[i]) return false;
                for (size_t i = 0; i < d->secondary_textures.size(); ++i) {
                    if (d->secondary_textures[i].texture != cold.sec_textures[i].texture ||
                        (d->secondary_textures[i].texture && d->secondary_textures[i].texture->is_destroyed()) ||
                        d->secondary_textures[i].name != cold.sec_textures[i].name) {
                        return false;
                    }
                }
            }
            if (d->mesh_version != wr.mesh_version) {
                if (cr->cull_transparent_mesh() && !cr->has_pop_instruction() && cr->mesh_all_alpha_zero &&
                    can_cull_zero_vertex_alpha(d->materials))
                    return false;
                if (!cr->has_pop_instruction() && cr->mesh_all_collapsed && !d->materials.empty() &&
                    !material_writes_depth_or_stencil(d->materials[0], false))
                    return false;
                if (wr.single_draw_idx >= 0) {
                    auto& cmd = cache.draws[size_t(wr.single_draw_idx)];
                    if (d->mesh_data.empty() || d->mesh_data.submeshes.size() != 1) {
                        return false;
                    }
                    const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
                    const size_t elem = sm.index32 ? 4u : 2u;
                    const bool vc_le = (d->mesh_data.vertex_count <= 65535);
                    if (sm.topology != 0 || sm.index_count == 0 || sm.data.size() < size_t(sm.index_count) * elem ||
                        sm.index32 != cmd.index32 || vc_le != ((wr.flags & WR::kSingleVcLe65535) != 0) ||
                        !valid_canvas_position_channel(d->mesh_data) ||
                        !layout_matches_canvas_mesh(d->mesh_data, cmd.layout)) {
                        return false;
                    }
                    if (wr.pop_draw_idx >= 0) {
                        auto& pop_cmd = cache.draws[size_t(wr.pop_draw_idx)];
                        if (sm.index32 != pop_cmd.index32 ||
                            !layout_matches_canvas_mesh(d->mesh_data, pop_cmd.layout)) {
                            return false;
                        }
                        pop_cmd.index_count = sm.index_count;
                        pop_cmd.single_gpu_synced = false;
                    }
                    wr.mesh_version = d->mesh_version;
                    cmd.index_count = sm.index_count;
                    cmd.single_gpu_synced = false;
                    mutated = true;
                    if (cache.has_reordered_draws) mutated_geom_crs.push_back(cr);
                } else if (wr.merged_draw_idx >= 0) {
                    auto& cmd = cache.draws[size_t(wr.merged_draw_idx)];
                    if (d->mesh_data.empty() || d->mesh_data.submeshes.size() != 1) {
                        return false;
                    }
                    const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
                    if (sm.topology != 0 || sm.index32 || sm.index_count == 0 ||
                        sm.data.size() < size_t(sm.index_count) * 2u || d->mesh_data.vertex_count <= 0 ||
                        !valid_canvas_position_channel(d->mesh_data) ||
                        !layout_matches_canvas_mesh(d->mesh_data, cmd.layout)) {
                        return false;
                    }
                    uint64_t total_vc = 0;
                    for (const auto& mi : cmd.merged_items) {
                        const CanvasRenderer::Data* md = (mi.cr && !mi.cr->is_destroyed()) ? mi.cr->data() : nullptr;
                        if (!md || md->mesh_data.empty() || md->mesh_data.vertex_count <= 0) return false;
                        total_vc += uint64_t(md->mesh_data.vertex_count);
                        if (total_vc > 65535u) return false;
                    }
                    wr.mesh_version = d->mesh_version;
                    cmd.merged_dirty = true;
                    mutated = true;
                    if (cache.has_reordered_draws) mutated_geom_crs.push_back(cr);
                } else {
                    return false;
                }
            }
        }
    }

    if (cache.has_reordered_draws && !mutated_geom_crs.empty()) {
        if (!verify_mutated_reorder_guards(cache, mutated_geom_crs)) return false;
    }

    const int32_t main_tex_prop = ui_props().main_tex;
    const int32_t stencil_op_prop = ui_props().stencil_op;
    for (auto& wm : cache.materials) {
        if (!wm.mat || wm.mat->is_destroyed() || wm.mat->shader != wm.shader ||
            wm.mat->keywords_version != wm.keywords_version || wm.mat->keywords.size() != wm.keywords_count) {
            return false;
        }
        const ShaderData* sd = (wm.shader && !wm.shader->is_destroyed()) ? wm.shader->data.get() : nullptr;
        if (sd != wm.shader_data) return false;
        if (wm.check_main_tex || wm.check_stencil_op || wm.check_depth_stencil_write || wm.check_vertex_offset) {
            const uint64_t pver = wm.mat->props.version();
            if (pver != wm.mat_props_ver) {
                if (wm.check_depth_stencil_write &&
                    material_writes_depth_or_stencil(wm.mat, false) != wm.writes_depth_or_stencil)
                    return false;
                if (wm.check_vertex_offset) {
                    float vx = 0.0f, vy = 0.0f;
                    material_vertex_offset(wm.mat, vx, vy);
                    if (!float_bits_equal(vx, wm.vertex_offset_x) || !float_bits_equal(vy, wm.vertex_offset_y))
                        return false;
                }
                if (wm.check_main_tex) {
                    Texture* mt = nullptr;
                    if (const PropValue* pv = wm.mat->props.find(main_tex_prop))
                        if (Texture* t = pv->texture(); t && !t->is_destroyed()) mt = t;
                    if (mt != wm.main_tex || texture_format_key(mt) != wm.main_tex_format) return false;
                }
                if (wm.check_stencil_op) {
                    const PropValue* pv = wm.mat->props.find(stencil_op_prop);
                    const float cur_st = pv ? pv->as_float() : 0.0f;
                    if (cur_st != wm.stencil_op) return false;
                }
                wm.mat_props_ver = pver;
            } else if (check_tex_state && wm.check_main_tex && wm.main_tex &&
                       (wm.main_tex->is_destroyed() || texture_format_key(wm.main_tex) != wm.main_tex_format)) {
                return false;
            }
        }
    }

    cache.ui_transform_gen = cur_ui_tgen;
    cache.canvas_transform_gen = cur_canvas_tgen;
    if (cache.owner) cache.owner->dirty_transform_count = 0;
    cache.tex_state_gen = cur_tex_gen;
    if (cache.owner) cache.renderer_gen = cache.owner->renderer_gen;
    if (mutated) {
        cache.build_serial = ++g_canvas_build_serial;
        if (out_mutated) *out_mutated = true;
    }
    return true;
}

void replay_cached_draw_list(std::vector<CanvasDrawCache::CachedDraw>& draws,
                             std::vector<CanvasDrawCache::SharedRawVB>* shared_raw_vbs,
                             std::vector<uint8_t>& mask_pushed,
                             RenderEnvKey& last_env_key, Matrix4& last_replay_c2w, bool& last_replay_c2w_valid,
                             const Matrix4& canvas_to_world) {
    static const std::vector<std::string> kClipRectKeyword = {"UNITY_UI_CLIP_RECT"};
    gfx::Device* dev = device();

    const RenderEnvDelta env_delta =
        check_and_update_render_env_key(last_env_key, last_replay_c2w, last_replay_c2w_valid, canvas_to_world);
    if (!env_delta.full_same) {
        if (env_delta.mvp_proj_same) {
            bool any_mvp_preserved = false;
            for (auto& d : draws) {
                if (!d.binding.valid || d.binding.reads_world_or_view) {
                    d.env_synced = false;
                } else if (d.env_synced) {
                    any_mvp_preserved = true;
                }
            }
            if (any_mvp_preserved) g_canvas_cache_stats.mvp_env_skips++;
        } else {
            for (auto& d : draws) d.env_synced = false;
        }
    }

    // Reuse storage sized when the cache was built, including large mask stacks.
    std::fill(mask_pushed.begin(), mask_pushed.end(), 0);
    if (shared_raw_vbs) {
        for (auto& vb : *shared_raw_vbs) vb.state = 0;
    }

    for (CanvasDrawCache::CachedDraw& cmd : draws) {
        if (cmd.is_mask_pop && cmd.mask_id >= 0 && uint32_t(cmd.mask_id) < mask_pushed.size() &&
            !mask_pushed[cmd.mask_id]) {
            continue;
        }
        if (!cmd.mat || cmd.mat->is_destroyed()) continue;
        const std::vector<std::string>* extra_kw = cmd.has_rect_clipping ? &kClipRectKeyword : nullptr;
        const bool binding_ready = cached_draw_binding_ready(cmd.binding, cmd.mat, extra_kw, false);
        if (!binding_ready) cmd.env_synced = false;
        const bool env_unchanged = (binding_ready && cmd.env_synced);
        bool used_main_sheet = false;
        PropertySheet* overrides = nullptr;
        auto ensure_overrides = [&]() -> PropertySheet* {
            if (!overrides) {
                const std::vector<CanvasRenderer::SecondaryTexture>* sec =
                    cmd.secondary_textures.empty() ? nullptr : &cmd.secondary_textures;
                overrides = prepare_ui_override_sheet(cmd.main_tex, cmd.alpha_tex, sec, cmd.has_rect_clipping,
                                                      cmd.clip_rect, cmd.clip_softness, cmd.is_alpha8, used_main_sheet);
            }
            return overrides;
        };

        if (cmd.kind == CanvasDrawCache::CachedDraw::Kind::SingleSubmesh) {
            bool drew = false;
            const CanvasRenderer* cr = cmd.single_cr;
            const CanvasRenderer::Data* d = cr ? cr->data() : nullptr;
            if (d && !d->mesh_data.empty()) {
                const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
                const int32_t vc = d->mesh_data.vertex_count;
                const uint16_t lay_ch_mask = packed_layout_channel_mask(cmd.layout);
                const CanvasRenderer::Data::GpuCache* gc = d->gpu_cache.get();
                auto gc_matches_state = [&](const CanvasRenderer::Data::GpuCache* g) -> bool {
                    return g && g->dev == dev && g->vb.valid() && g->ib.valid() && g->has_state &&
                           g->mesh_version == d->mesh_version && g->vb_vertex_count == uint32_t(vc) &&
                           g->vb_stride == cmd.layout.vertex_stride && g->vb_channel_mask == lay_ch_mask &&
                           g->to_canvas.bit_equals(cmd.single_to_canvas) &&
                           color_bits_equal(g->color, cr->color()) &&
                           float_bits_equal(g->eff_a, cmd.single_eff_a);
                };
                const bool gc_fast =
                    gc && gc->dev == dev && gc->vb.valid() && gc->ib.valid() && gc->mesh_version == d->mesh_version &&
                    gc->vb_stride == cmd.layout.vertex_stride && gc->vb_channel_mask == lay_ch_mask &&
                    (cmd.single_gpu_synced || gc_matches_state(gc));
                if (gc_fast) {
                    cmd.single_gpu_synced = true;
                    gfx::DrawCall call;
                    call.streams[0] = {geometry::buffer(gfx::BufferKind::Vertex, gc->vb.page), cmd.layout.vertex_stride,
                                       gc->vb.offset};
                    call.stream_count = 1;
                    call.attribs = cmd.layout.attribs;
                    call.attrib_count = cmd.layout.attrib_count;
                    call.index_buffer = geometry::buffer(gfx::BufferKind::Index, gc->ib.page);
                    call.index32 = sm.index32;
                    call.first_index = gc->ib.offset / (sm.index32 ? 4u : 2u);
                    call.index_count = sm.index_count;
                    call.topology = gfx::Topology::Triangles;
                    drew = submit_draw_call_cached(cmd.binding, cmd.mat, binding_ready ? nullptr : ensure_overrides(),
                                                   extra_kw, canvas_to_world, false, call, binding_ready,
                                                   env_unchanged);
                } else {
                    cmd.single_gpu_synced = false;
                    const CanvasMesh::Channel* pos_ch = valid_canvas_position_channel(d->mesh_data);
                    const CanvasMesh::Channel* ex_chs[Mesh::kChannels]{};
                    gather_canvas_extra_channels(d->mesh_data, cmd.layout.vs_channel_mask, ex_chs, nullptr,
                                                 cmd.layout.extra_count);
                    if (pos_ch) {
                        drew = draw_single_canvas_submesh_cached(cr, d, cmd.single_to_canvas, canvas_to_world,
                                                                 cmd.single_eff_a, cmd.mat,
                                                                 binding_ready ? nullptr : ensure_overrides(), extra_kw,
                                                                 cmd.layout, pos_ch, ex_chs, &cmd.binding, nullptr,
                                                                 binding_ready, env_unchanged, !cmd.is_mask_pop);
                        const CanvasRenderer::Data::GpuCache* gc2 = d->gpu_cache.get();
                        if (drew && gc_matches_state(gc2)) {
                            cmd.single_gpu_synced = true;
                        }
                    }
                }
            }
            if (drew) {
                cmd.env_synced = cmd.binding.valid;
                if (!cmd.is_mask_pop && cmd.mask_id >= 0 && uint32_t(cmd.mask_id) < mask_pushed.size()) {
                    mask_pushed[cmd.mask_id] = 1;
                }
            }
            if (used_main_sheet) overrides->set_texture(ui_props().main_tex, nullptr);
            continue;
        }

        gfx::Buffer* vb_buf = nullptr;
        gfx::Buffer* ib_buf = nullptr;
        uint32_t vb_off = 0, ib_off = 0;

        if (cmd.kind == CanvasDrawCache::CachedDraw::Kind::MergedBatch) {
            if (cmd.merged_dirty) {
                cmd.release_vb_ib();  // keep cmd.binding intact while repacking geometry
                cmd.merged_dirty = false;
                cmd.merged_stable_frames = 0;
            }
            if (cmd.vb.valid() && cmd.ib.valid()) {
                vb_buf = geometry::buffer(gfx::BufferKind::Vertex, cmd.vb.page);
                vb_off = cmd.vb.offset;
                ib_buf = geometry::buffer(gfx::BufferKind::Index, cmd.ib.page);
                ib_off = cmd.ib.offset;
            } else {
                static std::vector<uint8_t> scratch_verts;
                static std::vector<uint16_t> scratch_indices;
                if (pack_merged_batch_items(cmd, scratch_verts, scratch_indices)) {
                    cmd.index_count = uint32_t(scratch_indices.size());
                    const size_t vbytes = scratch_verts.size();
                    const size_t ibytes = scratch_indices.size() * 2u;
                    if (cmd.merged_stable_frames == 1 && !cmd.promote_tried) {
                        if (geometry::alloc(gfx::BufferKind::Index, scratch_indices.data(), ibytes, cmd.ib)) {
                            cmd.ib_bytes = uint32_t(ibytes);
                            if (geometry::alloc(gfx::BufferKind::Vertex, scratch_verts.data(), vbytes, cmd.vb)) {
                                cmd.vb_bytes = uint32_t(vbytes);
                                vb_buf = geometry::buffer(gfx::BufferKind::Vertex, cmd.vb.page);
                                vb_off = cmd.vb.offset;
                                ib_buf = geometry::buffer(gfx::BufferKind::Index, cmd.ib.page);
                                ib_off = cmd.ib.offset;
                            } else {
                                cmd.release_vb_ib();
                            }
                        }
                        cmd.promote_tried = true;
                    }
                    if (!vb_buf) {
                        if (!upload_transient_bytes(gfx::BufferKind::Vertex, scratch_verts.data(), vbytes, vb_buf,
                                                    vb_off) ||
                            !upload_transient_bytes(gfx::BufferKind::Index, scratch_indices.data(), ibytes, ib_buf,
                                                    ib_off)) {
                            vb_buf = nullptr;
                        }
                    }
                    cmd.merged_stable_frames++;
                }
            }
        } else {
            if (shared_raw_vbs && cmd.raw_vb_id >= 0 && size_t(cmd.raw_vb_id) < shared_raw_vbs->size() &&
                !cmd.cpu_indices.empty()) {
                auto& rvb = (*shared_raw_vbs)[size_t(cmd.raw_vb_id)];
                if (rvb.state == 0) {
                    const auto& verts = rvb.verts;
                    if (!verts.empty() &&
                        upload_transient_bytes(gfx::BufferKind::Vertex, verts.data(), verts.size(), rvb.buf, rvb.off)) {
                        rvb.state = 1;
                    } else {
                        rvb.state = 2;
                    }
                }
                if (rvb.state == 1) {
                    vb_buf = rvb.buf;
                    vb_off = rvb.off;
                    if (!upload_transient_bytes(gfx::BufferKind::Index, cmd.cpu_indices.data(),
                                                cmd.cpu_indices.size(), ib_buf, ib_off)) {
                        vb_buf = nullptr;
                    }
                }
            }
        }

        bool drew = false;
        if (vb_buf && ib_buf) {
            const uint32_t elem = cmd.index32 ? 4u : 2u;
            gfx::DrawCall call;
            call.streams[0] = {vb_buf, cmd.layout.vertex_stride, vb_off};
            call.stream_count = 1;
            call.attribs = cmd.layout.attribs;
            call.attrib_count = cmd.layout.attrib_count;
            call.index_buffer = ib_buf;
            call.index32 = cmd.index32;
            call.first_index = ib_off / elem;
            call.index_count = cmd.index_count;
            call.topology = cmd.topology;
            drew = submit_draw_call_cached(cmd.binding, cmd.mat, binding_ready ? nullptr : ensure_overrides(), extra_kw,
                                           canvas_to_world, false, call, binding_ready, env_unchanged);
        }
        if (drew) {
            cmd.env_synced = cmd.binding.valid;
            if (!cmd.is_mask_pop && cmd.mask_id >= 0 && uint32_t(cmd.mask_id) < mask_pushed.size()) {
                mask_pushed[cmd.mask_id] = 1;
            }
        }
        if (used_main_sheet) overrides->set_texture(ui_props().main_tex, nullptr);
        if (cmd.item_count > 1) {
            render_counters().batches++;
            render_counters().batched_draws += cmd.item_count;
        }
    }
}

void replay_canvas_cache(CanvasDrawCache& cache, const Matrix4& canvas_to_world) {
    cache.stable_frames++;
    if (cache.draws.empty()) {
        g_canvas_cache_stats.empty_fast_skips++;
        return;
    }
    replay_cached_draw_list(cache.draws, &cache.shared_raw_vbs, cache.mask_pushed, cache.last_env_key,
                            cache.last_replay_c2w, cache.last_replay_c2w_valid, canvas_to_world);
}

void flush_canvas_batch(CanvasBatch& batch, const Matrix4& canvas_to_world, CanvasDrawCache* cache,
                        bool* any_upload_failed = nullptr) {
    if (batch.item_count == 0 || !batch.mat || batch.mat->is_destroyed()) {
        batch.clear_data();
        return;
    }
    static const std::vector<std::string> kClipRectKeyword = {"UNITY_UI_CLIP_RECT"};
    const std::vector<std::string>* extra_kw = batch.has_rect_clipping ? &kClipRectKeyword : nullptr;
    bool used_main_sheet = false;
    PropertySheet* overrides =
        prepare_ui_override_sheet(batch.main_tex, batch.alpha_tex, nullptr, batch.has_rect_clipping, batch.clip_rect,
                                  batch.clip_softness, batch.is_alpha8, used_main_sheet);

    if (batch.pending.cr != nullptr) {
        const CanvasRenderer* cr = batch.pending.cr;
        const CanvasRenderer::Data* d = cr->data();
        if (d && !d->mesh_data.empty()) {
            const CanvasMesh::Channel* pos_ch = valid_canvas_position_channel(d->mesh_data);
            const CanvasMesh::Channel* ex_chs[Mesh::kChannels]{};
            gather_canvas_extra_channels(d->mesh_data, batch.layout.vs_channel_mask, ex_chs, nullptr,
                                         batch.layout.extra_count);
            if (pos_ch) {
                bool upload_failed = false;
                const bool drew = draw_single_canvas_submesh_cached(cr, d, batch.pending.to_canvas, canvas_to_world,
                                                                    batch.pending.eff_a, batch.mat, overrides, extra_kw,
                                                                    batch.layout, pos_ch, ex_chs, nullptr,
                                                                    &upload_failed);
                if (upload_failed) {
                    if (any_upload_failed) *any_upload_failed = true;
                    if (cache) cache->build_incomplete = true;
                } else if (cache && drew) {
                    CanvasDrawCache::CachedDraw cmd;
                    cmd.kind = CanvasDrawCache::CachedDraw::Kind::SingleSubmesh;
                    cmd.mat = batch.mat;
                    cmd.main_tex = batch.main_tex;
                    cmd.alpha_tex = batch.alpha_tex;
                    cmd.has_rect_clipping = batch.has_rect_clipping;
                    cmd.clip_rect = batch.clip_rect;
                    cmd.clip_softness = batch.clip_softness;
                    cmd.is_alpha8 = batch.is_alpha8;
                    cmd.layout = batch.layout;
                    cmd.index32 = d->mesh_data.submeshes[0].index32;
                    cmd.index_count = d->mesh_data.submeshes[0].index_count;
                    cmd.item_count = 1;
                    cmd.single_cr = cr;
                    cmd.single_to_canvas = batch.pending.to_canvas;
                    cmd.single_eff_a = batch.pending.eff_a;
                    cache->draws.push_back(std::move(cmd));
                }
            }
        }
        if (used_main_sheet) overrides->set_texture(ui_props().main_tex, nullptr);
        batch.clear_data();
        return;
    }

    if (batch.vertex_count == 0 || batch.indices.empty()) {
        if (used_main_sheet) overrides->set_texture(ui_props().main_tex, nullptr);
        batch.clear_data();
        return;
    }

    gfx::Buffer* vb = nullptr;
    gfx::Buffer* ib = nullptr;
    uint32_t vb_off = 0, ib_off = 0;
    const size_t ib_bytes = batch.indices.size() * 2;
    if (upload_transient_bytes(gfx::BufferKind::Vertex, batch.verts.data(), batch.verts.size(), vb, vb_off) &&
        upload_transient_bytes(gfx::BufferKind::Index, batch.indices.data(), ib_bytes, ib, ib_off)) {
        gfx::DrawCall call;
        call.streams[0] = {vb, batch.layout.vertex_stride, vb_off};
        call.stream_count = 1;
        call.attribs = batch.layout.attribs;
        call.attrib_count = batch.layout.attrib_count;
        call.index_buffer = ib;
        call.index32 = false;
        call.first_index = ib_off / 2;
        call.index_count = uint32_t(batch.indices.size());
        call.topology = gfx::Topology::Triangles;
        submit_draw_call(batch.mat, overrides, extra_kw, canvas_to_world, false, call);
        if (cache) {
            CanvasDrawCache::CachedDraw cmd;
            cmd.kind = CanvasDrawCache::CachedDraw::Kind::MergedBatch;
            cmd.mat = batch.mat;
            cmd.main_tex = batch.main_tex;
            cmd.alpha_tex = batch.alpha_tex;
            cmd.has_rect_clipping = batch.has_rect_clipping;
            cmd.clip_rect = batch.clip_rect;
            cmd.clip_softness = batch.clip_softness;
            cmd.is_alpha8 = batch.is_alpha8;
            cmd.layout = batch.layout;
            cmd.topology = gfx::Topology::Triangles;
            cmd.index32 = false;
            cmd.index_count = uint32_t(batch.indices.size());
            cmd.item_count = batch.item_count;
            cmd.merged_items = std::move(batch.items);
            cmd.merged_stable_frames = 1;  // frame 0 already drew this exact state; promote on next clean replay
            cache->draws.push_back(std::move(cmd));
        }
    } else {
        if (any_upload_failed) *any_upload_failed = true;
        if (cache) cache->build_incomplete = true;
    }
    if (used_main_sheet) overrides->set_texture(ui_props().main_tex, nullptr);
    if (batch.item_count > 1) {
        render_counters().batches++;
        render_counters().batched_draws += batch.item_count;
    }
    batch.clear_data();
}

// Returns true if at least one submesh reached the device. A UI.Mask's pop pass (stencil decrement) must run only
// when its push pass drew, or the stencil reference of every later masked draw is off by one.
bool draw_canvas_renderer(CanvasRenderer* cr, const Matrix4& to_canvas, const Matrix4& canvas_to_world,
                          float inherited_alpha, bool pop_pass, CanvasBatch* batch, CanvasDrawCache* cache,
                          size_t* own_draw_begin = nullptr, bool* any_upload_failed = nullptr) {
    if (!cr || cr->is_destroyed() || cr->cull()) return false;
    const CanvasRenderer::Data* d = cr->data();
    if (!d || d->mesh_data.empty()) return false;
    const auto& mats = pop_pass ? d->pop_materials : d->materials;
    if (mats.empty()) return false;

    const float eff_a = cr->color().a * inherited_alpha;
    if (!pop_pass && cr->cull_transparent_mesh()) {
        if (eff_a <= 0.0f) return false;
        if (!cr->has_pop_instruction() && cr->mesh_all_alpha_zero) {
            // Watch each material's shader and _StencilOp so an in-place material mutation
            // invalidates CanvasDrawCache and re-evaluates culling in both directions.
            if (cache) {
                for (Material* m : mats) record_watched_material(*cache, m, false, true);
            }
            if (can_cull_zero_vertex_alpha(mats)) return false;
        }
    }

    const CanvasMesh::Channel* pos_ch = valid_canvas_position_channel(d->mesh_data);
    if (!pos_ch) return false;
    const int32_t vc = d->mesh_data.vertex_count;

    const UIPropIds& up = ui_props();
    static const std::vector<std::string> kClipRectKeyword = {"UNITY_UI_CLIP_RECT"};
    const std::vector<std::string>* extra_kw = cr->has_rect_clipping() ? &kClipRectKeyword : nullptr;
    Texture* bound_main = (d->texture && !d->texture->is_destroyed()) ? d->texture : nullptr;
    Texture* bound_alpha = (d->alpha_texture && !d->alpha_texture->is_destroyed()) ? d->alpha_texture : nullptr;

    // Fast path: merge consecutive single-submesh triangle CanvasRenderers that share material/textures/clip/layout.
    if (batch && !pop_pass && !cr->has_pop_instruction() && d->secondary_textures.empty() &&
        d->mesh_data.submeshes.size() == 1) {
        const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[0];
        Material* mat = mats[0];
        if (cache && mat && !mat->is_destroyed()) record_watched_material(*cache, mat, bound_main == nullptr);
        const bool can_batch_mat =
            mat && !mat->is_destroyed() &&
            ((batch->vertex_count > 0 && batch->mat == mat && batch->has_rect_clipping == cr->has_rect_clipping()) ||
             material_allows_geometry_batching(mat, extra_kw, false));
        if (cr->mesh_all_collapsed && sm.topology == 0 && can_batch_mat) {
            if (cache) record_watched_material(*cache, mat, false, false, true);
            if (!material_writes_depth_or_stencil(mat, false)) return false;
        }
        if (sm.index_count > 0 && !sm.index32 && sm.topology == 0 && sm.data.size() >= size_t(sm.index_count) * 2 &&
            vc <= 65535 && can_batch_mat) {
            Texture* eff_tex = bound_main;
            if (!eff_tex) {
                if (const PropValue* pv = mat->props.find(up.main_tex))
                    if (Texture* t = pv->texture(); t && !t->is_destroyed()) eff_tex = t;
            }
            bool is_alpha8 = false;
            if (eff_tex && eff_tex->class_id == ClassID::Texture2D)
                is_alpha8 = (static_cast<Texture2D*>(eff_tex)->texture_format == fmt::tex::Alpha8);

            // Gather valid extra channels actually read by the vertex shader (excluding 0=pos, 3=color).
            const uint16_t vs_mask = material_vs_channel_mask(mat, extra_kw, false);
            const CanvasMesh::Channel* ex_chs[Mesh::kChannels];
            uint32_t ex_strides[Mesh::kChannels];
            const int ex_n =
                gather_canvas_extra_channels(d->mesh_data, vs_mask, ex_chs, ex_strides, Mesh::kChannels - 2);

            bool same = batch->vertex_count > 0 && batch->vertex_count + uint32_t(vc) <= 65535 &&
                        batch->mat == mat && batch->main_tex == bound_main && batch->alpha_tex == bound_alpha &&
                        batch->has_rect_clipping == cr->has_rect_clipping() && batch->is_alpha8 == is_alpha8 &&
                        batch->layout.vs_channel_mask == vs_mask && batch->layout.extra_count == ex_n;
            if (same && cr->has_rect_clipping()) {
                same = std::memcmp(&batch->clip_rect, &d->clip_rect, sizeof(Rect)) == 0 &&
                       std::memcmp(&batch->clip_softness, &d->clipping_softness, sizeof(Vector2)) == 0;
            }
            if (same) {
                for (int i = 0; i < ex_n; i++) {
                    if (batch->layout.extras[i].ch != ex_chs[i]->ch ||
                        batch->layout.extras[i].format != ex_chs[i]->format ||
                        batch->layout.extras[i].dim != ex_chs[i]->dim) {
                        same = false;
                        break;
                    }
                }
            }
            const bool want_unorm8 = canvas_item_allows_unorm8_color(d->mesh_data, cr->color(), eff_a);
            if (!same) {
                if (batch->vertex_count > 0) flush_canvas_batch(*batch, canvas_to_world, cache, any_upload_failed);
                batch->mat = mat;
                batch->main_tex = bound_main;
                batch->alpha_tex = bound_alpha;
                batch->has_rect_clipping = cr->has_rect_clipping();
                batch->clip_rect = d->clip_rect;
                batch->clip_softness = d->clipping_softness;
                batch->is_alpha8 = is_alpha8;
                batch->layout = build_canvas_layout(ex_chs, ex_strides, ex_n, vs_mask, want_unorm8);
                batch->pending = {cr, to_canvas, eff_a};
                batch->vertex_count = uint32_t(vc);
                batch->item_count = 1;
                return true;
            }
            if (batch->layout.color_unorm8 && !want_unorm8) {
                upgrade_canvas_batch_to_float32_color(*batch);
            }

            // Transitioning from 1 pending item to a merged 2+ item batch: materialize the 1st item first.
            if (batch->pending.cr != nullptr) {
                append_cr_to_interleaved_batch(*batch, batch->pending.cr, batch->pending.to_canvas,
                                               batch->pending.eff_a, 0);
                if (cache) batch->items.push_back({batch->pending.cr, batch->pending.to_canvas, batch->pending.eff_a});
                batch->pending.cr = nullptr;
            }
            append_cr_to_interleaved_batch(*batch, cr, to_canvas, eff_a, batch->vertex_count);
            if (cache) batch->items.push_back({cr, to_canvas, eff_a});
            batch->vertex_count += uint32_t(vc);
            batch->item_count++;
            return true;
        }
    }

    if (batch && batch->vertex_count > 0) flush_canvas_batch(*batch, canvas_to_world, cache, any_upload_failed);
    if (own_draw_begin && cache) *own_draw_begin = cache->draws.size();

    // Single-submesh triangle draws (e.g. non-batchable shaders, UI.Mask push/pop, secondary textures)
    // can also use the cached static GPU geometry path.
    if (d->mesh_data.submeshes.size() == 1 && d->mesh_data.submeshes[0].topology == 0 &&
        d->mesh_data.submeshes[0].index_count > 0 &&
        d->mesh_data.submeshes[0].data.size() >=
            size_t(d->mesh_data.submeshes[0].index_count) * (d->mesh_data.submeshes[0].index32 ? 4u : 2u)) {
        Material* mat = mats[0];
        if (!mat || mat->is_destroyed()) return false;
        if (cache) record_watched_material(*cache, mat, bound_main == nullptr);
        if (!pop_pass && !cr->has_pop_instruction() && cr->mesh_all_collapsed &&
            material_allows_geometry_batching(mat, extra_kw, false)) {
            if (cache) record_watched_material(*cache, mat, false, false, true);
            if (!material_writes_depth_or_stencil(mat, false)) return false;
        }
        const uint16_t vs_mask = material_vs_channel_mask(mat, extra_kw, false);
        const CanvasMesh::Channel* ex_chs[Mesh::kChannels]{};
        uint32_t ex_strides[Mesh::kChannels]{};
        const int ex_n = gather_canvas_extra_channels(d->mesh_data, vs_mask, ex_chs, ex_strides, Mesh::kChannels - 2);
        const CanvasInterleavedLayout lay = build_canvas_layout(
            ex_chs, ex_strides, ex_n, vs_mask, canvas_item_allows_unorm8_color(d->mesh_data, cr->color(), eff_a));
        Texture* eff_tex = bound_main;
        if (!eff_tex) {
            if (const PropValue* pv = mat->props.find(up.main_tex))
                if (Texture* t = pv->texture(); t && !t->is_destroyed()) eff_tex = t;
        }
        bool is_alpha8 = false;
        if (eff_tex && eff_tex->class_id == ClassID::Texture2D)
            is_alpha8 = (static_cast<Texture2D*>(eff_tex)->texture_format == fmt::tex::Alpha8);
        bool used_main_sheet = false;
        PropertySheet* overrides =
            prepare_ui_override_sheet(bound_main, bound_alpha, &d->secondary_textures, cr->has_rect_clipping(),
                                      d->clip_rect, d->clipping_softness, is_alpha8, used_main_sheet);
        bool upload_failed = false;
        const bool drew =
            draw_single_canvas_submesh_cached(cr, d, to_canvas, canvas_to_world, eff_a, mat, overrides, extra_kw, lay,
                                              pos_ch, ex_chs, nullptr, &upload_failed, false, false, !pop_pass);
        if (upload_failed) {
            if (any_upload_failed) *any_upload_failed = true;
            if (cache) cache->build_incomplete = true;
        } else if (cache && drew) {
            CanvasDrawCache::CachedDraw cmd;
            cmd.kind = CanvasDrawCache::CachedDraw::Kind::SingleSubmesh;
            cmd.mat = mat;
            cmd.main_tex = bound_main;
            cmd.alpha_tex = bound_alpha;
            cmd.secondary_textures = d->secondary_textures;
            cmd.has_rect_clipping = cr->has_rect_clipping();
            cmd.clip_rect = d->clip_rect;
            cmd.clip_softness = d->clipping_softness;
            cmd.is_alpha8 = is_alpha8;
            cmd.layout = lay;
            cmd.index32 = d->mesh_data.submeshes[0].index32;
            cmd.index_count = d->mesh_data.submeshes[0].index_count;
            cmd.item_count = 1;
            cmd.single_cr = cr;
            cmd.single_to_canvas = to_canvas;
            cmd.single_eff_a = eff_a;
            cache->draws.push_back(std::move(cmd));
        }
        if (used_main_sheet) overrides->set_texture(up.main_tex, nullptr);
        return drew;
    }

    // Multi-submesh / non-triangle fallback: gather all valid extra channels.
    const CanvasMesh::Channel* ex_chs[Mesh::kChannels]{};
    uint32_t ex_strides[Mesh::kChannels]{};
    const int ex_n = gather_canvas_extra_channels(d->mesh_data, 0xffffu, ex_chs, ex_strides, Mesh::kChannels - 2);
    const CanvasInterleavedLayout lay = build_canvas_layout(
        ex_chs, ex_strides, ex_n, 0xffffu, canvas_item_allows_unorm8_color(d->mesh_data, cr->color(), eff_a));

    static std::vector<uint8_t> single_vb;
    single_vb.resize(size_t(vc) * lay.vertex_stride);
    pack_canvas_interleaved(d->mesh_data, pos_ch, vc, to_canvas, cr->color(), eff_a, lay, ex_chs, single_vb.data());

    gfx::Buffer* vb_buf = nullptr;
    uint32_t vb_off = 0;
    if (!upload_transient_bytes(gfx::BufferKind::Vertex, single_vb.data(), single_vb.size(), vb_buf, vb_off)) {
        if (any_upload_failed) *any_upload_failed = true;
        if (cache) cache->build_incomplete = true;
        return false;
    }

    bool drew = false;
    int32_t raw_vb_id = -1;
    for (size_t s = 0; s < d->mesh_data.submeshes.size(); s++) {
        const CanvasMesh::SubMesh& sm = d->mesh_data.submeshes[s];
        if (sm.index_count == 0 || sm.data.size() < size_t(sm.index_count) * (sm.index32 ? 4u : 2u)) continue;
        Material* mat = mats[std::min(s, mats.size() - 1)];
        if (!mat || mat->is_destroyed()) continue;
        if (cache) record_watched_material(*cache, mat, bound_main == nullptr);

        Texture* eff_tex = bound_main;
        if (!eff_tex) {
            if (const PropValue* pv = mat->props.find(up.main_tex))
                if (Texture* t = pv->texture(); t && !t->is_destroyed()) eff_tex = t;
        }
        bool is_alpha8 = false;
        if (eff_tex && eff_tex->class_id == ClassID::Texture2D)
            is_alpha8 = (static_cast<Texture2D*>(eff_tex)->texture_format == fmt::tex::Alpha8);
        bool used_main_sheet = false;
        PropertySheet* overrides =
            prepare_ui_override_sheet(bound_main, bound_alpha, &d->secondary_textures, cr->has_rect_clipping(),
                                      d->clip_rect, d->clipping_softness, is_alpha8, used_main_sheet);

        const size_t elem = sm.index32 ? 4u : 2u;
        const size_t ib_bytes = size_t(sm.index_count) * elem;
        gfx::Topology topo = gfx::Topology::Triangles;
        switch (sm.topology) {
            case 3: topo = gfx::Topology::Lines; break;
            case 4: topo = gfx::Topology::LineStrip; break;
            case 5: topo = gfx::Topology::Points; break;
            default: topo = gfx::Topology::Triangles; break;
        }
        gfx::Buffer* ib_buf = nullptr;
        uint32_t ib_off = 0;
        if (upload_transient_bytes(gfx::BufferKind::Index, sm.data.data(), ib_bytes, ib_buf, ib_off)) {
            gfx::DrawCall call;
            call.streams[0] = {vb_buf, lay.vertex_stride, vb_off};
            call.stream_count = 1;
            call.attribs = lay.attribs;
            call.attrib_count = lay.attrib_count;
            call.index_buffer = ib_buf;
            call.index32 = sm.index32;
            call.first_index = uint32_t(ib_off / elem);
            call.index_count = sm.index_count;
            call.topology = topo;
            const bool sub_drew = submit_draw_call(mat, overrides, extra_kw, canvas_to_world, false, call);
            drew |= sub_drew;
            if (cache && sub_drew) {
                if (raw_vb_id < 0) {
                    raw_vb_id = int32_t(cache->shared_raw_vbs.size());
                    cache->shared_raw_vbs.push_back({single_vb});
                }
                CanvasDrawCache::CachedDraw cmd;
                cmd.kind = CanvasDrawCache::CachedDraw::Kind::RawTransient;
                cmd.mat = mat;
                cmd.main_tex = bound_main;
                cmd.alpha_tex = bound_alpha;
                cmd.secondary_textures = d->secondary_textures;
                cmd.has_rect_clipping = cr->has_rect_clipping();
                cmd.clip_rect = d->clip_rect;
                cmd.clip_softness = d->clipping_softness;
                cmd.is_alpha8 = is_alpha8;
                cmd.layout = lay;
                cmd.topology = topo;
                cmd.index32 = sm.index32;
                cmd.index_count = sm.index_count;
                cmd.item_count = 1;
                cmd.raw_vb_id = raw_vb_id;
                cmd.cpu_indices.assign(sm.data.data(), sm.data.data() + ib_bytes);
                cache->draws.push_back(std::move(cmd));
            }
        } else {
            if (any_upload_failed) *any_upload_failed = true;
            if (cache) cache->build_incomplete = true;
        }
        if (used_main_sheet) overrides->set_texture(up.main_tex, nullptr);
    }
    return drew;
}

struct WalkResult {
    bool needs_xform = false;
    bool needs_group = false;
};

WalkResult walk_canvas_node(GameObject* go, Canvas* drawing_canvas, const Matrix4& canvas_to_world,
                            const Matrix4& node_to_canvas, bool node_is_rt, const Rect& node_rect, float parent_alpha,
                            bool is_root_node, int32_t parent_xform_idx, int32_t& depth_counter, CanvasBatch& batch,
                            CanvasDrawCache* cache, bool* any_upload_failed = nullptr) {
    if (!go || go->is_destroyed() || !go->active_self()) return {};
    if (cache) go->mark_ui_observed();

    // Single-pass scan of go->components for nested Canvas, CanvasGroup, and CanvasRenderer.
    const size_t group_mark = cache ? cache->groups.size() : 0;
    float local_alpha = parent_alpha;
    CanvasRenderer* cr = nullptr;
    for (Component* c : go->components) {
        if (!c || c->is_destroyed()) continue;
        if (c->class_id == ClassID::Canvas) {
            if (!is_root_node) {
                auto* sub = static_cast<Canvas*>(c);
                if (cache) cache->sub_canvases.push_back({sub, sub->enabled, sub->override_sorting});
                // Disabled nested Canvas stops rendering its subtree; overrideSorting Canvas draws in its own batch.
                if (!sub->enabled || sub->override_sorting) {
                    if (!sub->enabled && sub->draw_cache && sub->draw_cache->valid && !sub->draw_cache->building) {
                        sub->draw_cache->clear();
                    }
                    if (cache) cache->groups.resize(group_mark);
                    return {};
                }
                // Parent canvas is now rendering this nested Canvas's subtree: clear any stale cache
                // left from an earlier overrideSorting=true period so its depths and GPU spans reset.
                if (sub->draw_cache && sub->draw_cache->valid) sub->draw_cache->clear();
            }
        } else if (c->class_id == ClassID::CanvasGroup) {
            auto* cg = static_cast<CanvasGroup*>(c);
            if (cache) cache->groups.push_back({cg, cg->alpha, cg->enabled, cg->ignore_parent_groups});
            if (cg->enabled) {
                if (cg->ignore_parent_groups) local_alpha = std::clamp(cg->alpha, 0.0f, 1.0f);
                else local_alpha *= std::clamp(cg->alpha, 0.0f, 1.0f);
            }
        } else if (c->class_id == ClassID::CanvasRenderer) {
            cr = static_cast<CanvasRenderer*>(c);
        }
    }

    Transform* t = go->transform();
    const size_t xform_mark = cache ? cache->transforms.size() : 0;
    int32_t my_xform_idx = parent_xform_idx;
    if (cache && t && !is_root_node) {
        my_xform_idx = int32_t(xform_mark);
        CanvasDrawCache::WatchedTransformHot wt;
        wt.t = t;
        wt.transform_version = t->transform_version;
        cache->transforms.push_back(wt);
        CanvasDrawCache::TransformNodeData nd;
        nd.child_count = uint32_t(t->children.size());
        nd.parent_idx = parent_xform_idx;
        nd.is_rect = (t->class_id == ClassID::RectTransform) ? 1u : 0u;
        pack_trs_bits(t, nd.trs_bits);
        if (nd.is_rect) pack_rt_bits(static_cast<const RectTransform*>(t), nd.rt_bits);
        nd.node_to_canvas = node_to_canvas;
        nd.node_rect = node_rect;
        cache->xform_nodes.push_back(nd);
    }

    WalkResult res{};
    bool pushed = false;
    int32_t mask_id = -1;
    if (cr && t) {
        const int32_t cr_depth = depth_counter++;
        cr->set_depth(cr_depth);
        // Classify renderers that cannot emit any draw so we avoid watching their Transform subtrees
        // and avoid chasing Texture/Material/Mesh state on every frame while still invalidating the
        // moment their skip condition stops holding (cull, data, mesh/material, CanvasGroup/color alpha).
        const CanvasRenderer::Data* d = cr->data();
        bool fast_skipped = false;
        if (cr->cull()) {
            if (cache) {
                cache->skipped_renderers.push_back(
                    {cr, nullptr, 0, 0, cr_depth, CanvasDrawCache::SkippedRenderer::Reason::Culled});
                g_canvas_cache_stats.skipped_renderers_watched++;
            }
            fast_skipped = true;
        } else if (!d) {
            if (cache) {
                cache->skipped_renderers.push_back(
                    {cr, nullptr, 0, 0, cr_depth, CanvasDrawCache::SkippedRenderer::Reason::NoData});
                g_canvas_cache_stats.skipped_renderers_watched++;
            }
            fast_skipped = true;
        } else if (d->mesh_data.empty() || d->materials.empty()) {
            if (cache) {
                cache->skipped_renderers.push_back(
                    {cr, d, d->mesh_version, uint32_t(d->materials.size()), cr_depth,
                     CanvasDrawCache::SkippedRenderer::Reason::EmptyMeshOrMat});
                g_canvas_cache_stats.skipped_renderers_watched++;
            }
            fast_skipped = true;
        } else if (cr->cull_transparent_mesh() && local_alpha <= 0.0f && (cr->color().a * local_alpha <= 0.0f)) {
            res.needs_group = true;
            if (cache) {
                cache->skipped_renderers.push_back(
                    {cr, nullptr, 0, 0, cr_depth, CanvasDrawCache::SkippedRenderer::Reason::ParentAlphaZero});
                g_canvas_cache_stats.skipped_renderers_watched++;
            }
            fast_skipped = true;
        } else if (cr->cull_transparent_mesh() && cr->color().a <= 0.0f && (cr->color().a * local_alpha <= 0.0f)) {
            res.needs_group = true;
            if (cache) {
                cache->skipped_renderers.push_back(
                    {cr, nullptr, 0, 0, cr_depth, CanvasDrawCache::SkippedRenderer::Reason::SelfAlphaZero});
                g_canvas_cache_stats.skipped_renderers_watched++;
            }
            fast_skipped = true;
        }

        if (!fast_skipped) {
            res.needs_group = true;
            size_t wr_idx = SIZE_MAX;
            if (cache) wr_idx = record_watched_renderer(*cache, cr, local_alpha, cr_depth);
            size_t push_draw_begin = cache ? cache->draws.size() : 0;
            pushed = draw_canvas_renderer(cr, node_to_canvas, canvas_to_world, local_alpha, false, &batch, cache,
                                          cache ? &push_draw_begin : nullptr, any_upload_failed);
            if (pushed) res.needs_xform = true;
            if (cache && pushed && wr_idx != SIZE_MAX) {
                cache->renderers[wr_idx].flags |= CanvasDrawCache::WatchedRenderer::kEmittedDraw;
            }
            if (cache && pushed && cr->has_pop_instruction() && cr->data() && !cr->data()->pop_materials.empty() &&
                cache->draws.size() > push_draw_begin) {
                mask_id = int32_t(cache->mask_pushed.size());
                cache->mask_pushed.push_back(0);
                for (size_t i = push_draw_begin; i < cache->draws.size(); ++i) {
                    cache->draws[i].mask_id = mask_id;
                    cache->draws[i].is_mask_pop = false;
                }
            }
        }
    }

    if (t) {
        for (Transform* ch : t->children) {
            if (!ch || ch->is_destroyed() || !ch->game_object) continue;
            if (!ch->game_object->active_self()) {
                // Observe inactive direct children so activating one invalidates this canvas cache.
                if (cache) ch->game_object->mark_ui_observed();
                continue;
            }
            bool child_is_rt = false;
            Rect child_rect{0.0f, 0.0f, 0.0f, 0.0f};
            const Vector3 child_lp = child_local_pos_and_rect(ch, node_is_rt, node_rect, child_is_rt, child_rect);
            const Matrix4 child_to_canvas =
                compose_local_affine_with_pos(node_to_canvas, child_lp, ch->local_rotation, ch->local_scale);
            const WalkResult child_res =
                walk_canvas_node(ch->game_object, drawing_canvas, canvas_to_world, child_to_canvas, child_is_rt,
                                 child_rect, local_alpha, false, my_xform_idx, depth_counter, batch, cache,
                                 any_upload_failed);
            res.needs_xform |= child_res.needs_xform;
            res.needs_group |= child_res.needs_group;
        }
    }

    // Pop instruction (UnityEngine.UI.Mask clears stencil after drawing masked children), only if the push drew:
    // a culled Mask graphic (cullTransparentMesh with alpha 0, a destroyed material) never incremented the stencil.
    if (pushed && cr->has_pop_instruction() && cr->data() && !cr->data()->pop_materials.empty()) {
        size_t pop_draw_begin = cache ? cache->draws.size() : 0;
        draw_canvas_renderer(cr, node_to_canvas, canvas_to_world, local_alpha, true, &batch, cache,
                             cache ? &pop_draw_begin : nullptr, any_upload_failed);
        if (cache && mask_id >= 0) {
            for (size_t i = pop_draw_begin; i < cache->draws.size(); ++i) {
                cache->draws[i].mask_id = mask_id;
                cache->draws[i].is_mask_pop = true;
            }
        }
    }

    // Prune watched transforms on active branches with no drawing CanvasRenderer descendants, and prune
    // CanvasGroups on branches with no alpha-sensitive CanvasRenderer descendants. Structural hooks
    // (kObserverUi) and SkippedRenderer entries still invalidate on any activation, enable, or alpha change.
    if (cache) {
        if (!res.needs_xform) {
            cache->transforms.resize(xform_mark);
            cache->xform_nodes.resize(xform_mark);
        } else if (t && !is_root_node) {
            cache->xform_nodes[xform_mark].subtree_end = uint32_t(cache->transforms.size());
        }
        if (!res.needs_group) {
            cache->groups.resize(group_mark);
        }
    }
    return res;
}

// --- Serialized factories & component makers -----------------------------------------------

struct CanvasData {
    u::PPtr game_object;
    uint8_t enabled = 1;
    int32_t render_mode = 0;
    u::PPtr camera;
    float plane_distance = 100.0f;
    bool pixel_perfect = false;
    bool receives_events = true;
    bool override_sorting = false;
    bool override_pixel_perfect = false;
    float sorting_bucket_size = 0.1f;
    bool vertex_color_gamma = false;
    int32_t additional_channels = 0;
    int32_t update_rt_standalone = 0;
    int32_t sorting_layer_id = 0;
    int16_t sorting_order = 0;
    int8_t target_display = 0;
};
const ser::Field kCanvasFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasData, game_object)), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::U8, static_cast<uint32_t>(offsetof(CanvasData, enabled)), nullptr, nullptr, true},
    {"m_RenderMode", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, render_mode)), nullptr, nullptr, true},
    {"m_Camera", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasData, camera)), &u::PPtr::kFields, nullptr, true},
    {"m_PlaneDistance", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(CanvasData, plane_distance)), nullptr, nullptr, true},
    {"m_PixelPerfect", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, pixel_perfect)), nullptr, nullptr, true},
    {"m_ReceivesEvents", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, receives_events)), nullptr, nullptr, true},
    {"m_OverrideSorting", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, override_sorting)), nullptr, nullptr, true},
    {"m_OverridePixelPerfect", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, override_pixel_perfect)), nullptr, nullptr, true},
    {"m_SortingBucketNormalizedSize", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(CanvasData, sorting_bucket_size)), nullptr, nullptr, true},
    {"m_VertexColorAlwaysGammaSpace", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasData, vertex_color_gamma)), nullptr, nullptr, true},
    {"m_AdditionalShaderChannelsFlag", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, additional_channels)), nullptr, nullptr, true},
    {"m_UpdateRectTransformForStandalone", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, update_rt_standalone)), nullptr, nullptr, true},
    {"m_SortingLayerID", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(CanvasData, sorting_layer_id)), nullptr, nullptr, true},
    {"m_SortingOrder", ser::FieldKind::I16, static_cast<uint32_t>(offsetof(CanvasData, sorting_order)), nullptr, nullptr, true},
    {"m_TargetDisplay", ser::FieldKind::I8, static_cast<uint32_t>(offsetof(CanvasData, target_display)), nullptr, nullptr, true},
};
const ser::FieldTable kCanvasTable = {"Canvas", kCanvasFields, sizeof(kCanvasFields) / sizeof(kCanvasFields[0])};

Object* load_canvas(ser::ObjectHandle h) {
    CanvasData d;
    if (!assets::db().load_into(h, kCanvasTable, &d)) return nullptr;
    auto* c = new Canvas();
    c->managed_class = render_classes().canvas;
    c->enabled = d.enabled != 0;
    c->render_mode = d.render_mode;
    c->plane_distance = d.plane_distance;
    c->pixel_perfect = d.pixel_perfect;
    c->receives_events = d.receives_events;
    c->override_sorting = d.override_sorting;
    c->override_pixel_perfect = d.override_pixel_perfect;
    c->normalized_sorting_grid_size = d.sorting_bucket_size;
    c->vertex_color_always_gamma_space = d.vertex_color_gamma;
    c->additional_shader_channels = d.additional_channels;
    c->update_rect_transform_for_standalone = d.update_rt_standalone;
    c->sorting_layer_id = d.sorting_layer_id;
    c->sorting_order = d.sorting_order;
    c->target_display = d.target_display;
    assets::adopt(h, c);
    c->world_camera = fast_object_cast<Camera>(assets::load(h.file, d.camera));
    assets::attach_game_object(h, d.game_object);
    return c;
}

struct CanvasGroupData {
    u::PPtr game_object;
    uint8_t enabled = 1;
    float alpha = 1.0f;
    bool interactable = true;
    bool blocks_raycasts = true;
    bool ignore_parent_groups = false;
};
const ser::Field kCanvasGroupFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasGroupData, game_object)), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::U8, static_cast<uint32_t>(offsetof(CanvasGroupData, enabled)), nullptr, nullptr, true},
    {"m_Alpha", ser::FieldKind::F32, static_cast<uint32_t>(offsetof(CanvasGroupData, alpha)), nullptr, nullptr, true},
    {"m_Interactable", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasGroupData, interactable)), nullptr, nullptr, true},
    {"m_BlocksRaycasts", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasGroupData, blocks_raycasts)), nullptr, nullptr, true},
    {"m_IgnoreParentGroups", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(CanvasGroupData, ignore_parent_groups)), nullptr, nullptr, true},
};
const ser::FieldTable kCanvasGroupTable = {"CanvasGroup", kCanvasGroupFields,
                                           sizeof(kCanvasGroupFields) / sizeof(kCanvasGroupFields[0])};

Object* load_canvas_group(ser::ObjectHandle h) {
    CanvasGroupData d;
    if (!assets::db().load_into(h, kCanvasGroupTable, &d)) return nullptr;
    auto* cg = new CanvasGroup();
    cg->managed_class = render_classes().canvas_group;
    cg->enabled = d.enabled != 0;
    cg->alpha = d.alpha;
    cg->interactable = d.interactable;
    cg->blocks_raycasts = d.blocks_raycasts;
    cg->ignore_parent_groups = d.ignore_parent_groups;
    assets::adopt(h, cg);
    assets::attach_game_object(h, d.game_object);
    return cg;
}

struct CanvasRendererData {
    u::PPtr game_object;
    bool cull_transparent_mesh = true;
};
const ser::Field kCanvasRendererFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(CanvasRendererData, game_object)),
     &u::PPtr::kFields},
    {"m_CullTransparentMesh", ser::FieldKind::Bool,
     static_cast<uint32_t>(offsetof(CanvasRendererData, cull_transparent_mesh)), nullptr, nullptr, true},
};
const ser::FieldTable kCanvasRendererTable = {"CanvasRenderer", kCanvasRendererFields,
                                              sizeof(kCanvasRendererFields) / sizeof(kCanvasRendererFields[0])};

Object* load_canvas_renderer(ser::ObjectHandle h) {
    CanvasRendererData d;
    if (!assets::db().load_into(h, kCanvasRendererTable, &d)) return nullptr;
    auto* cr = new CanvasRenderer();
    cr->managed_class = render_classes().canvas_renderer;
    cr->set_cull_transparent_mesh(d.cull_transparent_mesh);
    assets::adopt(h, cr);
    assets::attach_game_object(h, d.game_object);
    return cr;
}

Component* make_canvas() {
    auto* c = new Canvas();
    c->render_mode = 2;  // Unity defaults newly added Canvas components to RenderMode.WorldSpace.
    return c;
}
Component* clone_canvas(const Component* src) {
    auto* s = static_cast<const Canvas*>(src);
    auto* d = new Canvas();
    d->enabled = s->enabled;
    d->render_mode = s->render_mode;
    d->world_camera = s->world_camera;
    d->plane_distance = s->plane_distance;
    d->pixel_perfect = s->pixel_perfect;
    d->receives_events = s->receives_events;
    d->override_sorting = s->override_sorting;
    d->override_pixel_perfect = s->override_pixel_perfect;
    d->normalized_sorting_grid_size = s->normalized_sorting_grid_size;
    d->vertex_color_always_gamma_space = s->vertex_color_always_gamma_space;
    d->additional_shader_channels = s->additional_shader_channels;
    d->update_rect_transform_for_standalone = s->update_rect_transform_for_standalone;
    d->sorting_layer_id = s->sorting_layer_id;
    d->sorting_order = s->sorting_order;
    d->target_display = s->target_display;
    d->scale_factor = s->scale_factor;
    d->reference_pixels_per_unit = s->reference_pixels_per_unit;
    return d;
}

Component* make_canvas_group() { return new CanvasGroup(); }
Component* clone_canvas_group(const Component* src) {
    auto* s = static_cast<const CanvasGroup*>(src);
    auto* d = new CanvasGroup();
    d->enabled = s->enabled;
    d->alpha = s->alpha;
    d->interactable = s->interactable;
    d->blocks_raycasts = s->blocks_raycasts;
    d->ignore_parent_groups = s->ignore_parent_groups;
    return d;
}

Component* make_canvas_renderer() { return new CanvasRenderer(); }
Component* clone_canvas_renderer(const Component* src) {
    auto* s = static_cast<const CanvasRenderer*>(src);
    auto* d = new CanvasRenderer();
    d->set_cull_transparent_mesh(s->cull_transparent_mesh());
    return d;
}

const bool g_ui_registered =
    (assets::register_factory(ClassID::Canvas, load_canvas),
     assets::register_factory(ClassID::CanvasGroup, load_canvas_group),
     assets::register_factory(ClassID::CanvasRenderer, load_canvas_renderer),
     player::register_component_maker("UnityEngine.Canvas", make_canvas, clone_canvas),
     player::register_component_maker("UnityEngine.CanvasGroup", make_canvas_group, clone_canvas_group),
     player::register_component_maker("UnityEngine.CanvasRenderer", make_canvas_renderer, clone_canvas_renderer),
     true);

}  // namespace

// --- Canvas --------------------------------------------------------------------------------

Canvas::Canvas() : Behaviour(ClassID::Canvas, DeferRegister{}) {
    ensure_canvas_hooks();
    register_object();
}

void reset_canvas_enable_order(Canvas* c) {
    if (c) c->enable_order = 0;
}

bool sync_canvas_enable_order(Canvas* c) {
    if (!c) return false;
    const bool was_active = (c->active_slot >= 0);
    const bool active = live_active_canvas(c);
    if (was_active != active) g_canvas_enable_gen.fetch_add(1, std::memory_order_relaxed);
    g_active_canvases.sync(c, active);
    if (active) {
        if (c->enable_order == 0)
            c->enable_order = g_canvas_enable_seq.fetch_add(1, std::memory_order_relaxed) + 1;
        return true;
    }
    c->enable_order = 0;
    c->pp_watching = false;
    c->pp_last_sync_transform_gen = 0;
    if (c->draw_cache && c->draw_cache->valid) c->draw_cache->clear();
    return false;
}

void Canvas::on_retire() {
    g_canvas_enable_gen.fetch_add(1, std::memory_order_relaxed);
    g_active_canvases.remove(this);
    clear_overlay_composite_caches_for_canvas(this);
    draw_cache.reset();
    pp_watching = false;
    pp_last_sync_transform_gen = 0;
    world_camera = nullptr;
    driven_rt = nullptr;
    driven_parent = nullptr;
    driven_cam = nullptr;
    driven_parent_depth = -1;
    driven_cam_depth = -1;
    driven_valid = false;
    dirty_transform_count = 0;
    cached_root_ = nullptr;
    enable_order = 0;
    notify_ui_structure_changed();
    Behaviour::on_retire();  // unlinks from game_object->components
}

Canvas::~Canvas() {
    begin_destroy();
    g_active_canvases.remove(this);
    clear_overlay_composite_caches_for_canvas(this);
    draw_cache.reset();
    if (!retired_) world_camera = nullptr;
}

Camera* Canvas::live_world_camera() const {
    return (world_camera && !world_camera->is_destroyed()) ? world_camera : nullptr;
}

bool Canvas::has_ancestor_canvas() const {
    if (!game_object || game_object->is_destroyed()) return false;
    Transform* t = game_object->transform();
    if (!t || !t->parent) return false;
    for (Transform* p = t->parent; p && !p->is_destroyed(); p = p->parent) {
        if (!p->game_object || p->game_object->is_destroyed()) continue;
        for (Component* c : p->game_object->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas) return true;
        }
    }
    return false;
}

Canvas* Canvas::root_canvas() const {
    if (!enabled || !game_object || game_object->is_destroyed() || !game_object->active_in_hierarchy()) {
        return const_cast<Canvas*>(this);
    }
    const Canvas* best = this;
    Transform* t = game_object->transform();
    if (!t || !t->parent) return const_cast<Canvas*>(best);
    const uint64_t rgen = transform_reparent_generation();
    const uint64_t cgen = class_generation(ClassID::Canvas);
    const uint64_t gy = cull_retire_epoch();
    const uint64_t egen = g_canvas_enable_gen.load(std::memory_order_relaxed);
    if (cached_root_ && cached_root_reparent_gen_ == rgen && cached_root_canvas_gen_ == cgen &&
        cached_root_gy_epoch_ == gy && cached_root_enable_gen_ == egen && !cached_root_->is_destroyed()) {
        return cached_root_;
    }
    for (Transform* p = t->parent; p && !p->is_destroyed(); p = p->parent) {
        if (!p->game_object || p->game_object->is_destroyed()) continue;
        bool stop = false;
        for (Component* c : p->game_object->components) {
            if (c && !c->is_destroyed() && c->class_id == ClassID::Canvas) {
                best = static_cast<const Canvas*>(c);
                // In Unity, a disabled Canvas detaches from its own parent Canvas (OnDisable), so children
                // below it stop climbing at that disabled Canvas.
                if (!best->enabled) stop = true;
                break;
            }
        }
        if (stop) break;
    }
    cached_root_ = const_cast<Canvas*>(best);
    cached_root_->mark_cull_bound();
    cached_root_reparent_gen_ = rgen;
    cached_root_canvas_gen_ = cgen;
    cached_root_gy_epoch_ = gy;
    cached_root_enable_gen_ = egen;
    return cached_root_;
}

Rect Canvas::pixel_rect() const {
    const Canvas* root = root_canvas();
    if (root->render_mode == 1) {
        if (Camera* cam = root->live_world_camera()) return camera_pixel_rect(cam);
    }
    int w = player::state.screen_width, h = player::state.screen_height;
    if (gfx::Device* dev = gfx::existing_device()) dev->backbuffer_size(w, h);
    return {0.0f, 0.0f, float(w), float(h)};
}

Vector2 Canvas::rendering_display_size() const {
    if (effective_render_mode() == 2 && game_object && !game_object->is_destroyed()) {
        Transform* t = game_object->transform();
        if (t && t->class_id == ClassID::RectTransform) {
            const Rect r = static_cast<const RectTransform*>(t)->rect();
            return {r.width, r.height};
        }
    }
    Rect r = pixel_rect();
    return {r.width, r.height};
}

int32_t Canvas::effective_sorting_layer_id() const {
    if (override_sorting || is_root_canvas()) return sorting_layer_id;
    return root_canvas()->sorting_layer_id;
}

int32_t Canvas::effective_sorting_order() const {
    if (override_sorting || is_root_canvas()) return sorting_order;
    return root_canvas()->sorting_order;
}

namespace {

void update_canvas_rect_transform(Canvas* c, bool notify_dimensions_change, const Rect* cached_screen_rect,
                                  bool* out_notified = nullptr, bool* out_rt_moved = nullptr) {
    if (c->render_mode == 2 || !c->game_object || c->game_object->is_destroyed()) return;
    Transform* t = c->game_object->transform();
    auto* rt = (t && t->class_id == ClassID::RectTransform) ? static_cast<RectTransform*>(t) : nullptr;
    if (!rt) return;

    const float sf = c->scale_factor > 1e-4f ? c->scale_factor : 1e-4f;
    Camera* cam = (c->render_mode == 1) ? c->live_world_camera() : nullptr;
    Rect pr;
    if (cam) {
        pr = camera_pixel_rect(cam);
    } else if (cached_screen_rect) {
        pr = *cached_screen_rect;
    } else {
        int bw = player::state.screen_width, bh = player::state.screen_height;
        if (gfx::Device* dev = gfx::existing_device()) dev->backbuffer_size(bw, bh);
        pr = {0.0f, 0.0f, float(bw), float(bh)};
    }
    if (pr.width <= 0.0f || pr.height <= 0.0f) {
        c->driven_valid = false;
        return;
    }

    // Fast no-op skip: prepare_canvases() drives root canvases and >98% of calls see identical
    // inputs, RectTransform state, and ancestor/camera transforms. Scoped canvas_drive_generation()
    // ignores unrelated world/child Transform movement so Pass 1 skips in O(1) without chain walks.
    const uint64_t cur_drive_gen = canvas_drive_generation();
    const uint64_t cur_reparent_gen = transform_reparent_generation();
    const float cam_lens = cam ? (cam->orthographic ? cam->orthographic_size : cam->field_of_view) : 0.0f;
    if (c->driven_valid && c->driven_rt == rt && c->driven_parent == rt->parent && c->driven_cam == cam &&
        c->driven_sf == sf && c->driven_pr.x == pr.x && c->driven_pr.y == pr.y && c->driven_pr.width == pr.width &&
        c->driven_pr.height == pr.height &&
        (!cam || (c->driven_plane_distance == c->plane_distance && c->driven_cam_ortho == cam->orthographic &&
                  c->driven_cam_lens == cam_lens))) {
        if (c->driven_drive_gen == cur_drive_gen && c->driven_reparent_gen == cur_reparent_gen) {
            g_canvas_cache_stats.rect_drive_fast_skips++;
            return;
        }
        auto chain_unchanged = [](Transform* start, const Canvas::DrivenAncestor* chain, int8_t depth) -> bool {
            if (depth < 0) return false;
            Transform* p = start;
            for (int8_t i = 0; i < depth; ++i) {
                if (!p || p != chain[i].t || p->is_destroyed() || p->transform_version != chain[i].transform_version)
                    return false;
                p = p->parent;
            }
            return p == nullptr;
        };
        if (rt->transform_version == c->driven_rt_ver &&
            (!rt->parent || chain_unchanged(rt->parent, c->driven_parent_chain, c->driven_parent_depth)) &&
            (!cam || chain_unchanged(cam->game_object ? cam->game_object->transform() : nullptr, c->driven_cam_chain,
                                     c->driven_cam_depth))) {
            c->driven_drive_gen = cur_drive_gen;
            c->driven_reparent_gen = cur_reparent_gen;
            g_canvas_cache_stats.rect_drive_fast_skips++;
            return;
        }
    }

    const float w = pr.width / sf;
    const float h = pr.height / sf;

    const Rect before_rect = rt->rect();
    const Vector2 prev_anchor_min = rt->anchor_min;
    const Vector2 prev_anchor_max = rt->anchor_max;
    const Vector2 prev_pivot = rt->pivot;
    const Vector2 prev_size_delta = rt->size_delta;
    const Vector3 prev_local_pos = rt->local_position;
    const Vector2 prev_anchored_pos = rt->anchored_position;
    const Quaternion prev_local_rot = rt->local_rotation;
    const Vector3 prev_local_scale = rt->local_scale;

    rt->anchor_min = {0.0f, 0.0f};
    rt->anchor_max = {0.0f, 0.0f};
    rt->pivot = {0.5f, 0.5f};
    rt->size_delta = {w, h};
    if (rt->anchor_min.x != prev_anchor_min.x || rt->anchor_min.y != prev_anchor_min.y ||
        rt->anchor_max.x != prev_anchor_max.x || rt->anchor_max.y != prev_anchor_max.y ||
        rt->pivot.x != prev_pivot.x || rt->pivot.y != prev_pivot.y ||
        rt->size_delta.x != prev_size_delta.x || rt->size_delta.y != prev_size_delta.y) {
        rt->mark_world_pose_dirty();
    }

    if (cam) {
        float frustum_h = cam->orthographic
                              ? (2.0f * cam->orthographic_size)
                              : (2.0f * c->plane_distance *
                                 detmath::tan(cam->field_of_view * 0.5f * 3.14159265358979f / 180.0f));
        float world_scale = h > 1e-5f ? (frustum_h / h) : 1.0f;
        Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr;
        Vector3 cam_pos = ct ? ct->position() : Vector3{0, 0, 0};
        Quaternion cam_rot = ct ? ct->rotation() : Quaternion{0, 0, 0, 1};
        Vector3 fwd = rotate(cam_rot, Vector3{0, 0, 1});
        // A camera inside the canvas's own hierarchy moves with the canvas: placing the canvas in front of it again
        // every frame would push both away each frame (and a camera that follows a target under the canvas with
        // damping, as Cinemachine does, into growing oscillation). The canvas stays where it is, sized for the camera.
        bool camera_inside = false;
        for (Transform* p = ct; p && !camera_inside; p = p->parent) camera_inside = p == rt;
        if (!camera_inside) {
            const Vector3 pos{cam_pos.x + fwd.x * c->plane_distance, cam_pos.y + fwd.y * c->plane_distance,
                              cam_pos.z + fwd.z * c->plane_distance};
            if (!rt->parent) {
                rt->local_position = pos;
                rt->anchored_position = {pos.x, pos.y};
                rt->local_rotation = cam_rot;
            } else {
                rt->set_position(pos);
                rt->set_rotation(cam_rot);
            }
        }
        Vector3 ps = rt->parent ? rt->parent->lossy_scale() : Vector3{1, 1, 1};
        rt->local_scale = {ps.x != 0.0f ? world_scale / ps.x : world_scale,
                           ps.y != 0.0f ? world_scale / ps.y : world_scale,
                           ps.z != 0.0f ? world_scale / ps.z : world_scale};
    } else {
        const Vector3 pos{pr.x + pr.width * 0.5f, pr.y + pr.height * 0.5f, 0.0f};
        if (!rt->parent) {
            rt->local_position = pos;
            rt->anchored_position = {pos.x, pos.y};
            rt->local_rotation = {0, 0, 0, 1};
            rt->local_scale = {sf, sf, sf};
        } else {
            rt->set_position(pos);
            rt->set_rotation({0, 0, 0, 1});
            Vector3 ps = rt->parent->lossy_scale();
            rt->local_scale = {ps.x != 0.0f ? sf / ps.x : sf, ps.y != 0.0f ? sf / ps.y : sf,
                               ps.z != 0.0f ? sf / ps.z : sf};
        }
    }

    if (rt->anchor_min.x != prev_anchor_min.x || rt->anchor_min.y != prev_anchor_min.y ||
        rt->anchor_max.x != prev_anchor_max.x || rt->anchor_max.y != prev_anchor_max.y ||
        rt->pivot.x != prev_pivot.x || rt->pivot.y != prev_pivot.y ||
        rt->size_delta.x != prev_size_delta.x || rt->size_delta.y != prev_size_delta.y ||
        rt->local_position.x != prev_local_pos.x || rt->local_position.y != prev_local_pos.y ||
        rt->local_position.z != prev_local_pos.z || rt->anchored_position.x != prev_anchored_pos.x ||
        rt->anchored_position.y != prev_anchored_pos.y || rt->local_rotation.x != prev_local_rot.x ||
        rt->local_rotation.y != prev_local_rot.y || rt->local_rotation.z != prev_local_rot.z ||
        rt->local_rotation.w != prev_local_rot.w || rt->local_scale.x != prev_local_scale.x ||
        rt->local_scale.y != prev_local_scale.y || rt->local_scale.z != prev_local_scale.z) {
        rt->mark_transform_changed();
        if (out_rt_moved) *out_rt_moved = true;
    }

    const bool changed = (std::fabs(w - c->last_driven_w) > 1e-3f || std::fabs(h - c->last_driven_h) > 1e-3f);
    auto capture_chain = [](Transform* start, Canvas::DrivenAncestor* chain) -> int8_t {
        int8_t n = 0;
        for (Transform* p = start; p; p = p->parent) {
            if (p->is_destroyed()) return -1;
            p->canvas_drive_watched = true;
            if (n >= Canvas::kMaxDrivenAncestors) {
                // Keep marking higher ancestors watched so canvas_drive_generation() always bumps if they move.
                for (Transform* up = p->parent; up && !up->is_destroyed(); up = up->parent) {
                    up->canvas_drive_watched = true;
                }
                return -1;
            }
            chain[n].t = p;
            chain[n].transform_version = p->transform_version;
            ++n;
        }
        return n;
    };
    rt->canvas_drive_watched = true;
    c->last_driven_w = w;
    c->last_driven_h = h;
    c->driven_rt = rt;
    c->driven_parent = rt->parent;
    c->driven_cam = cam;
    c->driven_rt_ver = rt->transform_version;
    c->driven_drive_gen = canvas_drive_generation();
    c->driven_reparent_gen = transform_reparent_generation();
    c->driven_pr = pr;
    c->driven_sf = sf;
    c->driven_plane_distance = c->plane_distance;
    c->driven_cam_ortho = cam ? cam->orthographic : false;
    c->driven_cam_lens = cam_lens;
    c->driven_parent_depth = capture_chain(rt->parent, c->driven_parent_chain);
    Transform* ct = (cam && cam->game_object) ? cam->game_object->transform() : nullptr;
    c->driven_cam_depth = cam ? capture_chain(ct, c->driven_cam_chain) : 0;
    c->driven_valid = true;
    if (changed && notify_dimensions_change) {
        const uint64_t g0 = canvas_drive_generation();
        const uint64_t a0 = g_active_canvases.current_version();
        const uint64_t r0 = transform_reparent_generation();
        const uint64_t c0 = class_generation(ClassID::Canvas);
        const uint64_t m0 = class_generation(ClassID::Camera);
        const uint64_t t0 = texture_state_generation();
        rect_transform_resized(rt, before_rect);
        if (out_notified && (canvas_drive_generation() != g0 || g_active_canvases.current_version() != a0 ||
                             transform_reparent_generation() != r0 || class_generation(ClassID::Canvas) != c0 ||
                             class_generation(ClassID::Camera) != m0 || texture_state_generation() != t0)) {
            *out_notified = true;
        }
    }
}

}  // namespace

void Canvas::update_rect_transform(bool notify_dimensions_change) {
    if (!has_ancestor_canvas()) update_canvas_rect_transform(this, notify_dimensions_change, nullptr);
}

void rect_transform_resized(RectTransform* rt, const Rect& before) {
    if (!rt || rt->is_destroyed() || !rt->game_object || rt->game_object->is_destroyed() ||
        rt->game_object->persistent_asset)
        return;
    const Rect after = rt->rect();
    std::vector<DimensionTarget> targets;
    collect_resized_mb_ids(rt, after.width - before.width, after.height - before.height, targets);
    send_dimensions_change(targets, /*include_disabled=*/true, /*include_inactive=*/true);
}

void notify_go_dimensions_change(GameObject* go) {
    if (!go || go->is_destroyed() || go->persistent_asset) return;
    std::vector<DimensionTarget> targets;
    collect_go_targets(go, DimensionMessage::Self, targets, /*include_disabled=*/true);
    send_dimensions_change(targets, /*include_disabled=*/true, /*include_inactive=*/true);
}

void set_dimensions_change_observer_for_test(DimensionsChangeObserver observer) { g_dimensions_observer = observer; }

void rect_transform_animated(RectTransform* rt) {
    if (!rt || rt->is_destroyed()) return;
    for (const auto& e : g_animated_rects)
        if (e.first == rt->instance_id) return;
    g_animated_rects.push_back({rt->instance_id, rt->rect()});
}

void flush_animated_rect_transforms() {
    if (g_animated_rects.empty()) return;
    const std::vector<std::pair<int32_t, Rect>> pending = std::move(g_animated_rects);
    g_animated_rects.clear();
    for (const auto& e : pending) {
        Object* o = find_object(e.first);
        if (o && o->class_id == ClassID::RectTransform) rect_transform_resized(static_cast<RectTransform*>(o), e.second);
    }
}

// --- CanvasRenderer ------------------------------------------------------------------------

void CanvasRenderer::on_retire() {
    clear();
    Component::on_retire();
}

void CanvasRenderer::Data::GpuCache::release_vb() {
    if (vb.valid()) {
        geometry::release(gfx::BufferKind::Vertex, vb, vb_bytes);
        vb = {};
    }
    vb_bytes = 0;
}

void CanvasRenderer::Data::GpuCache::release_ib() {
    if (ib.valid()) {
        geometry::release(gfx::BufferKind::Index, ib, ib_bytes);
        ib = {};
    }
    ib_bytes = 0;
}

void CanvasRenderer::Data::GpuCache::release_all() {
    release_vb();
    release_ib();
    vb_stride = 0;
    vb_vertex_count = 0;
    vb_channel_mask = 0;
    mesh_version = 0;
    has_state = false;
    promote_tried = false;
    dev = nullptr;
}

CanvasRenderer::Data::~Data() = default;

CanvasRenderer::~CanvasRenderer() {
    begin_destroy();
    if (!retired_) clear();
}

void CanvasRenderer::renderer_changed() {
    // Walk only on a real edit, never on a repeated RectMask2D update. More than one
    // cache can own this subtree while nested canvases switch overrideSorting.
    if (!game_object || !game_object->has_activity_observer(GameObject::kObserverUi)) return;
    if (!visit_enclosing_canvases(game_object, [](Canvas* c) { ++c->renderer_gen; }))
        notify_ui_structure_changed();  // detached or incomplete ancestor chain
}

void CanvasRenderer::set_depth(int32_t v) {
    if (depth_ == v) return;
    if (depth_ != -1) renderer_changed();  // another canvas may need to restore its cached depth
    depth_ = v;
}

void CanvasRenderer::set_cull_transparent_mesh(bool v) {
    if (cull_transparent_mesh_ == v) return;
    cull_transparent_mesh_ = v;
    renderer_changed();
}

void CanvasRenderer::set_cull(bool v) {
    if (cull_ == v) return;
    cull_ = v;
    renderer_changed();
}

void CanvasRenderer::set_has_pop_instruction(bool v) {
    if (has_pop_instruction_ == v) return;
    has_pop_instruction_ = v;
    renderer_changed();
}

void CanvasRenderer::set_color(const Color& v) {
    if (color_bits_equal(color_, v)) return;
    color_ = v;
    renderer_changed();
}

void CanvasRenderer::enable_rect_clipping(const Rect& rect) {
    if (has_rect_clipping_ && data_ && rect_bits_equal(data_->clip_rect, rect)) return;
    has_rect_clipping_ = true;
    ensure_data().clip_rect = rect;
}

void CanvasRenderer::disable_rect_clipping() {
    if (!has_rect_clipping_) return;
    has_rect_clipping_ = false;
    renderer_changed();
}

void CanvasRenderer::set_clipping_softness(const Vector2& v) {
    if (vec2_bits_equal(v, data_ ? data_->clipping_softness : Vector2{0.0f, 0.0f})) return;
    ensure_data().clipping_softness = v;
}

void CanvasRenderer::set_mesh(Mesh* m) {
    Mesh* live = (m && !m->is_destroyed()) ? m : nullptr;
    if (!live) {
        mesh_all_alpha_zero = false;
        mesh_all_collapsed = false;
        if (data_) {
            const bool had_mesh = (data_->source_mesh != nullptr || !data_->mesh_data.empty());
            data_->source_mesh = nullptr;
            data_->mesh_data.source_mesh_rev = 0;
            if (had_mesh) {
                data_->mesh_data.clear();
                renderer_changed();
                data_->mesh_version = next_canvas_mesh_version();
                if (data_->gpu_cache) data_->gpu_cache->release_all();
            }
        }
        return;
    }
    const bool had_data = data_ != nullptr;
    Data& d = allocate_data();
    const uint64_t rev = live->revision();
    const uint32_t rev32 = (rev != 0 && rev <= 0xffffffffull) ? uint32_t(rev) : 0u;
    if (rev32 != 0 && d.source_mesh == live && d.mesh_data.source_mesh_rev == rev32) return;

    d.source_mesh = live;
    d.mesh_data.source_mesh_rev = rev32;
    live->ensure_cpu_data();
    if (live->vertex_count() <= 0 || live->submesh_count() <= 0) {
        mesh_all_alpha_zero = false;
        mesh_all_collapsed = false;
        if (!had_data) renderer_changed();
        if (!d.mesh_data.empty()) {
            d.mesh_data.clear();
            d.mesh_data.source_mesh_rev = rev32;
            renderer_changed();
            d.mesh_version = next_canvas_mesh_version();
            if (d.gpu_cache) d.gpu_cache->release_all();
        }
        return;
    }

    bool changed = (d.mesh_data.vertex_count != live->vertex_count());
    d.mesh_data.vertex_count = live->vertex_count();

    size_t ci = 0;
    for (uint16_t mask = live->channel_mask(); mask != 0; mask &= uint16_t(mask - 1u)) {
        const int ch = __builtin_ctz(mask);
        const MeshBlob* b = live->channel(ch);
        if (!b || !b->size || (b->flags & MeshBlob::kNoCpuData)) continue;
        if (ci == d.mesh_data.channels.size()) {
            d.mesh_data.channels.emplace_back();
            changed = true;
        }
        CanvasMesh::Channel& out = d.mesh_data.channels[ci++];
        if (out.ch != ch || out.format != b->format || out.dim != b->dim || out.data.size() != b->size ||
            std::memcmp(out.data.data(), b->data(), b->size) != 0) {
            out.ch = ch;
            out.format = b->format;
            out.dim = b->dim;
            out.data.resize(b->size);
            std::memcpy(out.data.data(), b->data(), b->size);
            changed = true;
        }
    }
    if (d.mesh_data.channels.size() != ci) {
        d.mesh_data.channels.resize(ci);
        changed = true;
    }

    static std::vector<uint8_t> quad_scratch;
    size_t si = 0;
    for (int s = 0; s < live->submesh_count(); s++) {
        const MeshBlob* ib = live->indices(s);
        if (!ib || !ib->size || (ib->flags & MeshBlob::kNoCpuData)) continue;
        if (si == d.mesh_data.submeshes.size()) {
            d.mesh_data.submeshes.emplace_back();
            changed = true;
        }
        CanvasMesh::SubMesh& sm = d.mesh_data.submeshes[si++];
        int32_t topo = live->topology(s);
        const int32_t bv = live->base_vertex(s);
        const bool i32 = (ib->format == gfx::AttribFormat::UInt32);
        uint32_t ic = 0;
        const uint8_t* src_ptr = nullptr;
        size_t src_bytes = 0;
        if (topo == 2) {
            // Convert quads to triangles.
            const uint32_t quads = ib->count() / 4;
            topo = 0;
            ic = quads * 6;
            const size_t is = i32 ? 4u : 2u;
            src_bytes = size_t(ic) * is;
            quad_scratch.resize(src_bytes);
            size_t o = 0;
            for (uint32_t q = 0; q < quads; q++) {
                for (uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) {
                    std::memcpy(quad_scratch.data() + o, ib->data() + size_t(q * 4 + k) * is, is);
                    o += is;
                }
            }
            src_ptr = quad_scratch.data();
        } else {
            ic = ib->count();
            src_ptr = ib->data();
            src_bytes = ib->size;
        }
        if (sm.topology != topo || sm.base_vertex != bv || sm.index32 != i32 || sm.index_count != ic ||
            sm.data.size() != src_bytes || (src_bytes != 0 && std::memcmp(sm.data.data(), src_ptr, src_bytes) != 0)) {
            sm.topology = topo;
            sm.base_vertex = bv;
            sm.index32 = i32;
            sm.index_count = ic;
            sm.data.resize(src_bytes);
            if (src_bytes) std::memcpy(sm.data.data(), src_ptr, src_bytes);
            changed = true;
        }
    }
    if (d.mesh_data.submeshes.size() != si) {
        d.mesh_data.submeshes.resize(si);
        changed = true;
    }

    if (changed) {
        mesh_all_alpha_zero = canvas_mesh_all_alpha_zero(d.mesh_data);

        bool collapsed = false;
        const int32_t vc = d.mesh_data.vertex_count;
        if (const CanvasMesh::Channel* pos = valid_canvas_position_channel(d.mesh_data); pos && vc > 0) {
            const size_t elem = size_t(pos->dim) * 4u;
            const uint8_t* p = pos->data.data();
            const bool has_z = pos->dim >= 3;
            float x0, y0, z0 = 0.0f;
            std::memcpy(&x0, p + 0, 4);
            std::memcpy(&y0, p + 4, 4);
            if (has_z) std::memcpy(&z0, p + 8, 4);
            if (std::isfinite(x0) && std::isfinite(y0) && std::isfinite(z0)) {
                collapsed = true;
                for (int32_t i = 1; i < vc; ++i) {
                    float px, py, pz = 0.0f;
                    std::memcpy(&px, p + size_t(i) * elem + 0, 4);
                    std::memcpy(&py, p + size_t(i) * elem + 4, 4);
                    if (has_z) std::memcpy(&pz, p + size_t(i) * elem + 8, 4);
                    if (px != x0 || py != y0 || (has_z && pz != z0)) {
                        collapsed = false;
                        break;
                    }
                }
            }
        }
        mesh_all_collapsed = collapsed;
        renderer_changed();
        d.mesh_version = next_canvas_mesh_version();
        if (d.gpu_cache) d.gpu_cache->release_all();
    }
}

void CanvasRenderer::clear() {
    const bool keep_clipping =
        data_ && (has_rect_clipping_ || !vec2_bits_equal(data_->clipping_softness, Vector2{0.0f, 0.0f}));
    // A repeated Clear can still have data solely to preserve clipping.
    if (keep_clipping && !has_pop_instruction_ && !data_->source_mesh && data_->mesh_data.vertex_count == 0 &&
        data_->mesh_data.channels.empty() && data_->mesh_data.submeshes.empty() &&
        data_->materials.empty() && data_->pop_materials.empty() && !data_->texture && !data_->alpha_texture &&
        data_->secondary_textures.empty()) {
        return;
    }
    if ((has_pop_instruction_ || data_) && !is_destroyed()) renderer_changed();
    has_pop_instruction_ = false;
    mesh_all_alpha_zero = false;
    mesh_all_collapsed = false;
    if (data_) {
        if (!keep_clipping) {
            data_.reset();
        } else {
            data_->source_mesh = nullptr;
            data_->mesh_data.clear();
            data_->mesh_version = next_canvas_mesh_version();
            if (data_->gpu_cache) data_->gpu_cache->release_all();  // keep the allocation: toggled Graphics reuse it
            data_->materials.clear();
            data_->pop_materials.clear();
            data_->texture = nullptr;
            data_->alpha_texture = nullptr;
            data_->secondary_textures.clear();
        }
    }
}

float CanvasRenderer::inherited_alpha() const { return compute_inherited_alpha(game_object); }

// --- Default UI materials ------------------------------------------------------------------

namespace {
// Created on first use. forget_material_in_ui() clears a default when it retires (scene unload or
// UnloadUnusedAssets can retire it) so the next call makes a new one; `tried` stops retrying a missing shader.
struct DefaultMaterial {
    Material* m = nullptr;
    bool tried = false;
};
DefaultMaterial g_default_ui;
DefaultMaterial g_default_ui_etc1;

Material* default_material(DefaultMaterial& d, const char* shader, const char* fallback, const char* name) {
    if (!d.tried) {
        d.tried = true;
        d.m = make_builtin_material(shader, fallback, name);
        if (d.m) d.m->note_ui_ref();
    }
    return d.m;
}
}  // namespace

Material* default_canvas_material() {
    return default_material(g_default_ui, "UI/Default", "Sprites/Default", "Default UI Material");
}

Material* default_canvas_etc1_material() {
    return default_material(g_default_ui_etc1, "UI/DefaultETC1", "UI/Default", "Default ETC1 UI Material");
}

Material* default_canvas_text_material() { return default_canvas_material(); }

// --- Per-frame canvas lifecycle & drawing --------------------------------------------------

namespace {

std::shared_ptr<const std::vector<Canvas*>> cached_active_canvases() {
    static uint64_t cached_ver = UINT64_MAX;
    static std::shared_ptr<const std::vector<Canvas*>> cached_snap;
    const uint64_t ver = g_active_canvases.current_version();
    if (ver != cached_ver || !cached_snap) {
        cached_snap = g_active_canvases.snapshot();
        cached_ver = ver;
    }
    return cached_snap;
}

// Pre-order walk of one active pixel-perfect screen-space Canvas's owned subtree (stopping at nested
// Canvas components, which handle their own subtrees or suppress them when disabled). Marks every visited
// GameObject (including inactive direct children) with kObserverUi independently of the draw cache so
// activating an initially inactive subtree always invalidates the canvas baseline, marks every active
// Transform with ui_transform_watched so subsequent moves bump canvas->pp_transform_gen, and collects
// OnRectTransformDimensionsChange targets (including disabled MonoBehaviours on active GameObjects, matching
// Unity) for every CanvasRenderer whose ancestor-chain transform_version changed since the previous canvas
// update (conformance probe pixeladjust-move).
void walk_pixel_perfect_canvas(GameObject* go, bool is_canvas_root, uint64_t parent_max_tver, bool baseline_only,
                               std::vector<DimensionTarget>& targets) {
    if (!go || go->is_destroyed()) return;
    go->mark_ui_observed();
    if (!go->active_self()) return;
    CanvasRenderer* cr = nullptr;
    for (Component* c : go->components) {
        if (!c || c->is_destroyed()) continue;
        if (!is_canvas_root && c->class_id == ClassID::Canvas) return;
        if (c->class_id == ClassID::CanvasRenderer) cr = static_cast<CanvasRenderer*>(c);
    }
    Transform* t = go->transform();
    if (!t || t->is_destroyed()) return;
    const uint64_t cur_max_tver = std::max(parent_max_tver, t->transform_version);
    t->ui_transform_watched = true;
    if (cr) {
        if (!baseline_only && cr->pp_transform_ver != 0 && cur_max_tver != cr->pp_transform_ver) {
            collect_go_targets(go, DimensionMessage::Self, targets, /*include_disabled=*/true);
        }
        cr->pp_transform_ver = cur_max_tver;
    }
    for (Transform* ch : t->children) {
        if (ch && !ch->is_destroyed() && ch->game_object) {
            walk_pixel_perfect_canvas(ch->game_object, false, cur_max_tver, baseline_only, targets);
        }
    }
}

bool notify_pixel_perfect_moved_renderers() {
    g_canvas_cache_stats.pixel_perfect_scans++;
    const auto active = cached_active_canvases();
    if (active->empty()) return false;
    bool any_pixel_perfect = false;
    const uint64_t ui_struct_gen = ui_structure_generation();
    std::vector<DimensionTarget> targets;
    for (Canvas* c : *active) {
        if (!live_active_canvas(c)) continue;
        Canvas* root = c->root_canvas();
        if (c != root && !live_active_canvas(root)) {
            c->pp_watching = false;
            c->pp_last_sync_transform_gen = 0;
            continue;
        }
        const int32_t eff_mode = root ? root->render_mode : c->render_mode;
        const bool eff_pp = c->override_pixel_perfect ? c->pixel_perfect : (root ? root->pixel_perfect : c->pixel_perfect);
        if (eff_mode == 2 || !eff_pp) {
            c->pp_watching = false;
            c->pp_last_sync_transform_gen = 0;
            continue;
        }
        Transform* ct = c->game_object ? c->game_object->transform() : nullptr;
        if (!ct || ct->is_destroyed()) continue;
        any_pixel_perfect = true;
        const uint64_t root_tver = chain_max_transform_version(ct);
        const bool baseline_only = (c->pp_last_sync_transform_gen == 0);
        if (!baseline_only && c->pp_transform_gen == c->pp_last_sync_transform_gen &&
            c->structure_gen == c->pp_last_sync_structure_gen &&
            ui_struct_gen == c->pp_last_sync_ui_structure_gen &&
            ct->subtree_structure_version == c->pp_last_sync_subtree_ver &&
            root_tver == c->pp_last_sync_root_tver) {
            continue;
        }
        c->pp_watching = true;
        walk_pixel_perfect_canvas(c->game_object, true, root_tver, baseline_only, targets);
        c->pp_last_sync_transform_gen = c->pp_transform_gen;
        c->pp_last_sync_structure_gen = c->structure_gen;
        c->pp_last_sync_ui_structure_gen = ui_struct_gen;
        c->pp_last_sync_subtree_ver = ct->subtree_structure_version;
        c->pp_last_sync_root_tver = root_tver;
    }
    send_dimensions_change(targets, /*include_disabled=*/true);
    return any_pixel_perfect;
}

}  // namespace

void prepare_canvases() {
    // Any callback, including a dimensions notification, can force a nested prepare.
    static uint64_t prepare_seq = 0;
    const uint64_t my_seq = ++prepare_seq;
    flush_animated_rect_transforms();  // anything animated after the animation passes flushed theirs
    // objects_of_class_raw takes a lock and copies every entry, including inactive canvases.
    // Keep dispatching both managed events even if every registered canvas is inactive.
    static uint64_t checked_generation = ~uint64_t(0);
    static bool have_canvases = false;
    const uint64_t generation = class_generation(ClassID::Canvas);
    if (checked_generation != generation) {
        have_canvases = !objects_of_class_raw(ClassID::Canvas).empty();
        checked_generation = generation;
    }
    if (!have_canvases) return;
    ensure_canvas_hooks();
    auto current_screen_rect = []() -> Rect {
        int bw = player::state.screen_width, bh = player::state.screen_height;
        if (gfx::Device* dev = gfx::existing_device()) dev->backbuffer_size(bw, bh);
        return {0.0f, 0.0f, float(bw), float(bh)};
    };
    struct DrivePassKey {
        uint64_t drive_gen = 0;
        uint64_t active_ver = 0;
        uint64_t reparent_gen = 0;
        uint64_t canvas_cls_gen = 0;
        uint64_t cam_cls_gen = 0;
        uint64_t tex_gen = 0;
        Rect screen_rect{0.0f, 0.0f, 0.0f, 0.0f};

        bool operator==(const DrivePassKey& o) const {
            return drive_gen == o.drive_gen && active_ver == o.active_ver && reparent_gen == o.reparent_gen &&
                   canvas_cls_gen == o.canvas_cls_gen && cam_cls_gen == o.cam_cls_gen && tex_gen == o.tex_gen &&
                   screen_rect.x == o.screen_rect.x && screen_rect.y == o.screen_rect.y &&
                   screen_rect.width == o.screen_rect.width && screen_rect.height == o.screen_rect.height;
        }
    };
    auto capture_drive_key = [&](const Rect& screen_rect) -> DrivePassKey {
        return {canvas_drive_generation(),
                g_active_canvases.current_version(),
                transform_reparent_generation(),
                class_generation(ClassID::Canvas),
                class_generation(ClassID::Camera),
                texture_state_generation(),
                screen_rect};
    };

    uint64_t last_root_count = 0;
    bool all_driven = true;
    DrivePassKey last_key{};
    auto drive_root_canvases = [&](bool notify_dims) {
        auto active = cached_active_canvases();
        const Rect screen_rect = current_screen_rect();
        last_root_count = 0;
        all_driven = true;
        if (!active->empty()) {
            bool any_rt_moved = false;
            for (Canvas* c : *active) {
                if (c->render_mode != 2 && live_active_canvas(c) && !c->has_ancestor_canvas()) {
                    last_root_count++;
                    bool notified = false;
                    bool rt_moved = false;
                    update_canvas_rect_transform(c, notify_dims, &screen_rect, &notified, &rt_moved);
                    if (rt_moved) any_rt_moved = true;
                    if (!c->driven_valid || notified) all_driven = false;
                }
            }
            // If multiple root canvases ran and any later root canvas moved its RectTransform, verify no earlier
            // root canvas's camera or parent chain was invalidated by that move (e.g., canvas A's camera parented
            // under canvas B). Only checks when >1 root and at least one moved (~2-7 roots, O(depth)).
            if (all_driven && any_rt_moved && last_root_count > 1) {
                // Walk from the live Transform pointer (matching chain_unchanged) so we never dereference a
                // potentially freed cached ancestor pointer.
                auto chain_stale = [](const Transform* start, const Canvas::DrivenAncestor* chain, int8_t depth) {
                    if (depth < 0) return true;
                    const Transform* p = start;
                    for (int8_t i = 0; i < depth; ++i) {
                        if (!p || p != chain[i].t || p->is_destroyed() ||
                            p->transform_version != chain[i].transform_version)
                            return true;
                        p = p->parent;
                    }
                    return p != nullptr;
                };
                auto check_root = [&](Canvas* c) -> bool {
                    if (!live_active_canvas(c) || c->has_ancestor_canvas()) return true;
                    if (!c->driven_valid) return false;
                    const Transform* rt = c->game_object ? c->game_object->transform() : nullptr;
                    const Camera* cam = (c->render_mode == 1) ? c->live_world_camera() : nullptr;
                    if (rt != c->driven_rt || cam != c->driven_cam) return false;
                    if (!cam && c->driven_parent_depth == 0 && rt && !rt->parent) return true;
                    const Transform* ct = (cam && cam->game_object) ? cam->game_object->transform() : nullptr;
                    if (chain_stale(rt ? rt->parent : nullptr, c->driven_parent_chain, c->driven_parent_depth) ||
                        (cam && chain_stale(ct, c->driven_cam_chain, c->driven_cam_depth))) {
                        return false;
                    }
                    return true;
                };
                for (Canvas* c : *active) {
                    if (c->render_mode != 2 && !check_root(c)) {
                        all_driven = false;
                        break;
                    }
                }
            }
        }
        last_key = capture_drive_key(screen_rect);
    };
    auto drive_root_canvases_if_dirty = [&](bool notify_dims) {
        // A nested pass may have invalidated a root even if the inputs were restored.
        if (all_driven && prepare_seq == my_seq) {
            const Rect screen_rect = current_screen_rect();
            if (capture_drive_key(screen_rect) == last_key) {
                g_canvas_cache_stats.prepare_pass_skips++;
                g_canvas_cache_stats.rect_drive_fast_skips += last_root_count;
                return;
            }
        }
        drive_root_canvases(notify_dims);
    };

    // 1. Drive root Canvas RectTransforms before CanvasScaler runs so pixelRect/rect are valid.
    // The previous final pass is also a valid baseline for the first pass. Only publish
    // a completed pass, so a reentrant ForceUpdateCanvases cannot see partially driven roots.
    static DrivePassKey previous_key{};
    static uint64_t previous_root_count = 0;
    static bool previous_valid = false;
    if (previous_valid && capture_drive_key(current_screen_rect()) == previous_key) {
        last_key = previous_key;
        last_root_count = previous_root_count;
        g_canvas_cache_stats.prepare_root_skips++;
        g_canvas_cache_stats.rect_drive_fast_skips += last_root_count;
    } else {
        drive_root_canvases(true);
    }

    // 2. CanvasScaler.Handle runs on preWillRenderCanvases and sets scaleFactor.
    invoke_canvas_static_event(0, "SendPreWillRenderCanvases", "preWillRenderCanvases",
                               "Canvas.SendPreWillRenderCanvases");
    if (g_prepare_canvas_cb_for_test) g_prepare_canvas_cb_for_test(0);

    // 3. Re-drive root Canvas RectTransforms only if a root-canvas-driving input changed.
    drive_root_canvases_if_dirty(true);

    // 4. CanvasUpdateRegistry.PerformUpdate rebuilds layouts, UI.Image/RawImage, and TextMeshProUGUI!
    invoke_canvas_static_event(1, "SendWillRenderCanvases", "willRenderCanvases", "Canvas.SendWillRenderCanvases");
    if (g_prepare_canvas_cb_for_test) g_prepare_canvas_cb_for_test(1);

    // 5. Final refresh only if a callback changed camera/scaleFactor/canvas driving state.
    drive_root_canvases_if_dirty(false);

    // 6. Pixel-perfect movement still needs its own transform watches. Only skip the
    // scan if no canvas qualified and the inputs to that decision (activity, ancestry,
    // mode and pixel-perfect flags) have not changed since the last completed pass.
    static bool had_pixel_perfect = false;
    const bool scan = !previous_valid || had_pixel_perfect || !(last_key == previous_key);
    const bool cur_pp = scan && notify_pixel_perfect_moved_renderers();
    // Only the newest invocation owns the baseline. Notifications can also change
    // drive inputs without forcing another prepare.
    if (prepare_seq == my_seq) {
        had_pixel_perfect = cur_pp;
        previous_valid = all_driven && capture_drive_key(current_screen_rect()) == last_key;
        previous_key = last_key;
        previous_root_count = last_root_count;
    }
}

bool has_active_canvases_in_mask(uint32_t culling_mask) {
    ensure_canvas_hooks();
    return !g_active_canvases.empty_in_mask(culling_mask);
}

void canvases_for_camera(Camera* cam, std::vector<Canvas*>& out) {
    out.clear();
    if (!cam || cam->is_destroyed()) return;
    ensure_canvas_hooks();
    const uint32_t mask = cam->culling_mask;
    if (g_active_canvases.empty_in_mask(mask)) return;
    const auto active = cached_active_canvases();
    if (active->empty()) return;
    for (Canvas* c : *active) {
        if (!c || c->is_destroyed() || c->persistent_asset || !c->enabled) continue;
        GameObject* go = c->game_object;
        if (!go || go->is_destroyed() || go->persistent_asset) continue;
        if (!((mask >> (go->layer & 31)) & 1u)) continue;
        if (!player::active_in_hierarchy(go)) continue;
        Canvas* root = c->root_canvas();
        if (!root) continue;
        if (c != root && !live_active_canvas(root)) continue;  // disabled ancestor Canvas hides its subtree
        if (c != root && !c->override_sorting) continue;
        if (root->render_mode == 1) {
            if (root->live_world_camera() != cam) continue;
        } else if (root->render_mode != 2) {
            continue;
        }
        out.push_back(c);
    }
}

std::vector<Canvas*> canvases_for_camera(Camera* cam) {
    std::vector<Canvas*> out;
    canvases_for_camera(cam, out);
    return out;
}

namespace {

// Composes local transforms directly from root_t (exclusive) down to canvas_t (inclusive) so nested
// overrideSorting canvases stay bit-invariant (and avoid a 4x4 inverse) when root_t moves with a camera.
Matrix4 compute_start_to_canvas(const Transform* root_t, const Transform* canvas_t, const Matrix4& canvas_to_world) {
    if (!canvas_t || canvas_t == root_t) return Matrix4::identity();
    const Transform* chain[64];
    std::vector<const Transform*> big;
    size_t n = 0;
    bool found_root = false;
    for (const Transform* cur = canvas_t; cur; cur = cur->parent) {
        if (cur == root_t) {
            found_root = true;
            break;
        }
        if (n < 64 && big.empty()) {
            chain[n++] = cur;
        } else {
            if (big.empty()) big.assign(chain, chain + n);
            big.push_back(cur);
        }
    }
    if (!found_root) return canvas_to_world.inverse() * transform_local_to_world(canvas_t);
    const Transform* const* nodes = big.empty() ? chain : big.data();
    const size_t count = big.empty() ? n : big.size();
    Matrix4 m = Matrix4::identity();
    for (size_t i = count; i-- > 0;) {
        m = compose_transform_local(m, nodes[i]);
    }
    return m;
}

void draw_canvas_tree_impl(Canvas* canvas, bool is_overlay, uint32_t camera_culling_mask, bool ztest_already_set,
                           bool skip_validate = false) {
    if (!live_active_canvas(canvas)) {
        if (canvas && !canvas->is_destroyed() && canvas->draw_cache && canvas->draw_cache->valid &&
            !canvas->draw_cache->building) {
            canvas->draw_cache->clear();
        }
        return;
    }
    if (!is_overlay && !(camera_culling_mask & (1u << (canvas->game_object->layer & 31)))) return;
    Canvas* root = canvas->root_canvas();
    if (canvas != root && !live_active_canvas(root)) {
        if (canvas->draw_cache && canvas->draw_cache->valid && !canvas->draw_cache->building) {
            canvas->draw_cache->clear();
        }
        return;
    }
    Transform* root_t = root && root->game_object ? root->game_object->transform() : nullptr;
    if (!root_t) return;

    Transform* canvas_t = canvas->game_object ? canvas->game_object->transform() : nullptr;
    if (!canvas_t) return;
    const bool start_is_rt = (canvas_t->class_id == ClassID::RectTransform);
    const Rect start_rect = start_is_rt ? static_cast<const RectTransform*>(canvas_t)->rect() : Rect{0, 0, 0, 0};
    const size_t start_child_count = canvas_t->children.size();
    float parent_alpha = 1.0f;
    if (canvas_t->parent && canvas_t->parent->game_object) {
        parent_alpha = compute_inherited_alpha(canvas_t->parent->game_object);
    }

    gfx::Device* dev = device();
    const bool use_cache = (dev != nullptr && canvas_cache_enabled());

    // Fast path for a cached empty root canvas: validate without computing canvas_to_world or touching gui_ztest.
    if (use_cache && !skip_validate && canvas == root && canvas->draw_cache && !canvas->draw_cache->building &&
        canvas->draw_cache->valid && canvas->draw_cache->draws.empty()) {
        if (validate_canvas_cache(*canvas->draw_cache, dev, root, canvas_t, is_overlay, Matrix4::identity(),
                                  start_is_rt, start_rect, start_child_count, parent_alpha)) {
            canvas->draw_cache->miss_streak = 0;
            canvas->draw_cache->cooldown = 0;
            canvas->draw_cache->stable_frames++;
            g_canvas_cache_stats.hits++;
            g_canvas_cache_stats.empty_fast_skips++;
            return;
        }
        skip_validate = true;
    }

    Matrix4 canvas_to_world = transform_local_to_world(root_t);
    Matrix4 start_to_canvas = Matrix4::identity();
    if (canvas != root) start_to_canvas = compute_start_to_canvas(root_t, canvas_t, canvas_to_world);

    if (use_cache && !skip_validate && canvas->draw_cache && !canvas->draw_cache->building &&
        validate_canvas_cache(*canvas->draw_cache, dev, root, canvas_t, is_overlay, start_to_canvas, start_is_rt,
                              start_rect, start_child_count, parent_alpha)) {
        canvas->draw_cache->miss_streak = 0;
        canvas->draw_cache->cooldown = 0;
        g_canvas_cache_stats.hits++;
        if (canvas->draw_cache->draws.empty()) {
            canvas->draw_cache->stable_frames++;
            g_canvas_cache_stats.empty_fast_skips++;
            return;
        }
        // UI/Default uses ZTest [unity_GUIZTestMode]: Always (8) for Overlay, LessEqual (4) for Camera/World.
        // Avoid bumping global_properties().version() when the mode is already set to the same value.
        if (!ztest_already_set) {
            const float gui_ztest = is_overlay ? 8.0f : 4.0f;
            const PropValue* cur_ztest = global_properties().find(ui_props().gui_ztest);
            if (!cur_ztest || cur_ztest->type() != PropValue::Type::Float || cur_ztest->as_float() != gui_ztest) {
                global_properties().set_float(ui_props().gui_ztest, gui_ztest);
            }
        }
        replay_canvas_cache(*canvas->draw_cache, canvas_to_world);
        return;
    }

    // UI/Default uses ZTest [unity_GUIZTestMode]: Always (8) for Overlay, LessEqual (4) for Camera/World.
    // Avoid bumping global_properties().version() when the mode is already set to the same value.
    if (!ztest_already_set) {
        const float gui_ztest = is_overlay ? 8.0f : 4.0f;
        const PropValue* cur_ztest = global_properties().find(ui_props().gui_ztest);
        if (!cur_ztest || cur_ztest->type() != PropValue::Type::Float || cur_ztest->as_float() != gui_ztest) {
            global_properties().set_float(ui_props().gui_ztest, gui_ztest);
        }
    }

    if (use_cache) g_canvas_cache_stats.misses++;

    bool track_miss = false;
    bool enter_cooldown_on_ok = false;
    CanvasDrawCache* build_cache = nullptr;
    if (use_cache) {
        if (!canvas->draw_cache) canvas->draw_cache = std::make_unique<CanvasDrawCache>(canvas);
        CanvasDrawCache& dc = *canvas->draw_cache;
        if (!dc.building) {
            if (dc.cooldown > 0) {
                dc.cooldown--;
            } else {
                const bool had_valid = dc.valid;
                dc.clear();
                if (had_valid && dc.miss_streak + 1 >= 3) {
                    // Truly animating container: skip recording, but defer entering cooldown until after
                    // the walk/upload outcome is known so a transient upload failure does not trigger cooldown.
                    track_miss = true;
                    enter_cooldown_on_ok = true;
                } else {
                    track_miss = had_valid;
                    build_cache = &dc;
                    build_cache->building = true;
                    build_cache->build_incomplete = false;
                    build_cache->dev = dev;
                    build_cache->structure_gen = ui_structure_generation();
                    build_cache->root_structure_gen = root->structure_gen;
                    build_cache->owner_structure_gen = canvas->structure_gen;
                    build_cache->start_transform = canvas_t;
                    build_cache->start_subtree_structure_version = canvas_t->subtree_structure_version;
                    build_cache->global_kw_gen = global_keywords_generation();
                    canvas->dirty_transform_count = 0;
                    build_cache->ui_transform_gen = ui_transform_change_generation();
                    build_cache->canvas_transform_gen = canvas->transform_gen;
                    build_cache->has_non_asset_tex = false;
                    build_cache->tex_state_gen = texture_asset_state_generation();
                    build_cache->batching_on = draw_batching_enabled();
                    build_cache->is_overlay = is_overlay;
                    build_cache->root_canvas = root;
                    build_cache->start_to_canvas = start_to_canvas;
                    build_cache->start_is_rt = start_is_rt;
                    build_cache->start_rect = start_rect;
                    build_cache->start_child_count = start_child_count;
                    build_cache->parent_alpha = parent_alpha;
                }
            }
        }
    }

    static CanvasBatch shared_batch;
    static bool batch_busy = false;
    CanvasBatch own_batch;
    const bool use_shared = !batch_busy;
    CanvasBatch& batch = use_shared ? shared_batch : own_batch;
    struct Release {
        bool active;
        CanvasDrawCache* cache;
        ~Release() {
            if (active) batch_busy = false;
            if (cache) cache->building = false;
        }
    } release{use_shared, build_cache};
    batch_busy = true;
    batch.clear_data();
    int32_t depth = 0;
    bool upload_failed = false;
    walk_canvas_node(canvas->game_object, canvas, canvas_to_world, start_to_canvas, start_is_rt, start_rect,
                     parent_alpha, true, -1, depth, batch, build_cache, &upload_failed);
    flush_canvas_batch(batch, canvas_to_world, build_cache, &upload_failed);
    if (build_cache) {
        if (upload_failed || build_cache->build_incomplete) {
            build_cache->clear();
        } else {
            if (track_miss) build_cache->miss_streak++;
            optimize_canvas_draws(*build_cache);
            link_updatable_draws(*build_cache);
            build_cache->watched_set.build(build_cache->transforms);
            for (const auto& wt : build_cache->transforms) {
                if (wt.t && !wt.t->is_destroyed()) wt.t->ui_transform_watched = true;
            }
            if (build_cache->has_non_asset_tex) build_cache->tex_state_gen = texture_state_generation();
            build_cache->build_serial = ++g_canvas_build_serial;
            build_cache->renderer_gen = canvas->renderer_gen;
            build_cache->valid = true;
            build_cache->stable_frames = 1;
        }
    } else if (enter_cooldown_on_ok && !upload_failed && canvas->draw_cache) {
        canvas->draw_cache->miss_streak++;
        canvas->draw_cache->cooldown = 3;
    }
}

void fill_sorted_overlay_canvases(std::vector<Canvas*>& overlays) {
    overlays.clear();
    ensure_canvas_hooks();
    const auto active = cached_active_canvases();
    if (active->empty()) return;
    overlays.reserve(active->size());

    for (Canvas* c : *active) {
        if (!live_active_canvas(c)) {
            sync_canvas_enable_order(c);
            continue;
        }
        if (c->active_slot < 0 || c->enable_order == 0) {
            if (!sync_canvas_enable_order(c)) continue;
        }
        Canvas* root = c->root_canvas();
        if (c != root && !live_active_canvas(root)) continue;  // disabled ancestor Canvas hides its subtree
        if (c != root && !c->override_sorting) continue;
        if (!root_canvas_is_overlay(root)) continue;
        overlays.push_back(c);
    }
    if (overlays.size() < 2) return;

    auto cmp = [](const Canvas* a, const Canvas* b) {
        const int32_t oa = a->effective_sorting_order();
        const int32_t ob = b->effective_sorting_order();
        if (oa != ob) return oa < ob;
        if (a->enable_order != b->enable_order) return a->enable_order < b->enable_order;
        return a->creation < b->creation;
    };
    if (!std::is_sorted(overlays.begin(), overlays.end(), cmp)) {
        std::stable_sort(overlays.begin(), overlays.end(), cmp);
    }
}

CanvasDrawCache::CachedDraw clone_draw_for_composite(const CanvasDrawCache::CachedDraw& src, uint32_t mask_offset) {
    CanvasDrawCache::CachedDraw dst;
    dst.kind = src.kind;
    dst.mat = src.mat;
    dst.main_tex = src.main_tex;
    dst.alpha_tex = src.alpha_tex;
    dst.secondary_textures = src.secondary_textures;
    dst.has_rect_clipping = src.has_rect_clipping;
    dst.clip_rect = src.clip_rect;
    dst.clip_softness = src.clip_softness;
    dst.is_alpha8 = src.is_alpha8;
    dst.layout = src.layout;
    dst.topology = src.topology;
    dst.index32 = src.index32;
    dst.index_count = src.index_count;
    dst.item_count = src.item_count;
    dst.single_cr = src.single_cr;
    dst.single_to_canvas = src.single_to_canvas;
    dst.single_eff_a = src.single_eff_a;
    dst.single_gpu_synced = false;
    dst.env_synced = false;
    dst.merged_items = src.merged_items;
    dst.merged_dirty = false;
    dst.merged_stable_frames = 1;
    dst.raw_vb_id = -1;
    dst.mask_id = (src.mask_id >= 0) ? int32_t(uint32_t(src.mask_id) + mask_offset) : -1;
    dst.is_mask_pop = src.is_mask_pop;
    return dst;
}

OverlayCompositeEntry* find_or_build_overlay_composite(const gfx::Device* dev, const Matrix4& canvas_to_world,
                                                       const std::vector<const Canvas*>& run_canvases,
                                                       const std::vector<uint64_t>& run_serials) {
    for (auto& e : g_overlay_composites) {
        if (e && e->dev == dev && e->canvas_to_world.bit_equals(canvas_to_world) &&
            e->canvases == run_canvases && e->build_serials == run_serials) {
            return e.get();
        }
    }

    constexpr size_t kMaxOverlayComposites = 4;
    if (g_overlay_composites.size() >= kMaxOverlayComposites) {
        g_overlay_composites.erase(g_overlay_composites.begin());
    }

    auto entry = std::make_unique<OverlayCompositeEntry>();
    entry->dev = dev;
    entry->canvas_to_world = canvas_to_world;
    entry->canvases = run_canvases;
    entry->build_serials = run_serials;

    size_t total_src_draws = 0;
    uint32_t mask_offset = 0;
    for (const Canvas* c : run_canvases) {
        const CanvasDrawCache& dc = *c->draw_cache;
        total_src_draws += dc.draws.size();
        for (const auto& d : dc.draws) {
            entry->draws.push_back(clone_draw_for_composite(d, mask_offset));
        }
        mask_offset += uint32_t(dc.mask_pushed.size());
    }
    entry->mask_pushed.resize(mask_offset);

    std::vector<Material*> watch_voff_mats;
    optimize_draw_list_by_aabb(entry->draws, nullptr, nullptr, &watch_voff_mats);
    if (!watch_voff_mats.empty()) {
        for (const Canvas* c : run_canvases) {
            CanvasDrawCache& dc = *c->draw_cache;
            for (const auto& d : dc.draws) {
                if (!d.mat || d.mat->is_destroyed()) continue;
                for (Material* wm : watch_voff_mats) {
                    if (d.mat == wm) {
                        record_watched_material(dc, d.mat, false, false, false, true);
                        break;
                    }
                }
            }
        }
    }
    if (entry->draws.size() < total_src_draws) {
        entry->valid = true;
        entry->no_gain = false;
        for (const Canvas* c : run_canvases) {
            CanvasDrawCache& dc = *c->draw_cache;
            for (const auto& d : dc.draws)
                if (d.mat && !d.mat->is_destroyed()) record_watched_material(dc, d.mat, false, false, true);
        }
    } else {
        for (auto& d : entry->draws) d.release_gpu();
        entry->draws.clear();
        entry->valid = false;
        entry->no_gain = true;
    }

    OverlayCompositeEntry* ptr = entry.get();
    g_overlay_composites.push_back(std::move(entry));
    return ptr;
}

}  // namespace

void draw_canvas_tree(Canvas* canvas, bool is_overlay, uint32_t camera_culling_mask) {
    draw_canvas_tree_impl(canvas, is_overlay, camera_culling_mask, false);
}

std::vector<Canvas*> sorted_overlay_canvases() {
    std::vector<Canvas*> overlays;
    fill_sorted_overlay_canvases(overlays);
    return overlays;
}

void render_overlay_canvases() {
    static std::vector<Canvas*> overlays;
    fill_sorted_overlay_canvases(overlays);
    if (overlays.empty()) return;

    gfx::Device* dev = device();
    if (!dev) return;
    int bw = 0, bh = 0;
    dev->backbuffer_size(bw, bh);
    if (bw <= 0 || bh <= 0) return;

    RenderTexture* saved_active = active_target();
    Matrix4 saved_v, saved_p, saved_w;
    get_render_matrices(saved_v, saved_p, saved_w);

    set_active_target(nullptr);
    set_render_matrices(Matrix4::identity(), Matrix4::ortho(0.0f, float(bw), 0.0f, float(bh), -10000.0f, 10000.0f),
                        Matrix4::identity());

    const PropValue* cur_ztest = global_properties().find(ui_props().gui_ztest);
    if (!cur_ztest || cur_ztest->type() != PropValue::Type::Float || cur_ztest->as_float() != 8.0f) {
        global_properties().set_float(ui_props().gui_ztest, 8.0f);
    }

    const bool can_composite = (overlays.size() >= 2 && canvas_cache_enabled() && draw_batching_enabled());
    if (!can_composite) {
        int32_t order = 0;
        for (Canvas* c : overlays) {
            c->render_order = order++;
            draw_canvas_tree_impl(c, true, 0xffffffffu, true);
        }
    } else {
        struct PreparedOverlay {
            Canvas* c = nullptr;
            Matrix4 c2w = Matrix4::identity();
            bool valid = false;
            bool eligible = false;
        };
        auto prepare_one = [dev](Canvas* c) -> PreparedOverlay {
            PreparedOverlay po;
            po.c = c;
            if (!live_active_canvas(c) || !c->draw_cache || c->draw_cache->building) return po;
            Canvas* root = c->root_canvas();
            Transform* root_t = root && root->game_object ? root->game_object->transform() : nullptr;
            Transform* canvas_t = c->game_object ? c->game_object->transform() : nullptr;
            if (!root_t || !canvas_t) return po;
            po.c2w = transform_local_to_world(root_t);
            Matrix4 start_to_canvas = Matrix4::identity();
            if (c != root) start_to_canvas = compute_start_to_canvas(root_t, canvas_t, po.c2w);
            const bool start_is_rt = (canvas_t->class_id == ClassID::RectTransform);
            const Rect start_rect = start_is_rt ? static_cast<const RectTransform*>(canvas_t)->rect() : Rect{0, 0, 0, 0};
            const size_t start_child_count = canvas_t->children.size();
            float parent_alpha = 1.0f;
            if (canvas_t->parent && canvas_t->parent->game_object) {
                parent_alpha = compute_inherited_alpha(canvas_t->parent->game_object);
            }
            bool mutated = false;
            if (validate_canvas_cache(*c->draw_cache, dev, root, canvas_t, true, start_to_canvas, start_is_rt,
                                      start_rect, start_child_count, parent_alpha, &mutated)) {
                c->draw_cache->miss_streak = 0;
                c->draw_cache->cooldown = 0;
                g_canvas_cache_stats.hits++;
                po.valid = true;
                bool has_raw = false;
                for (const auto& d : c->draw_cache->draws) {
                    if (d.kind == CanvasDrawCache::CachedDraw::Kind::RawTransient) {
                        has_raw = true;
                        break;
                    }
                }
                po.eligible = (!mutated && !has_raw);
            }
            return po;
        };

        int32_t order = 0;
        for (Canvas* c : overlays) c->render_order = order++;

        static std::vector<PreparedOverlay> run_items;
        static std::vector<const Canvas*> run_nonempty;
        static std::vector<uint64_t> run_serials;

        const size_t n = overlays.size();
        size_t i = 0;
        bool has_lookahead = false;
        PreparedOverlay lookahead{};

        while (i < n) {
            PreparedOverlay first = has_lookahead ? lookahead : prepare_one(overlays[i]);
            has_lookahead = false;
            if (!first.eligible) {
                if (first.valid) replay_canvas_cache(*first.c->draw_cache, first.c2w);
                else draw_canvas_tree_impl(first.c, true, 0xffffffffu, true, true);
                ++i;
                continue;
            }

            run_items.clear();
            run_nonempty.clear();
            run_serials.clear();
            run_items.push_back(first);
            if (!first.c->draw_cache->draws.empty()) {
                run_nonempty.push_back(first.c);
                run_serials.push_back(first.c->draw_cache->build_serial);
            }
            ++i;
            while (i < n) {
                PreparedOverlay next = prepare_one(overlays[i]);
                if (next.eligible && next.c2w.bit_equals(first.c2w)) {
                    run_items.push_back(next);
                    if (!next.c->draw_cache->draws.empty()) {
                        run_nonempty.push_back(next.c);
                        run_serials.push_back(next.c->draw_cache->build_serial);
                    }
                    ++i;
                } else {
                    lookahead = next;
                    has_lookahead = true;
                    break;
                }
            }

            if (run_nonempty.size() >= 2) {
                OverlayCompositeEntry* comp =
                    find_or_build_overlay_composite(dev, first.c2w, run_nonempty, run_serials);
                if (comp && comp->valid) {
                    replay_cached_draw_list(comp->draws, nullptr, comp->mask_pushed, comp->last_env_key,
                                            comp->last_replay_c2w, comp->last_replay_c2w_valid, first.c2w);
                    for (const auto& item : run_items) item.c->draw_cache->stable_frames++;
                    continue;
                }
            }
            for (const auto& item : run_items) replay_canvas_cache(*item.c->draw_cache, item.c2w);
        }
    }

    set_render_matrices(saved_v, saved_p, saved_w);
    if (saved_active && !saved_active->is_destroyed()) set_active_target(saved_active);
}

// --- Reference cleanup ---------------------------------------------------------------------

bool rect_contains_screen_point(const RectTransform* rt, const Vector2& sp, const Camera* cam, const Vector4& padding) {
    if (!rt) return false;
    Vector3 origin, dir;
    if (cam) {
        camera_screen_point_to_ray(cam, sp.x, sp.y, origin, dir);
    } else {
        origin = {sp.x, sp.y, 0.0f};
        dir = {0.0f, 0.0f, 1.0f};
    }
    bool singular = false;
    int depth = 0;
    for (const Transform* cur = rt; cur && !cur->is_destroyed() && ++depth <= 4096; cur = cur->parent) {
        const Vector3& s = cur->local_scale;
        if (s.x == 0.0f || s.y == 0.0f || s.z == 0.0f || !std::isfinite(s.x) || !std::isfinite(s.y) ||
            !std::isfinite(s.z)) {
            singular = true;
            break;
        }
    }
    float x = 0.0f, y = 0.0f;
    if (!singular) {
        const Matrix4 to_local = transform_world_to_local(rt);
        const Vector3 o = to_local.point(origin);
        const Vector3 tip = to_local.point({origin.x + dir.x, origin.y + dir.y, origin.z + dir.z});
        const Vector3 d{tip.x - o.x, tip.y - o.y, tip.z - o.z};
        if (std::fabs(d.z) < 1e-6f) return false;
        const float t = -o.z / d.z;
        if (cam && t < 0.0f) return false;
        x = o.x + d.x * t;
        y = o.y + d.y * t;
    } else {
        // When an ancestor has a zero scale axis, local-to-world is singular; intersect the world-space plane
        // (matching Unity's Plane(rt.rotation * forward, rt.position)) and map via inverse_transform_point.
        const Vector3 p0 = rt->position();
        const Vector3 n = rotate(rt->rotation(), Vector3{0.0f, 0.0f, 1.0f});
        const float denom = dir.x * n.x + dir.y * n.y + dir.z * n.z;
        if (std::fabs(denom) < 1e-6f) return false;
        const float t = ((p0.x - origin.x) * n.x + (p0.y - origin.y) * n.y + (p0.z - origin.z) * n.z) / denom;
        if (cam && t < 0.0f) return false;
        const Vector3 hit_world{origin.x + dir.x * t, origin.y + dir.y * t, origin.z + dir.z * t};
        const Vector3 local = rt->inverse_transform_point(hit_world);
        x = local.x;
        y = local.y;
    }
    Rect r = rt->rect();
    if (r.width < 0.0f) {
        r.x += r.width;
        r.width = -r.width;
    }
    if (r.height < 0.0f) {
        r.y += r.height;
        r.height = -r.height;
    }
    r.x += padding.x;
    r.y += padding.y;
    r.width -= padding.x + padding.z;
    r.height -= padding.y + padding.w;
    return x >= r.x && x <= r.x + r.width && y >= r.y && y <= r.y + r.height;
}

namespace {

bool draws_reference_texture(const std::vector<CanvasDrawCache::CachedDraw>& draws, const Texture* t) {
    for (const auto& d : draws) {
        if (d.main_tex == t || d.alpha_tex == t) return true;
        for (const auto& st : d.secondary_textures)
            if (st.texture == t) return true;
        for (const auto& ts : d.binding.textures)
            if (ts.tex == t) return true;
        for (const auto& td : d.binding.texel_deps)
            if (td.tex == t) return true;
        for (const auto& gd : d.binding.global_deps)
            if (gd.present && gd.value.type() == PropValue::Type::Texture && gd.value.texture() == t) return true;
    }
    return false;
}

bool draws_reference_material(const std::vector<CanvasDrawCache::CachedDraw>& draws, const Material* m) {
    for (const auto& d : draws)
        if (d.mat == m || d.binding.mat == m) return true;
    return false;
}

bool cache_references_texture(const CanvasDrawCache& cache, const Texture* t) {
    for (const auto& wm : cache.materials)
        if (wm.main_tex == t) return true;
    for (const auto& wr : cache.renderers)
        if (wr.texture == t || wr.alpha_texture == t) return true;
    for (const auto& cold : cache.cold_renderers)
        for (const auto& st : cold.sec_textures)
            if (st.texture == t) return true;
    return draws_reference_texture(cache.draws, t);
}

bool cache_references_material(const CanvasDrawCache& cache, const Material* m) {
    for (const auto& wm : cache.materials)
        if (wm.mat == m) return true;
    for (const auto& wr : cache.renderers)
        if (wr.mat0 == m) return true;
    for (const auto& cold : cache.cold_renderers) {
        for (const Material* em : cold.extra_mats)
            if (em == m) return true;
        for (const Material* pm : cold.pop_mats)
            if (pm == m) return true;
    }
    return draws_reference_material(cache.draws, m);
}

}  // namespace

// Targeted UI invalidation on Texture/Material/Mesh retirement: drop only CanvasDrawCaches
// that actually reference the retiring asset (including bindings populated from Material::props
// or global_properties()) instead of wiping every unrelated overlay canvas on every scene cleanup.
void forget_texture_in_ui(const Texture* t) {
    if (!t) return;
    if (!g_overlay_composites.empty()) {
        g_overlay_composites.erase(
            std::remove_if(g_overlay_composites.begin(), g_overlay_composites.end(),
                           [t](const std::unique_ptr<OverlayCompositeEntry>& e) {
                               return !e || draws_reference_texture(e->draws, t);
                           }),
            g_overlay_composites.end());
    }
    for (Canvas* c : g_cached_canvases) {
        if (!c || !c->draw_cache) continue;
        CanvasDrawCache& dc = *c->draw_cache;
        if (cache_references_texture(dc, t)) {
            if (dc.building) dc.build_incomplete = true;
            else dc.clear();
        }
    }
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (!cr->data_) continue;
        bool touched = false;
        if (cr->data_->texture == t) {
            cr->data_->texture = nullptr;
            touched = true;
        }
        if (cr->data_->alpha_texture == t) {
            cr->data_->alpha_texture = nullptr;
            touched = true;
        }
        for (auto& st : cr->data_->secondary_textures) {
            if (st.texture == t) {
                st.texture = nullptr;
                touched = true;
            }
        }
        if (touched && cr->game_object) on_ui_structure_changed_for_go(cr->game_object);
    }
}

void forget_material_in_ui(const Material* m) {
    if (!m || !m->has_ui_ref()) return;
    if (!g_overlay_composites.empty()) {
        g_overlay_composites.erase(
            std::remove_if(g_overlay_composites.begin(), g_overlay_composites.end(),
                           [m](const std::unique_ptr<OverlayCompositeEntry>& e) {
                               return !e || draws_reference_material(e->draws, m);
                           }),
            g_overlay_composites.end());
    }
    for (Canvas* c : g_cached_canvases) {
        if (!c || !c->draw_cache) continue;
        CanvasDrawCache& dc = *c->draw_cache;
        if (cache_references_material(dc, m)) {
            if (dc.building) dc.build_incomplete = true;
            else dc.clear();
        }
    }
    for (DefaultMaterial* d : {&g_default_ui, &g_default_ui_etc1})
        if (d->m == m) *d = DefaultMaterial{};
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (!cr->data_) continue;
        bool touched = false;
        for (Material*& slot : cr->data_->materials) {
            if (slot == m) {
                slot = nullptr;
                touched = true;
            }
        }
        for (Material*& slot : cr->data_->pop_materials) {
            if (slot == m) {
                slot = nullptr;
                touched = true;
            }
        }
        if (touched && cr->game_object) on_ui_structure_changed_for_go(cr->game_object);
    }
}

void forget_mesh_in_ui(const Mesh* m) {
    if (!m) return;
    // CanvasRenderer owns a snapshot copy (mesh_data) and CanvasDrawCache holds no Mesh* pointers,
    // so retiring a Mesh never invalidates any cached UI canvas draws.
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (cr->data_ && cr->data_->source_mesh == m) {
            cr->data_->source_mesh = nullptr;
            cr->data_->mesh_data.source_mesh_rev = 0;
        }
    }
}

void forget_assets_in_ui(const std::vector<const Texture*>& textures, const std::vector<const Material*>& materials,
                         const std::vector<const Mesh*>& meshes) {
    if (textures.empty() && materials.empty() && meshes.empty()) return;
    auto in_sorted = [](const auto& sorted, auto* p) {
        if (!p || sorted.empty()) return false;
        const std::less<decltype(p)> lt;
        return !lt(p, sorted.front()) && !lt(sorted.back(), p) && std::binary_search(sorted.begin(), sorted.end(), p, lt);
    };
    auto tex_gone = [&](const Texture* t) { return in_sorted(textures, t); };
    auto mat_gone = [&](const Material* m) { return in_sorted(materials, m); };
    auto mesh_gone = [&](const Mesh* m) { return in_sorted(meshes, m); };

    auto draws_hit = [&](const std::vector<CanvasDrawCache::CachedDraw>& draws) {
        for (const auto& d : draws) {
            if (!materials.empty() && (mat_gone(d.mat) || mat_gone(d.binding.mat))) return true;
            if (!textures.empty()) {
                if (tex_gone(d.main_tex) || tex_gone(d.alpha_tex)) return true;
                for (const auto& st : d.secondary_textures)
                    if (tex_gone(st.texture)) return true;
                for (const auto& ts : d.binding.textures)
                    if (tex_gone(ts.tex)) return true;
                for (const auto& td : d.binding.texel_deps)
                    if (tex_gone(td.tex)) return true;
                for (const auto& gd : d.binding.global_deps)
                    if (gd.present && gd.value.type() == PropValue::Type::Texture && tex_gone(gd.value.texture()))
                        return true;
            }
        }
        return false;
    };
    auto cache_hit = [&](const CanvasDrawCache& cache) {
        if (!materials.empty()) {
            for (const auto& wm : cache.materials)
                if (mat_gone(wm.mat)) return true;
            for (const auto& wr : cache.renderers)
                if (mat_gone(wr.mat0)) return true;
            for (const auto& cold : cache.cold_renderers) {
                for (const Material* em : cold.extra_mats)
                    if (mat_gone(em)) return true;
                for (const Material* pm : cold.pop_mats)
                    if (mat_gone(pm)) return true;
            }
        }
        if (!textures.empty()) {
            for (const auto& wm : cache.materials)
                if (tex_gone(wm.main_tex)) return true;
            for (const auto& wr : cache.renderers)
                if (tex_gone(wr.texture) || tex_gone(wr.alpha_texture)) return true;
            for (const auto& cold : cache.cold_renderers)
                for (const auto& st : cold.sec_textures)
                    if (tex_gone(st.texture)) return true;
        }
        return draws_hit(cache.draws);
    };

    if (!textures.empty() || !materials.empty()) {
        if (!g_overlay_composites.empty()) {
            g_overlay_composites.erase(
                std::remove_if(g_overlay_composites.begin(), g_overlay_composites.end(),
                               [&](const std::unique_ptr<OverlayCompositeEntry>& e) {
                                   return !e || draws_hit(e->draws);
                               }),
                g_overlay_composites.end());
        }
        for (Canvas* c : g_cached_canvases) {
            if (!c || !c->draw_cache) continue;
            CanvasDrawCache& dc = *c->draw_cache;
            if (cache_hit(dc)) {
                if (dc.building) dc.build_incomplete = true;
                else dc.clear();
            }
        }
    }
    if (!materials.empty()) {
        for (DefaultMaterial* d : {&g_default_ui, &g_default_ui_etc1})
            if (mat_gone(d->m)) *d = DefaultMaterial{};
    }
    for (Object* o : objects_of_class_raw(ClassID::CanvasRenderer)) {
        auto* cr = static_cast<CanvasRenderer*>(o);
        if (!cr->data_) continue;
        bool touched = false;
        if (!textures.empty()) {
            if (tex_gone(cr->data_->texture)) {
                cr->data_->texture = nullptr;
                touched = true;
            }
            if (tex_gone(cr->data_->alpha_texture)) {
                cr->data_->alpha_texture = nullptr;
                touched = true;
            }
            for (auto& st : cr->data_->secondary_textures) {
                if (tex_gone(st.texture)) {
                    st.texture = nullptr;
                    touched = true;
                }
            }
        }
        if (!materials.empty()) {
            for (Material*& slot : cr->data_->materials) {
                if (mat_gone(slot)) {
                    slot = nullptr;
                    touched = true;
                }
            }
            for (Material*& slot : cr->data_->pop_materials) {
                if (mat_gone(slot)) {
                    slot = nullptr;
                    touched = true;
                }
            }
        }
        if (!meshes.empty() && mesh_gone(cr->data_->source_mesh)) {
            cr->data_->source_mesh = nullptr;
            cr->data_->mesh_data.source_mesh_rev = 0;
        }
        if (touched && cr->game_object) on_ui_structure_changed_for_go(cr->game_object);
    }
}

void forget_camera_in_ui(const Camera* c) {
    if (!c) return;
    bool touched = false;
    for (Object* o : objects_of_class_raw(ClassID::Canvas)) {
        auto* cv = static_cast<Canvas*>(o);
        if (cv->world_camera == c) {
            cv->world_camera = nullptr;
            touched = true;
        }
        if (cv->driven_cam == c) {
            cv->driven_cam = nullptr;
            cv->driven_valid = false;
            touched = true;
        }
    }
    if (touched) bump_canvas_drive_generation();
}

void set_canvas_cache_for_test(int mode) { g_canvas_cache_override = mode; }
CanvasCacheStats canvas_cache_stats_for_test() { return g_canvas_cache_stats; }
void reset_canvas_cache_stats_for_test() { g_canvas_cache_stats = CanvasCacheStats{}; }
void set_prepare_canvas_callback_for_test(PrepareCanvasCallbackForTest cb) { g_prepare_canvas_cb_for_test = cb; }

}  // namespace radical::render
