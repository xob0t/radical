#include "assets/scene.h"
#ifdef RADICAL_PHYSICS3D
#include "physics3d/character_joint.h"
#endif
#ifdef RADICAL_NAVMESH
#include "navigation/scene.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "animation/legacy.h"
#include "animation/objects.h"
#include "assets/asset_bundle.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "assets/settings.h"
#include "core/log.h"
#include "player/director.h"
#include "player/report.h"
#include "render/camera.h"
#include "render/shader.h"
#include "render/ui.h"
#include "scripting/gc.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/block_cache.h"
#include "serialize/bundle.h"
#include "core/property_name.h"

namespace radical::assets {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

bool g_keep_field_results = false;
std::unordered_map<const Object*, FieldReadResult> g_field_results;
SceneLoadMidCallbackForTest g_mid_callback_for_test = nullptr;

// The Behaviour header every enabled-able component starts with.
struct BehaviourData {
    u::PPtr game_object;
    bool enabled = true;
};
const ser::Field kBehaviourFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(BehaviourData, game_object)),
     &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(BehaviourData, enabled))},
};
const ser::FieldTable kBehaviourTable = {"Behaviour", kBehaviourFields, 2};

// While load_scene() is loading a scene file, defer per-transform active_in_hierarchy walks for objects in
// that file and run a single O(n) pass over the scene's roots once all transforms are wired.
ser::SerializedFile* g_loading_scene_file = nullptr;

struct PendingTransformLink {
    Transform* tf = nullptr;
    u::PPtr father;
    std::vector<u::PPtr> children;
};
struct PendingGameObjectComps {
    uint32_t order_idx = 0;
    GameObject* go = nullptr;
    std::vector<u::PPtr> components;
};
struct PendingSceneCallback {
    uint32_t order_idx = 0;
    uint64_t owner_token = 0;  // load_mono_behaviour token that queued this callback (for selective container rollback)
    Il2CppObject* obj = nullptr;
    Il2CppGCHandle gc_handle = nullptr;  // roots obj across Pass 1 managed allocations & earlier callbacks
    const MethodInfo* method = nullptr;
    std::string what;
    report::MessageSlot* report_slot = nullptr;
};
struct PendingObjectRef {
    Il2CppObject* holder = nullptr;  // strongly GC-rooted via SceneDeferState::holder_roots until Pass 1c completes
    size_t slot_offset = 0;
    Il2CppClass* expected_klass = nullptr;
    ser::SerializedFile* file = nullptr;
    u::PPtr pptr;
    const char* owner_class = nullptr;
    const char* owner_file = nullptr;
    int64_t owner_path_id = 0;
    const char* field_name = nullptr;
    size_t prev_for_slot = SIZE_MAX;
    bool active = true;
    bool is_cancel = false;
};
struct DeferredSlotKey {
    Il2CppObject* holder = nullptr;
    size_t slot_offset = 0;
    bool operator==(const DeferredSlotKey& o) const { return holder == o.holder && slot_offset == o.slot_offset; }
};
struct DeferredSlotKeyHash {
    size_t operator()(const DeferredSlotKey& k) const noexcept {
        const size_t a = std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.holder));
        const size_t b = std::hash<size_t>{}(k.slot_offset);
        return a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2));
    }
};
struct HolderRoot {
    Il2CppGCHandle handle = nullptr;
    uint32_t ref_count = 0;
};
struct SceneDeferState {
    uint32_t current_order_idx = 0;
    uint64_t next_owner_token = 0;
    uint64_t current_owner_token = 0;
    bool defer_object_refs = true;
    bool callbacks_only = false;  // true during Pass 1c: defer external ScriptableObject callbacks until fixups finish
    std::vector<PendingTransformLink> transforms;
    std::vector<PendingGameObjectComps> game_objects;
    std::vector<PendingObjectRef> object_refs;
    std::unordered_map<DeferredSlotKey, size_t, DeferredSlotKeyHash> slot_to_pending;
    std::unordered_map<Il2CppObject*, HolderRoot> holder_roots;
    std::vector<PendingSceneCallback> callbacks;

    bool acquire_holder_root(Il2CppObject* holder) {
        auto it = holder_roots.find(holder);
        if (it != holder_roots.end()) {
            it->second.ref_count++;
            return true;
        }
        Il2CppGCHandle handle = nullptr;
        if (il2cpp::il2cpp_gchandle_new) {
            handle = il2cpp::il2cpp_gchandle_new(holder, false);
            if (!handle) return false;
        }
        holder_roots.emplace(holder, HolderRoot{handle, 1});
        return true;
    }
    void release_holder_root_one(Il2CppObject* holder) {
        auto it = holder_roots.find(holder);
        if (it == holder_roots.end()) return;
        if (it->second.ref_count > 1) {
            it->second.ref_count--;
            return;
        }
        if (it->second.handle && il2cpp::il2cpp_gchandle_free) il2cpp::il2cpp_gchandle_free(it->second.handle);
        holder_roots.erase(it);
    }
    void clear_object_refs() {
        if (il2cpp::il2cpp_gchandle_free) {
            for (auto& kv : holder_roots) {
                if (kv.second.handle) il2cpp::il2cpp_gchandle_free(kv.second.handle);
            }
        }
        holder_roots.clear();
        slot_to_pending.clear();
        std::vector<PendingObjectRef>().swap(object_refs);
    }
    void push_callback(uint32_t order_idx, Il2CppObject* obj, const MethodInfo* method, std::string what,
                       report::MessageSlot* report_slot) {
        Il2CppGCHandle handle = nullptr;
        if (obj && il2cpp::il2cpp_gchandle_new) handle = il2cpp::il2cpp_gchandle_new(obj, false);
        callbacks.push_back({order_idx, current_owner_token, obj, handle, method, std::move(what), report_slot});
    }
    // Discards only callbacks belonging to `owner_token` (the failed container's own transient objects),
    // preserving callbacks queued for independently cached persistent ScriptableObjects (different token).
    void rollback_callbacks_for_owner(size_t mark, uint64_t owner_token) {
        if (mark >= callbacks.size()) return;
        size_t write = mark;
        for (size_t i = mark; i < callbacks.size(); ++i) {
            if (callbacks[i].owner_token == owner_token) {
                if (callbacks[i].gc_handle && il2cpp::il2cpp_gchandle_free)
                    il2cpp::il2cpp_gchandle_free(callbacks[i].gc_handle);
            } else {
                if (write != i) callbacks[write] = std::move(callbacks[i]);
                ++write;
            }
        }
        callbacks.resize(write);
    }
    void release_callback_handles() {
        if (il2cpp::il2cpp_gchandle_free) {
            for (PendingSceneCallback& cb : callbacks) {
                if (cb.gc_handle) {
                    il2cpp::il2cpp_gchandle_free(cb.gc_handle);
                    cb.gc_handle = nullptr;
                }
            }
        }
    }
    ~SceneDeferState() {
        clear_object_refs();
        release_callback_handles();
    }
};
SceneDeferState* g_scene_defer = nullptr;

uint32_t scene_object_order_idx(ser::ObjectHandle h) {
    if (h.file && h.info) {
        const auto& objs = h.file->objects();
        if (!objs.empty() && h.info >= objs.data() && h.info < objs.data() + objs.size())
            return uint32_t(h.info - objs.data());
    }
    return g_scene_defer ? g_scene_defer->current_order_idx : 0u;
}

// While loading a prefab hierarchy outside g_loading_scene_file (e.g. from resources.assets), defer
// active_in_hierarchy refreshes across the recursive load and run one O(n) pass from the batch's roots
// when the outermost load finishes, avoiding O(n * depth) subtree re-walks.
int g_hierarchy_load_depth = 0;
std::vector<GameObject*> g_deferred_active_gos;

void flush_deferred_active() {
    if (g_deferred_active_gos.empty()) return;
    std::vector<GameObject*> batch;
    batch.swap(g_deferred_active_gos);
    if (batch.size() == 1) {
        if (batch[0] && !batch[0]->is_destroyed()) batch[0]->refresh_active_in_hierarchy(true);
        return;
    }
    std::unordered_set<const GameObject*> in_batch;
    in_batch.reserve(batch.size());
    std::vector<GameObject*> unique_batch;
    unique_batch.reserve(batch.size());
    for (GameObject* go : batch) {
        if (go && !go->is_destroyed() && in_batch.insert(go).second) unique_batch.push_back(go);
    }
    for (GameObject* go : unique_batch) {
        if (go->is_destroyed()) continue;
        bool ancestor_in_batch = false;
        Transform* t = go->transform();
        for (Transform* p = t ? t->parent : nullptr; p; p = p->parent) {
            if (p->game_object && in_batch.count(p->game_object)) {
                ancestor_in_batch = true;
                break;
            }
        }
        if (!ancestor_in_batch) go->refresh_active_in_hierarchy(true);
    }
}

struct HierarchyLoadScope {
    bool active;
    explicit HierarchyLoadScope(bool enable) : active(enable) {
        if (active) g_hierarchy_load_depth++;
    }
    ~HierarchyLoadScope() {
        if (active && --g_hierarchy_load_depth == 0) flush_deferred_active();
    }
    HierarchyLoadScope(const HierarchyLoadScope&) = delete;
    HierarchyLoadScope& operator=(const HierarchyLoadScope&) = delete;
};

// A component's GameObject attaches it (in m_Component order); loading it is enough.
void attach(ser::ObjectHandle h, const u::PPtr& game_object) {
    attach_game_object(h, game_object);
}

Object* load_game_object(ser::ObjectHandle h) {
    const bool defer_prefab = h.file != g_loading_scene_file;
    HierarchyLoadScope scope(defer_prefab);
    u::GameObject d;
    if (!db().load(h, d)) return nullptr;
    auto* go = new GameObject();
    go->name = std::move(d.name);
    go->layer = int32_t(d.layer);
    if (go->layer != 0) bump_layer_generation_for(go);
    go->set_active_self(d.active);
    go->set_tag(tag_name(d.tag));
    go->managed_class = managed::classes.game_object;
    adopt(h, go);
    if (g_scene_defer && h.file == g_loading_scene_file) {
        g_scene_defer->game_objects.push_back({scene_object_order_idx(h), go, std::move(d.components)});
        return go;
    }
    if (defer_prefab) g_deferred_active_gos.push_back(go);
    if (!d.components.empty()) go->components.reserve(d.components.size());
    for (const u::PPtr& p : d.components) {
        Object* o = load(h.file, p);
        auto* c = fast_object_cast<Component>(o);
        if (!c || !o->is_component()) {
            RWARN("scene", "GameObject '%s': component (%d, %lld) is not a component", go->name.c_str(), p.file_id,
                  (long long)p.path_id);
            continue;
        }
        go->add_component(c, false);
    }
    if (go->components.empty() || !fast_object_cast<Transform>(go->components[0]))
        RWARN("scene", "GameObject '%s': first component is not a Transform", go->name.c_str());
    return go;
}

Object* load_transform(ser::ObjectHandle h) {
    const bool defer_prefab = h.file != g_loading_scene_file;
    HierarchyLoadScope scope(defer_prefab);
    u::Transform d;
    if (!db().load(h, d)) return nullptr;
    auto* t = new Transform();
    t->managed_class = managed::classes.transform;
    t->local_position = {d.local_position.x, d.local_position.y, d.local_position.z};
    t->local_rotation = {d.local_rotation.x, d.local_rotation.y, d.local_rotation.z, d.local_rotation.w};
    t->local_scale = {d.local_scale.x, d.local_scale.y, d.local_scale.z};
    adopt(h, t);
    if (g_scene_defer && h.file == g_loading_scene_file) {
        g_scene_defer->transforms.push_back({t, d.father, std::move(d.children)});
        attach(h, d.game_object);
        return t;
    }
    t->attach_parent_direct(fast_object_cast<Transform>(load(h.file, d.father)));
    if (t->parent) {
        bump_transform_reparent_generation();
        bump_physics2d_reparent_generation();
#ifdef RADICAL_PHYSICS3D
        bump_physics3d_reparent_generation();
#endif
    }
    if (!d.children.empty()) t->children.reserve(d.children.size());
    for (const u::PPtr& p : d.children)
        if (auto* c = fast_object_cast<Transform>(load(h.file, p))) t->children.push_back(c);
    attach(h, d.game_object);
    if (defer_prefab && t->game_object) g_deferred_active_gos.push_back(t->game_object);
    return t;
}

Object* load_rect_transform(ser::ObjectHandle h) {
    const bool defer_prefab = h.file != g_loading_scene_file;
    HierarchyLoadScope scope(defer_prefab);
    u::RectTransform d;
    if (!db().load(h, d)) return nullptr;
    auto* t = new RectTransform();
    t->managed_class = managed::classes.rect_transform ? managed::classes.rect_transform : managed::classes.transform;
    t->local_position = {d.local_position.x, d.local_position.y, d.local_position.z};
    t->local_rotation = {d.local_rotation.x, d.local_rotation.y, d.local_rotation.z, d.local_rotation.w};
    t->local_scale = {d.local_scale.x, d.local_scale.y, d.local_scale.z};
    t->anchor_min = {d.anchor_min.x, d.anchor_min.y};
    t->anchor_max = {d.anchor_max.x, d.anchor_max.y};
    t->anchored_position = {d.anchored_position.x, d.anchored_position.y};
    t->size_delta = {d.size_delta.x, d.size_delta.y};
    t->pivot = {d.pivot.x, d.pivot.y};
    adopt(h, t);
    if (g_scene_defer && h.file == g_loading_scene_file) {
        g_scene_defer->transforms.push_back({t, d.father, std::move(d.children)});
        attach(h, d.game_object);
        return t;
    }
    t->attach_parent_direct(fast_object_cast<Transform>(load(h.file, d.father)));
    if (t->parent) {
        bump_transform_reparent_generation();
        bump_physics2d_reparent_generation();
#ifdef RADICAL_PHYSICS3D
        bump_physics3d_reparent_generation();
#endif
    }
    if (!d.children.empty()) t->children.reserve(d.children.size());
    for (const u::PPtr& p : d.children)
        if (auto* c = fast_object_cast<Transform>(load(h.file, p))) t->children.push_back(c);
    attach(h, d.game_object);
    if (defer_prefab && t->game_object) g_deferred_active_gos.push_back(t->game_object);
    return t;
}

Object* load_camera(ser::ObjectHandle h) {
    u::Camera d;
    if (!db().load(h, d)) return nullptr;
    auto* c = new Camera();
    c->managed_class = managed::classes.camera;
    c->enabled = d.enabled;
    c->clear_flags = int32_t(d.clear_flags);
    c->background = {d.background_color.r, d.background_color.g, d.background_color.b, d.background_color.a};
    c->rect = {d.viewport_rect.x, d.viewport_rect.y, d.viewport_rect.width, d.viewport_rect.height};
    c->near_clip = d.near_clip;
    c->far_clip = d.far_clip;
    c->field_of_view = d.field_of_view > 0.0f ? d.field_of_view : 60.0f;
    c->orthographic = d.orthographic;
    c->orthographic_size = d.orthographic_size;
    c->depth = d.depth;
    c->culling_mask = d.culling_mask;
    c->allow_hdr = d.allow_hdr;
    c->rendering_path = d.rendering_path;
    adopt(h, c);
    c->target_texture = load(h.file, d.target_texture);
    attach(h, d.game_object);
    return c;
}

Object* load_audio_listener(ser::ObjectHandle h) {
    BehaviourData d;
    if (!db().load_into(h, kBehaviourTable, &d)) return nullptr;
    auto* b = new Behaviour(ClassID::AudioListener);
    b->managed_class = managed::classes.audio_listener ? managed::classes.audio_listener : engine_class(81);
    b->enabled = d.enabled;
    adopt(h, b);
    attach(h, d.game_object);
    return b;
}

Object* load_playable_director(ser::ObjectHandle h) {
    u::PlayableDirector d;
    if (!db().load(h, d)) return nullptr;
    auto* pd = new PlayableDirector();
    pd->managed_class = engine_class(320);
    pd->enabled = d.enabled;
    pd->initial_state = d.initial_state;
    pd->wrap_mode = d.wrap_mode;
    pd->update_mode = d.update_mode;
    pd->initial_time = d.initial_time;
    pd->time = d.initial_time;
    adopt(h, pd);
    pd->set_playable_asset(load(h.file, d.playable_asset));
    for (const u::PlayableDirector::Binding& b : d.scene_bindings) {
        Object* k = load(h.file, b.key);
        Object* v = load(h.file, b.value);
        if (k || v) pd->scene_bindings.push_back({k ? k->instance_id : 0, v ? v->instance_id : 0});
    }
    for (const u::PlayableDirector::ExposedReference& e : d.exposed_references.references) {
        Object* v = load(h.file, e.value);
        pd->exposed_references.push_back({serialized_property_name_id(e.name), v ? v->instance_id : 0});
    }
    attach(h, d.game_object);
    return pd;
}

struct AnimationData {
    u::PPtr game_object, clip;
    std::vector<u::PPtr> clips;
    int32_t wrap_mode = 0;
    bool enabled = true, autoplay = true;
};
const ser::ArrayOps kClips = {&u::PPtr::kFields, ser::vec_resize<std::vector<u::PPtr>>,
                             ser::vec_at<std::vector<u::PPtr>>};
const ser::Field kAnimationFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, RADICAL_SER_OFF(AnimationData, game_object), &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, RADICAL_SER_OFF(AnimationData, enabled)},
    {"m_Animation", ser::FieldKind::Struct, RADICAL_SER_OFF(AnimationData, clip), &u::PPtr::kFields},
    {"m_Animations", ser::FieldKind::Array, RADICAL_SER_OFF(AnimationData, clips), nullptr, &kClips},
    {"m_WrapMode", ser::FieldKind::I32, RADICAL_SER_OFF(AnimationData, wrap_mode), nullptr, nullptr, true},
    {"m_PlayAutomatically", ser::FieldKind::Bool, RADICAL_SER_OFF(AnimationData, autoplay)},
};
const ser::FieldTable kAnimationTable = {"Animation", kAnimationFields, std::size(kAnimationFields)};

Object* load_animation(ser::ObjectHandle h) {
    AnimationData d;
    if (!db().load_into(h, kAnimationTable, &d)) return nullptr;
    auto* a = new Animation();
    a->managed_class = engine_class(111);
    a->enabled = d.enabled;
    a->play_automatically = d.autoplay;
    a->wrap_mode = d.wrap_mode;
    adopt(h, a);
    for (const auto& ref : d.clips) a->add_clip(fast_object_cast<AnimationClip>(load(h.file, ref)));
    if (auto* clip = fast_object_cast<AnimationClip>(load(h.file, d.clip))) {
        a->default_clip_id = clip->instance_id;
        a->add_clip(clip);
    }
    attach(h, d.game_object);
    return a;
}

struct AnimatorData {
    u::PPtr game_object;
    bool enabled = true;
    u::PPtr avatar;
    u::PPtr controller;
    int32_t culling_mode = 0;
    int32_t update_mode = 0;
    bool apply_root_motion = false;
    bool keep_state_on_disable = false;
    bool write_defaults_on_disable = false;
};
const ser::Field kAnimatorFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(AnimatorData, game_object)),
     &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(AnimatorData, enabled)), nullptr, nullptr, true},
    {"m_Avatar", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(AnimatorData, avatar)), &u::PPtr::kFields,
     nullptr, true},
    {"m_Controller", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(AnimatorData, controller)),
     &u::PPtr::kFields, nullptr, true},
    {"m_CullingMode", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(AnimatorData, culling_mode)), nullptr,
     nullptr, true},
    {"m_UpdateMode", ser::FieldKind::I32, static_cast<uint32_t>(offsetof(AnimatorData, update_mode)), nullptr, nullptr,
     true},
    {"m_ApplyRootMotion", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(AnimatorData, apply_root_motion)),
     nullptr, nullptr, true},
    {"m_KeepAnimatorStateOnDisable", ser::FieldKind::Bool,
     static_cast<uint32_t>(offsetof(AnimatorData, keep_state_on_disable)), nullptr, nullptr, true},
    {"m_WriteDefaultValuesOnDisable", ser::FieldKind::Bool,
     static_cast<uint32_t>(offsetof(AnimatorData, write_defaults_on_disable)), nullptr, nullptr, true},
};
const ser::FieldTable kAnimatorTable = {"Animator", kAnimatorFields,
                                        sizeof(kAnimatorFields) / sizeof(kAnimatorFields[0])};

Object* load_animator(ser::ObjectHandle h) {
    AnimatorData d;
    if (!db().load_into(h, kAnimatorTable, &d)) return nullptr;
    auto* a = new Animator();
    a->managed_class = engine_class(95);
    a->enabled = d.enabled;
    a->culling_mode = d.culling_mode;
    a->update_mode = d.update_mode;
    a->apply_root_motion = d.apply_root_motion;
    a->keep_state_on_disable = d.keep_state_on_disable;
    a->write_defaults_on_disable = d.write_defaults_on_disable;
    adopt(h, a);
    a->set_avatar(load(h.file, d.avatar));
    a->controller = fast_object_cast<RuntimeAnimatorController>(load(h.file, d.controller));
    a->ensure_initialized();
    attach(h, d.game_object);
    return a;
}

bool env_flag_enabled(const char* name) {
    const char* v = std::getenv(name);
    return v && std::strcmp(v, "1") == 0;
}

bool log_fields_enabled() {
    static const bool on = env_flag_enabled("RADICAL_LOG_FIELDS");
    return on;
}

bool log_scene_dump_enabled() {
    static const bool on = env_flag_enabled("RADICAL_LOG_SCENE_DUMP");
    return on;
}

struct ScriptClassMeta {
    std::string full_name;
    std::string ctor_what;
    std::string on_enable_what;
    bool is_mono_behaviour = false;
    const MethodInfo* ctor = nullptr;
    const MethodInfo* on_enable = nullptr;
    report::MessageSlot* ctor_slot = nullptr;
    report::MessageSlot* on_enable_slot = nullptr;
};

const ScriptClassMeta& script_class_meta(Il2CppClass* klass) {
    static std::unordered_map<Il2CppClass*, ScriptClassMeta> cache;
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    ScriptClassMeta m;
    m.full_name = managed::class_full_name(klass);
    m.ctor_what = m.full_name + "..ctor";
    m.on_enable_what = m.full_name + ".OnEnable";
    m.is_mono_behaviour = managed::is_subclass(klass, managed::classes.mono_behaviour);
    m.ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0);
    if (m.ctor) m.ctor_slot = report::message_slot(m.ctor_what);
    if (!m.is_mono_behaviour) {
        for (Il2CppClass* k = klass; k && !m.on_enable; k = il2cpp::il2cpp_class_get_parent(k)) {
            void* iter = nullptr;
            while (const MethodInfo* fn = il2cpp::il2cpp_class_get_methods(k, &iter)) {
                if (il2cpp::il2cpp_method_get_param_count(fn) == 0 && il2cpp::il2cpp_method_is_instance(fn) &&
                    std::strcmp(il2cpp::il2cpp_method_get_name(fn), "OnEnable") == 0) {
                    m.on_enable = fn;
                    break;
                }
            }
        }
        if (m.on_enable) m.on_enable_slot = report::message_slot(m.on_enable_what);
    }
    return cache.emplace(klass, std::move(m)).first->second;
}

void scan_raw_for_shader_pptrs(ser::SerializedFile* file, const uint8_t* raw, size_t raw_size) {
    if (!file || !raw || raw_size < 12) return;
    const size_t max_fid = file->externals().size();
    const bool be = file->big_endian();
    for (size_t off = 0; off + 12 <= raw_size; off += 4) {
        ser::ByteReader r(raw + off, 12, be);
        const int32_t fid = r.i32();
        const int64_t pid = r.i64();
        if (fid < 0 || size_t(fid) > max_fid || pid <= 0) continue;
        ser::ObjectHandle sh = db().resolve(file, {fid, pid});
        if (sh && sh.class_id() == int32_t(ClassID::Shader))
            render::register_discovered_shader(ser::ObjectRef::from(sh));
    }
}

void discover_postprocess_shaders(ser::SerializedFile* file, const std::string& full_name, const uint8_t* raw,
                                  size_t raw_size) {
    if (!file || !raw || raw_size < 12) return;
    static const ser::AssetDatabase* scanned_db = nullptr;
    static std::unordered_set<uint64_t> scanned_ppr;
    if (scanned_db != &db()) {
        scanned_db = &db();
        scanned_ppr.clear();
    }
    if (full_name == "UnityEngine.Rendering.PostProcessing.PostProcessResources") {
        scan_raw_for_shader_pptrs(file, raw, raw_size);
        return;
    }
    if (full_name != "UnityEngine.Rendering.PostProcessing.PostProcessLayer") return;
    render::note_scene_has_postprocess_layer();
    const size_t max_fid = file->externals().size();
    const bool be = file->big_endian();
    for (size_t off = 0; off + 12 <= raw_size; off += 4) {
        ser::ByteReader r(raw + off, 12, be);
        const int32_t fid = r.i32();
        const int64_t pid = r.i64();
        if (fid < 0 || size_t(fid) > max_fid || pid <= 0) continue;
        ser::ObjectHandle target = db().resolve(file, {fid, pid});
        if (!target || target.class_id() != int32_t(ClassID::MonoBehaviour)) continue;
        const uint64_t key = (uint64_t(reinterpret_cast<uintptr_t>(target.file)) * 11400714819323198485ull) ^
                             uint64_t(target.info->path_id);
        if (!scanned_ppr.insert(key).second) continue;
        u::MonoBehaviour ppr_mb;
        if (!db().load(target, ppr_mb)) continue;
        ser::ObjectHandle ms_h = db().resolve(target.file, ppr_mb.script);
        u::MonoScript ms;
        if (ms_h && db().load(ms_h, ms) && ms.class_name == "PostProcessResources") {
            scan_raw_for_shader_pptrs(target.file, ppr_mb.raw.data(), ppr_mb.raw.size());
        }
    }
}

Object* load_mono_behaviour(ser::ObjectHandle h) {
    // Stamp this MonoBehaviour's own f->objects() index and unique owner_token for any nested
    // OnAfterDeserialize / ScriptableObject.OnEnable callbacks queued during Pass 1 or Pass 1c.
    const bool set_order = g_scene_defer && h.file == g_loading_scene_file;
    const uint32_t prev_order_idx = set_order ? g_scene_defer->current_order_idx : 0u;
    const bool track_owner = (g_scene_defer != nullptr);
    const uint64_t prev_owner_token = track_owner ? g_scene_defer->current_owner_token : 0u;
    if (set_order) g_scene_defer->current_order_idx = scene_object_order_idx(h);
    if (track_owner) g_scene_defer->current_owner_token = ++g_scene_defer->next_owner_token;
    struct OrderIdxGuard {
        bool active_order;
        uint32_t prev_order;
        bool active_owner;
        uint64_t prev_owner;
        ~OrderIdxGuard() {
            if (g_scene_defer) {
                if (active_order) g_scene_defer->current_order_idx = prev_order;
                if (active_owner) g_scene_defer->current_owner_token = prev_owner;
            }
        }
    } order_guard{set_order, prev_order_idx, track_owner, prev_owner_token};

    u::MonoBehaviour d;
    if (!db().load(h, d)) return nullptr;
    auto* script = fast_object_cast<MonoScript>(load(h.file, d.script));
    if (!script || !script->script_class) {
        // Unity keeps a behaviour whose script is missing, without an instance.
        RWARN("scene", "%s path id %lld: MonoBehaviour with a missing script (%s)", h.file->name().c_str(),
              (long long)h.info->path_id, script ? script->name.c_str() : "no MonoScript");
        auto* p = new Placeholder();
        p->serialized_class_id = h.class_id();
        p->component = !d.game_object.null();
        p->managed_class = managed::classes.mono_behaviour;
        p->name = std::move(d.name);
        std::vector<uint8_t>().swap(d.raw);
        adopt(h, p);
        attach(h, d.game_object);
        return p;
    }
    Il2CppClass* klass = script->script_class;
    const ScriptClassMeta& meta = script_class_meta(klass);
    if (!meta.is_mono_behaviour && log_fields_enabled())
        RLOG("scene", "%s path id %lld: %s is not a MonoBehaviour (a ScriptableObject asset); no messages are sent to it",
             h.file->name().c_str(), (long long)h.info->path_id, meta.full_name.c_str());
    auto* mb = new MonoBehaviour();
    mb->enabled = d.enabled;
    mb->name = std::move(d.name);
    mb->execution_order = script->execution_order;
    adopt(h, mb);

    // Unity constructs script instances (field initialisers run), then reads the fields over them.
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    managed::bind_wrapper(mb, obj);
    if (meta.ctor) {
        icalls::PhaseScope phase_guard(meta.ctor_what);
        report::note_message_begin(meta.ctor_slot);
        bool ok = managed::invoke(meta.ctor, obj, nullptr, meta.ctor_what.c_str());
        report::note_message(meta.ctor_slot, ok);
    }
    const bool log_fields = log_fields_enabled();
    const bool want_summary = g_keep_field_results || log_fields;
    FieldReadLabel label;
    label.class_name = meta.full_name.c_str();
    label.file_name = h.file->name().c_str();
    label.path_id = h.info->path_id;
    const size_t raw_size = d.raw.size();
    FieldReadResult fr = read_managed_fields(obj, klass, d.raw.data(), raw_size, h.file, label, want_summary);
    if (render::shader_prewarm_postfx_enabled() &&
        (meta.full_name == "UnityEngine.Rendering.PostProcessing.PostProcessLayer" ||
         meta.full_name == "UnityEngine.Rendering.PostProcessing.PostProcessResources")) {
        discover_postprocess_shaders(h.file, meta.full_name, d.raw.data(), raw_size);
    }
    // Free raw serialized bytes before invoking ScriptableObject.OnEnable or recursively attaching the GameObject.
    std::vector<uint8_t>().swap(d.raw);
    if (log_fields) {
        std::string what = label.format();
        RLOG("fields", "%s: %zu of %zu bytes, %zu fields%s%s", what.c_str(), fr.consumed, raw_size, fr.fields,
             fr.summary.empty() ? "" : ": ", fr.summary.c_str());
    }
    if (g_keep_field_results) g_field_results[mb] = std::move(fr);
    if (!meta.is_mono_behaviour && meta.on_enable) {
        if (g_scene_defer) {
            // Defer both same-file and eagerly loaded external ScriptableObject.OnEnable callbacks
            // across Pass 1 (e.g. PlayableDirector playable assets) and Pass 1c until Pass 1d runs
            // after all scene fixups complete and any opt-in GC pause has been released.
            const uint32_t ord = (h.file == g_loading_scene_file) ? scene_object_order_idx(h) : UINT32_MAX;
            g_scene_defer->push_callback(ord, obj, meta.on_enable, meta.on_enable_what, meta.on_enable_slot);
        } else {
            // ScriptableObject asset loaded from data: Unity invokes OnEnable once deserialized.
            icalls::PhaseScope phase_guard(meta.on_enable_what);
            report::note_message_begin(meta.on_enable_slot);
            bool ok = managed::invoke(meta.on_enable, obj, nullptr, meta.on_enable_what.c_str());
            report::note_message(meta.on_enable_slot, ok);
        }
    }
    attach(h, d.game_object);
    return mb;
}

const bool g_registered = (register_factory(ClassID::GameObject, load_game_object),
                           register_factory(ClassID::Transform, load_transform),
                           register_factory(ClassID::RectTransform, load_rect_transform),
                           register_factory(ClassID::Camera, load_camera),
                           register_factory(ClassID::AudioListener, load_audio_listener),
                           register_factory(ClassID::Animation, load_animation),
                           register_factory(ClassID::Animator, load_animator),
                           register_factory(ClassID::PlayableDirector, load_playable_director),
                           register_factory(ClassID::MonoBehaviour, load_mono_behaviour), true);

}  // namespace

void attach_game_object(ser::ObjectHandle h, const u::PPtr& game_object) {
    if (game_object.null()) return;
    if (g_scene_defer && h.file == g_loading_scene_file && game_object.file_id == 0) return;
    load(h.file, game_object);
}

bool defer_after_deserialize(const ser::SerializedFile* file, Il2CppObject* obj, const MethodInfo* method,
                             std::string what) {
    if (!g_scene_defer || !obj || !method) return false;
    // Defer callbacks for both scene-file objects (ordered by f->objects() index) and any external
    // assets loaded eagerly in Pass 1 (e.g. PlayableDirector assets) or resolved in Pass 1c (ordered
    // after scene-local callbacks in discovery order via UINT32_MAX + stable_sort).
    const bool same_scene = (!g_scene_defer->callbacks_only && file == g_loading_scene_file);
    const uint32_t ord = same_scene ? g_scene_defer->current_order_idx : UINT32_MAX;
    g_scene_defer->push_callback(ord, obj, method, std::move(what), nullptr);
    return true;
}

bool defer_object_ref(const ser::SerializedFile* file, Il2CppObject* holder, uint8_t* slot,
                      Il2CppClass* expected_klass, const u::PPtr& pptr, const char* owner_class,
                      const char* owner_file, int64_t owner_path_id, const char* field_name) {
    if (!g_scene_defer || g_scene_defer->callbacks_only || !g_scene_defer->defer_object_refs ||
        file != g_loading_scene_file || !holder || !slot || !expected_klass || pptr.null()) {
        return false;
    }
    const auto holder_addr = reinterpret_cast<uintptr_t>(holder);
    const auto slot_addr = reinterpret_cast<uintptr_t>(slot);
    if (slot_addr < holder_addr) return false;
    if (!g_scene_defer->acquire_holder_root(holder)) return false;

    const size_t slot_off = size_t(slot_addr - holder_addr);
    const DeferredSlotKey key{holder, slot_off};
    size_t prev_idx = SIZE_MAX;
    if (auto it = g_scene_defer->slot_to_pending.find(key); it != g_scene_defer->slot_to_pending.end()) {
        prev_idx = it->second;
        g_scene_defer->object_refs[prev_idx].active = false;
    }
    PendingObjectRef entry;
    entry.holder = holder;
    entry.slot_offset = slot_off;
    entry.expected_klass = expected_klass;
    entry.file = g_loading_scene_file;
    entry.pptr = pptr;
    entry.owner_class = owner_class;
    entry.owner_file = owner_file;
    entry.owner_path_id = owner_path_id;
    entry.field_name = field_name;
    entry.prev_for_slot = prev_idx;
    entry.active = true;
    entry.is_cancel = false;
    const size_t new_idx = g_scene_defer->object_refs.size();
    g_scene_defer->object_refs.push_back(entry);
    g_scene_defer->slot_to_pending[key] = new_idx;
    return true;
}

void cancel_deferred_object_ref(const ser::SerializedFile* file, Il2CppObject* holder, uint8_t* slot) {
    if (!g_scene_defer || g_scene_defer->callbacks_only || file != g_loading_scene_file || !holder || !slot) return;
    if (g_scene_defer->slot_to_pending.empty()) return;
    const auto holder_addr = reinterpret_cast<uintptr_t>(holder);
    const auto slot_addr = reinterpret_cast<uintptr_t>(slot);
    if (slot_addr < holder_addr) return;
    const DeferredSlotKey key{holder, size_t(slot_addr - holder_addr)};
    auto it = g_scene_defer->slot_to_pending.find(key);
    if (it == g_scene_defer->slot_to_pending.end()) return;
    const size_t prev_idx = it->second;
    g_scene_defer->object_refs[prev_idx].active = false;
    g_scene_defer->slot_to_pending.erase(it);
    PendingObjectRef tombstone;
    tombstone.holder = holder;
    tombstone.slot_offset = key.slot_offset;
    tombstone.prev_for_slot = prev_idx;
    tombstone.active = false;
    tombstone.is_cancel = true;
    g_scene_defer->object_refs.push_back(tombstone);
}

SceneDeferMark deferred_scene_mark(const ser::SerializedFile* file) {
    if (!g_scene_defer) return {};
    const size_t refs =
        (!g_scene_defer->callbacks_only && file == g_loading_scene_file) ? g_scene_defer->object_refs.size() : 0u;
    return {refs, g_scene_defer->callbacks.size(), g_scene_defer->current_owner_token};
}

void rollback_deferred_scene(const ser::SerializedFile* file, SceneDeferMark mark) {
    if (!g_scene_defer) return;
    if (!g_scene_defer->callbacks_only && file == g_loading_scene_file) {
        while (g_scene_defer->object_refs.size() > mark.object_refs) {
            const PendingObjectRef e = g_scene_defer->object_refs.back();
            g_scene_defer->object_refs.pop_back();
            if (!e.is_cancel) g_scene_defer->release_holder_root_one(e.holder);
            const DeferredSlotKey key{e.holder, e.slot_offset};
            if (e.prev_for_slot != SIZE_MAX) {
                g_scene_defer->object_refs[e.prev_for_slot].active = true;
                g_scene_defer->slot_to_pending[key] = e.prev_for_slot;
            } else {
                g_scene_defer->slot_to_pending.erase(key);
            }
        }
    }
    g_scene_defer->rollback_callbacks_for_owner(mark.callbacks, mark.owner_token);
}

void refresh_loaded_scene_active(const std::vector<GameObject*>& game_objects) {
    for (GameObject* go : game_objects) {
        if (!go) continue;
        Transform* tr = go->transform();
        if (!tr || !tr->parent || !tr->parent->game_object) go->refresh_active_in_hierarchy(true);
    }
}

bool load_scene(int index, LoadedScene& out) {
    std::string scene_path;
    const Settings& s = settings();
    if (index >= 0 && size_t(index) < s.scenes.size()) scene_path = s.scenes[size_t(index)];
    return load_scene_file("level" + std::to_string(index), scene_path, out);
}

bool load_scene_file(const std::string& file_name, const std::string& scene_path, LoadedScene& out) {
    ser::SerializedFile* f = db().file(file_name);
    if (!f) {
        RERROR("scene", "%s not found", file_name.c_str());
        return false;
    }
    return load_scene_file(f, scene_path, out);
}

bool load_scene_file(ser::SerializedFile* f, const std::string& scene_path, LoadedScene& out) {
    out = LoadedScene();
    if (!f) {
        RERROR("scene", "null scene SerializedFile for '%s'", scene_path.c_str());
        return false;
    }
    // Pin `f` for the entire load_scene_file() lifetime (wrapping ActiveLoadGuard, Pass 1,
    // managed OnAfterDeserialize / ScriptableObject.OnEnable callbacks, and Pass 2) so a reentrant
    // AssetBundle.Unload(true) inside a managed callback cannot free `f` while it is still on the
    // stack; on scope exit, unpinning immediately reclaims the deferred retired bundle.
    struct SceneFilePinGuard {
        ser::SerializedFile* file = nullptr;
        explicit SceneFilePinGuard(ser::SerializedFile* p) : file(p) {
            if (file) db().pin_file(file);
        }
        ~SceneFilePinGuard() {
            if (file) {
                db().unpin_file(file);
                reclaim_unused_retired_bundles();
            }
        }
    } file_pin_guard{f};

    out.file = f->name();
    out.path = scene_path;
    std::string table_err;
    if (!f->ensure_object_table(&table_err)) {
        RERROR("scene", "%s: failed to reload object table: %s", out.file.c_str(), table_err.c_str());
        return false;
    }
    static std::unordered_map<const ser::SerializedFile*, int> active_loads;
    active_loads[f]++;
    struct ActiveLoadGuard {
        ser::SerializedFile* file;
        ~ActiveLoadGuard() {
            auto it = active_loads.find(file);
            if (it != active_loads.end() && --it->second <= 0) {
                active_loads.erase(it);
                // Reclaim the level file's object index once the outermost load_scene() finishes.
                // Scene objects are scoped to SceneLoadScope (already torn down) so no ObjectHandle
                // into this level file persists past here; revisiting the scene reloads the table.
                db().release_object_table(file);
            }
        }
    } active_guard{f};
    size_t scene_object_count = 0;
    {
        // Every object of the file, in file order: Unity creates the whole scene before any message.
        // SceneLoadScope isolates this scene load so reloading a scene (or additive duplicates) creates
        // distinct objects without re-handling cached or surviving DontDestroyOnLoad instances.
        // Temporarily boost the shared block cache for loose files (skip when the scene file is already
        // self-cached in a UnityFS Bundle so we don't allocate an 8 MiB duplicate cache arena alongside
        // Bundle's decompressed-block LRU), boost Bundle's cache, and pause GC with OOM headroom guards.
        ser::BlockCache::ScopedBoost io_cache_boost;
        if (!f->is_self_cached()) {
            ser::BlockCache::boost_shared_for_frame();
            io_cache_boost = ser::BlockCache::ScopedBoost::for_scene_load();
        }
        ser::Bundle::ScopedBoost bundle_cache_boost = ser::Bundle::ScopedBoost::for_scene_load();
        gc::SceneLoadPauseScope gc_pause;
        SceneLoadScope load_scope(f);
        SceneDeferState defer;
        if (const char* e = std::getenv("RADICAL_DEFER_OBJECT_REFS"); e && std::strcmp(e, "0") == 0)
            defer.defer_object_refs = false;
        ser::SerializedFile* prev_file = g_loading_scene_file;
        SceneDeferState* prev_defer = g_scene_defer;
        g_loading_scene_file = f;
        g_scene_defer = &defer;
        struct SceneFileGuard {
            ser::SerializedFile* prev_f;
            SceneDeferState* prev_d;
            ~SceneFileGuard() {
                g_loading_scene_file = prev_f;
                g_scene_defer = prev_d;
            }
        } file_guard{prev_file, prev_defer};

        // Read scene objects in ascending file byte_start order (f->objects() is in path_id order),
        // with same-file hierarchy, attach links, and MonoBehaviour ObjectRefs deferred, so large
        // compressed scenes stream sequentially through Bundle/BlockCache instead of thrashing on DFS jumps.
        const auto& objs = f->objects();
        std::vector<uint32_t> order(objs.size());
        for (uint32_t i = 0; i < uint32_t(objs.size()); i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            const uint64_t oa = f->object_offset(objs[a]);
            const uint64_t ob = f->object_offset(objs[b]);
            return oa != ob ? oa < ob : a < b;
        });
        constexpr size_t kGcPressureCheckMask = 2047u;
        for (size_t step = 0; step < order.size(); ++step) {
            if ((step & kGcPressureCheckMask) == kGcPressureCheckMask) gc_pause.check_pressure();
            const uint32_t idx = order[step];
            defer.current_order_idx = idx;
            const ser::ObjectInfo& o = objs[idx];
#ifdef RADICAL_NAVMESH
            if (f->object_class_id(o) == navigation::kNavMeshSettings)
                out.navmesh = navigation::load_settings({f, &o});
#endif
            load(ser::ObjectHandle{f, &o});
        }

        // Disable deferral before Pass 1b (keep file_guard active across Pass 1b so any recursive
        // same-file load_scene() cannot leak into an outer scene's defer state).
        g_loading_scene_file = nullptr;
        g_scene_defer = nullptr;

        // Wire deferred Transform parent/child links first so GameObject::add_component hooks
        // see the complete ancestor hierarchy, then attach components in exact f->objects() and m_Component order.
        for (PendingTransformLink& pt : defer.transforms) {
            pt.tf->attach_parent_direct(fast_object_cast<Transform>(load(f, pt.father)));
            if (pt.tf->parent) {
                bump_transform_reparent_generation();
                bump_physics2d_reparent_generation();
#ifdef RADICAL_PHYSICS3D
                bump_physics3d_reparent_generation();
#endif
            }
            if (!pt.children.empty()) pt.tf->children.reserve(pt.children.size());
            for (const u::PPtr& p : pt.children)
                if (auto* c = fast_object_cast<Transform>(load(f, p))) pt.tf->children.push_back(c);
        }
        std::stable_sort(defer.game_objects.begin(), defer.game_objects.end(),
                         [](const PendingGameObjectComps& a, const PendingGameObjectComps& b) {
                             return a.order_idx < b.order_idx;
                         });
        for (PendingGameObjectComps& pg : defer.game_objects) {
            if (!pg.components.empty()) pg.go->components.reserve(pg.components.size());
            for (const u::PPtr& p : pg.components) {
                Object* o = load(f, p);
                auto* c = fast_object_cast<Component>(o);
                if (!c || !o->is_component()) {
                    RWARN("scene", "GameObject '%s': component (%d, %lld) is not a component", pg.go->name.c_str(),
                          p.file_id, (long long)p.path_id);
                    continue;
                }
                pg.go->add_component(c, false);
            }
            if (pg.go->components.empty() || !fast_object_cast<Transform>(pg.go->components[0]))
                RWARN("scene", "GameObject '%s': first component is not a Transform", pg.go->name.c_str());
        }
        // Preserve exact f->objects() order for out.game_objects (Scene.GetRootGameObjects parity).
        for (const ser::ObjectInfo& o : f->objects()) {
            if (f->object_class_id(o) != int32_t(ClassID::GameObject)) continue;
            if (auto* go = fast_object_cast<GameObject>(find_loaded(f, 0, o.path_id)))
                out.game_objects.push_back(go);
        }
        // Single forced active_in_hierarchy pass over scene roots now that all transforms and parents are wired.
        refresh_loaded_scene_active(out.game_objects);
        // Pass 1c: load deferred MonoBehaviour ObjectRef targets grouped by target file and sorted by
        // ascending byte_start, then commit resolved managed references in original serialized order
        // (preserving last-write-wins for aliased slots and deterministic diagnostic order). Keep
        // callback-only deferral active across Pass 1c so external ScriptableObject callbacks run only
        // after ALL scene ObjectRefs have been stored.
        if (!defer.object_refs.empty()) {
            defer.callbacks_only = true;
            g_scene_defer = &defer;
            struct FixupPhaseGuard {
                SceneDeferState* d;
                ~FixupPhaseGuard() {
                    g_scene_defer = nullptr;
                    d->callbacks_only = false;
                }
            } fixup_guard{&defer};

            struct RefSortKey {
                uint32_t file_rank = 0;
                uint64_t byte_start = 0;
                uint32_t orig_idx = 0;
            };
            std::vector<const ser::SerializedFile*> file_order;
            file_order.push_back(f);
            auto rank_of = [&](const ser::SerializedFile* target) -> uint32_t {
                if (!target) return UINT32_MAX;
                for (uint32_t i = 0; i < uint32_t(file_order.size()); ++i) {
                    if (file_order[i] == target) return i;
                }
                file_order.push_back(target);
                return uint32_t(file_order.size() - 1);
            };
            std::vector<RefSortKey> ref_order;
            ref_order.reserve(defer.object_refs.size());
            for (uint32_t i = 0; i < uint32_t(defer.object_refs.size()); ++i) {
                const PendingObjectRef& ref = defer.object_refs[i];
                if (ref.is_cancel || !ref.active) continue;
                const ser::ObjectHandle th = db().resolve(ref.file, ref.pptr);
                const uint32_t frank = rank_of(th.file);
                const uint64_t off = (th && th.file && th.info) ? th.file->object_offset(*th.info) : 0u;
                ref_order.push_back({frank, off, i});
            }
            std::sort(ref_order.begin(), ref_order.end(), [](const RefSortKey& a, const RefSortKey& b) {
                if (a.file_rank != b.file_rank) return a.file_rank < b.file_rank;
                if (a.byte_start != b.byte_start) return a.byte_start < b.byte_start;
                return a.orig_idx < b.orig_idx;
            });
            std::vector<Object*> resolved(defer.object_refs.size(), nullptr);
            for (size_t step = 0; step < ref_order.size(); ++step) {
                if ((step & kGcPressureCheckMask) == kGcPressureCheckMask) gc_pause.check_pressure();
                const uint32_t idx = ref_order[step].orig_idx;
                const PendingObjectRef& ref = defer.object_refs[idx];
                resolved[idx] = load(ref.file, ref.pptr);
            }
            for (size_t i = 0; i < defer.object_refs.size(); ++i) {
                const PendingObjectRef& ref = defer.object_refs[i];
                if (ref.is_cancel || !ref.active) continue;
                Il2CppObject* value = managed(resolved[i]);
                if (value) {
                    Il2CppClass* vk = il2cpp::il2cpp_object_get_class(value);
                    if (vk != ref.expected_klass && !managed::is_subclass(vk, ref.expected_klass)) {
                        FieldReadLabel lbl;
                        lbl.class_name = ref.owner_class;
                        lbl.file_name = ref.owner_file;
                        lbl.path_id = ref.owner_path_id;
                        std::string what = lbl.format();
                        RWARN("fields", "%s.%s: PPtr (%d, %lld) is a %s, not a %s: left null", what.c_str(),
                              ref.field_name ? ref.field_name : "", ref.pptr.file_id, (long long)ref.pptr.path_id,
                              managed::class_full_name(vk).c_str(),
                              managed::class_full_name(ref.expected_klass).c_str());
                        value = nullptr;
                    }
                }
                managed::store_ref(ref.holder, reinterpret_cast<uint8_t*>(ref.holder) + ref.slot_offset, value);
            }
            defer.clear_object_refs();
        }
        // Release any opt-in scene-load GC pause BEFORE running managed callbacks (OnAfterDeserialize /
        // ScriptableObject.OnEnable / Awake) so arbitrary user allocations in callbacks run with GC active.
        gc_pause.release();
        // Run deferred OnAfterDeserialize / ScriptableObject.OnEnable callbacks in f->objects() order
        // (followed by any external ScriptableObject callbacks queued during Pass 1c in discovery order)
        // now that the scene hierarchy, components, and all deferred ObjectRefs are wired.
        std::stable_sort(defer.callbacks.begin(), defer.callbacks.end(),
                         [](const PendingSceneCallback& a, const PendingSceneCallback& b) {
                             return a.order_idx < b.order_idx;
                         });
        for (const PendingSceneCallback& cb : defer.callbacks) {
            if (cb.report_slot) {
                icalls::PhaseScope phase_guard(cb.what);
                report::note_message_begin(cb.report_slot);
                bool ok = managed::invoke(cb.method, cb.obj, nullptr, cb.what.c_str());
                report::note_message(cb.report_slot, ok);
            } else {
                managed::invoke(cb.method, cb.obj, nullptr, cb.what.c_str());
            }
        }
        defer.release_callback_handles();
        if (g_mid_callback_for_test) g_mid_callback_for_test();
        // Second pass, once every object is loaded and attached: a component that precedes its GameObject in the file
        // (a Placeholder) only gets its game_object when that GameObject loads.
        std::unordered_set<Object*> seen_standalone;
#ifdef RADICAL_PHYSICS3D
        uint32_t active_joint_group = 0;
#endif
        const bool file_closing = db().is_file_closing(f);
        for (const ser::ObjectInfo& o : f->objects()) {
            // If Unload(true) ran on this scene's bundle during Pass 1 callbacks, do NOT call
            // load() (which could resurrect newly retired persistent assets from `f`); inspect
            // only objects still resident in the active scene scope.
            Object* obj = file_closing ? find_loaded(f, 0, o.path_id) : load(ser::ObjectHandle{f, &o});
            if (!obj || obj->is_destroyed() || obj->persistent_asset || fast_object_cast<GameObject>(obj)) continue;
            if (obj->is_component() && static_cast<Component*>(obj)->game_object) {
                if (f->object_class_id(o) == u::MonoBehaviour::kClassId) {
                    if (auto* mb = fast_object_cast<MonoBehaviour>(obj)) {
                        // Unity's instance IDs of loaded objects rise in file order (MonoBehaviour::load_order).
                        static uint32_t next_load_order = 0;
                        mb->load_order = ++next_load_order;
                        out.scripts.push_back(mb);
                    }
#ifdef RADICAL_PHYSICS3D
                } else if (auto* joint = fast_object_cast<physics3d::CharacterJoint>(obj)) {
                    joint->capture_scene_order();
                    // At load, active joints register in file order across the entire scene.
                    // Inactive branches keep their hierarchy order for later activation.
                    if (joint->game_object->active_in_hierarchy()) {
                        if (!active_joint_group) active_joint_group = joint->creation;
                        joint->group_creation = active_joint_group;
                        joint->source_order = o.path_id;
                    }
                    joint->capture_frame();
#endif
                } else if (obj->class_id == ClassID::Canvas) {
                    // Stamp scene canvases in serialized file order rather than recursive transform-load creation
                    // order from pass 1; Unity leaves equal-sortingOrder overlay order undocumented, and this
                    // matches the shipped game's observed startup.
                    auto* cv = static_cast<render::Canvas*>(obj);
                    render::reset_canvas_enable_order(cv);
                    render::sync_canvas_enable_order(cv);
                } else if (obj->class_id == ClassID::Camera) {
                    // Stamp initially-active scene cameras in serialized file order; inactive/disabled cameras
                    // stay at enable_order = 0 until they activate and receive a later sequence number.
                    auto* cam = static_cast<Camera*>(obj);
                    reset_camera_enable_order(cam);
                    sync_camera_enable_order(cam);
                }
            } else if (seen_standalone.insert(obj).second) {
                // Everything but GameObjects and attached components, including ScriptableObjects embedded in the scene
                // (MonoBehaviours without a GameObject): candidates for reclaiming at the scene's unload.
                out.standalone_objects.push_back(obj);
            }
        }
        scene_object_count = f->objects().size();
    }
    std::stable_sort(out.scripts.begin(), out.scripts.end(),
                     [](const MonoBehaviour* a, const MonoBehaviour* b) { return a->execution_order < b->execution_order; });
    RLOG("scene", "%s (%s): %zu objects, %zu GameObjects, %zu scripts", out.file.c_str(), out.path.c_str(),
         scene_object_count, out.game_objects.size(), out.scripts.size());
    if (log_scene_dump_enabled()) {
        for (GameObject* go : out.game_objects) {
            std::string comps;
            for (Component* c : go->components)
                comps += std::string(comps.empty() ? "" : ", ") +
                         (c->managed_class ? managed::class_full_name(c->managed_class) : class_id_name(c->class_id));
            Transform* t = go->transform();
            RLOG("scene", "  '%s' id %d %s layer %d tag %s pos (%g, %g, %g)%s: %s", go->name.c_str(), go->instance_id,
                 go->active_self() ? "active" : "inactive", go->layer, go->tag().c_str(), t ? t->local_position.x : 0.0f,
                 t ? t->local_position.y : 0.0f, t ? t->local_position.z : 0.0f,
                 t && t->parent && t->parent->game_object ? (" parent '" + t->parent->game_object->name + "'").c_str() : "", comps.c_str());
        }
    }
    return true;
}

void set_keep_field_results(bool keep) {
    g_keep_field_results = keep;
    if (!keep) std::unordered_map<const Object*, FieldReadResult>().swap(g_field_results);
}

const FieldReadResult* field_result(const Object* mb) {
    auto it = g_field_results.find(mb);
    return it == g_field_results.end() ? nullptr : &it->second;
}

int32_t execution_order(const MonoBehaviour* mb) {
    return mb ? mb->execution_order : 0;
}

void set_scene_load_mid_callback_for_test(SceneLoadMidCallbackForTest cb) { g_mid_callback_for_test = cb; }

void forget_scene_metadata(const Object* o) {
    if (!o) return;
    if (!g_field_results.empty()) g_field_results.erase(o);
}

void scene_metadata_memory(HeapBytes& field_results, HeapBytes& exec_order, size_t& field_result_count) {
    field_result_count = g_field_results.size();
    if (!g_field_results.empty() || g_field_results.bucket_count() > 0) {
        field_results.add(g_field_results.bucket_count() * sizeof(void*));
        for (const auto& kv : g_field_results) {
            field_results.add(sizeof(void*) + sizeof(std::pair<const Object* const, FieldReadResult>));
            field_results.add(string_heap_bytes(kv.second.summary));
            field_results.add(string_heap_bytes(kv.second.error));
        }
    }
    (void)exec_order;
}

}  // namespace radical::assets
