// Scene ownership: the loaded scenes and the active one, LoadScene / UnloadScene / MergeScenes and their async
// operations, the sceneLoaded / sceneUnloaded / activeSceneChanged events, DontDestroyOnLoad. Moved verbatim out
// of player.cpp.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "assets/scene.h"
#ifdef RADICAL_NAVMESH
#include "navigation/obstacle.h"
#include "navigation/scene.h"
#endif
#include "assets/settings.h"
#include "core/kernel_objects.h"
#include "core/log.h"
#include "core/profile.h"
#include "player/first_use.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "player/timing.h"
#include "render/camera.h"
#include "render/lightmap.h"
#include "render/objects.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/bundle.h"
#include "text/font.h"
#include "core/mutex.h"
#include "particles/particles.h"

namespace radical::player {

namespace {

// --- AsyncOperation & deferred scene loading ---------------------------------------------

// Unity's scene operations and ResourceRequests run in request order: a load held at 0.9 by
// allowSceneActivation = false blocks every operation queued after it. SceneManager.LoadScene
// (mustCompleteNextFrame) forces the operations before it, and itself, to finish on the next frame.
// Each one finishes at the start of a frame, before the Start pass, as in Unity (the async-op conformance probe): the
// scene's Awake/OnEnable and sceneLoaded (or its OnDisable/OnDestroy and sceneUnloaded), then the coroutines that yielded
// the operation, then AsyncOperation.completed, before the next operation runs.
enum class SceneOpKind { None, Load, Unload, Resource };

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
    std::string scene_path;
    std::string scene_file_name;
    int32_t scene_build_index = -1;
    int32_t scene_load_mode = 0;
    int32_t scene_bundle_instance_id = 0;
    std::weak_ptr<serialize::Bundle> scene_bundle_ref;
    int32_t scene_handle = 0;          // Unload: the scene
    int32_t pending_scene_handle = 0;  // Load: pre-registered pending Scene handle
    bool must_complete_next_frame = false;
    std::shared_ptr<void> payload;
    // Instance IDs of native Objects retained while this AsyncOperation exists (keeps pending & completed
    // AssetBundleRequest / ResourceRequest results alive across UnloadUnusedAssets until finalized).
    std::vector<int32_t> retained_object_ids;
};

AsyncOpCompletedObserver g_async_op_completed_observer = nullptr;

struct ResolvedSceneTarget {
    int32_t build_index = -1;
    std::string scene_path;
    std::string file_name;
    int32_t bundle_instance_id = 0;
    std::weak_ptr<serialize::Bundle> bundle_ref;
    bool valid() const { return build_index >= 0 || !file_name.empty(); }
};

int32_t load_resolved_scene(const ResolvedSceneTarget& target, int32_t load_mode, int32_t pending_handle);

platform::Mutex g_async_ops_mutex;
intptr_t g_next_async_op_id = 1;
std::unordered_map<intptr_t, std::shared_ptr<AsyncOpState>> g_async_ops;
std::vector<void*> g_async_op_handles_to_free;
std::deque<std::shared_ptr<AsyncOpState>> g_pending_scene_ops;  // request order

intptr_t register_async_op(const std::shared_ptr<AsyncOpState>& op) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    op->id = g_next_async_op_id++;
    g_async_ops[op->id] = op;
    if (!op->done) g_pending_scene_ops.push_back(op);
    return op->id;
}

void drain_async_op_handles() {
    std::vector<void*> to_free;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
        to_free.swap(g_async_op_handles_to_free);
    }
    for (void* h : to_free)
        if (h) il2cpp::il2cpp_gchandle_free(h);
}


void fire_async_op_completed(const std::shared_ptr<AsyncOpState>& op) {
    if (g_async_op_completed_observer && op) g_async_op_completed_observer(op->id);
    void* weak_h = nullptr;
    void* strong_h = nullptr;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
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
                managed::invoke_dn2cpp_delegate(del, "AsyncOperation.completed", self);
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
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
        h = op->strong_handle ? op->strong_handle : op->managed_handle;
    }
    if (Il2CppObject* self = h ? il2cpp::il2cpp_gchandle_get_target(h) : nullptr)
        resume_coroutines_waiting_on(self, where);
    fire_async_op_completed(op);
}

}  // namespace

void tick_async_scene_ops(const std::string& where, bool startup) {
    drain_async_op_handles();
    // Snapshot the exact pending operations present at the start of this tick by identity (not queue
    // length): if a callback synchronously completes another queued op via async_op_complete_now() or
    // enqueues new ops, already-completed ops are skipped and newly enqueued ops always wait for the
    // next frame. A mustCompleteNextFrame operation forces itself and every earlier op in this snapshot
    // through, past allowSceneActivation.
    std::vector<std::shared_ptr<AsyncOpState>> batch;
    size_t forced = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
        if (g_pending_scene_ops.empty()) return;
        batch.assign(g_pending_scene_ops.begin(), g_pending_scene_ops.end());
        for (size_t i = 0; i < batch.size(); ++i)
            if (batch[i]->must_complete_next_frame) forced = i + 1;
    }
    for (size_t i = 0; i < batch.size(); ++i) {
        const std::shared_ptr<AsyncOpState>& op = batch[i];
        const bool force = i < forced;
        SceneOpKind kind = SceneOpKind::None;
        ResolvedSceneTarget target;
        int32_t load_mode = 0, handle = 0, pending_handle = 0;
        bool already_handled = false;
        bool should_break = false;
        {
            std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
            if (op->done || g_pending_scene_ops.empty()) {
                already_handled = true;
            } else {
                auto pit = std::find_if(g_pending_scene_ops.begin(), g_pending_scene_ops.end(),
                                        [&](const std::shared_ptr<AsyncOpState>& q) { return q.get() == op.get(); });
                if (pit == g_pending_scene_ops.end()) {
                    already_handled = true;
                } else if (pit != g_pending_scene_ops.begin()) {
                    // Earlier operation still blocks the head of the queue.
                    should_break = true;
                } else if (startup && op->kind != SceneOpKind::Resource) {
                    // At boot, only the initial run of resource requests is eligible. Do not activate
                    // a queued scene early or let requests behind it skip the queue.
                    should_break = true;
                } else if (op->kind == SceneOpKind::Load && !force) {
                    if (!op->reached_head) {
                        op->reached_head = true;
                        op->progress = 0.9f;
                    }
                    if (!op->allow_scene_activation) {
                        should_break = true;  // held at 0.9: blocks every later operation
                    }
                }
                if (!already_handled && !should_break) {
                    kind = op->kind;
                    target.build_index = op->scene_build_index;
                    target.scene_path = op->scene_path;
                    target.file_name = op->scene_file_name;
                    target.bundle_instance_id = op->scene_bundle_instance_id;
                    target.bundle_ref = op->scene_bundle_ref;
                    load_mode = op->scene_load_mode;
                    handle = op->scene_handle;
                    pending_handle = op->pending_scene_handle;
                    g_pending_scene_ops.pop_front();
                }
            }
        }
        if (already_handled) continue;
        if (should_break) break;
        if (kind == SceneOpKind::Load) load_resolved_scene(target, load_mode, pending_handle);
        else if (kind == SceneOpKind::Unload) unload_scene_runtime(handle);
        {
            std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
            op->progress = 1.0f;
            op->done = true;
        }
        finish_scene_op(op, where);
    }
}

void collect_async_op_roots(std::vector<Object*>& out) {
    std::vector<int32_t> ids;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
        for (const auto& [op_id, op] : g_async_ops) {
            (void)op_id;
            if (!op || op->retained_object_ids.empty()) continue;
            ids.insert(ids.end(), op->retained_object_ids.begin(), op->retained_object_ids.end());
        }
    }
    for (int32_t id : ids) {
        if (Object* o = find_object(id)) out.push_back(o);
    }
}

void tick_async_scene_ops_for_test(const std::string& where, bool startup) {
    tick_async_scene_ops(where, startup);
}

void set_async_op_completed_observer_for_test(AsyncOpCompletedObserver observer) {
    g_async_op_completed_observer = observer;
}

namespace {

// --- Scene tracking ----------------------------------------------------------------------

}  // namespace

std::vector<SceneRecord> g_scenes;
int32_t g_active_scene_handle = 0;
// The active scene SceneManager.activeSceneChanged last reported (the boot scene counts as reported). Scene
// operations change g_active_scene_handle freely and notify_active_scene_changed() reports the net change once.
int32_t g_reported_active_scene = 0;
namespace {

// Nesting of Single scene loads: activeSceneChanged waits until the outermost one has unloaded the old scenes and run
// the new scene's Awake/OnEnable, so the intermediate old -> 0 is never reported; it then reports old -> new once,
// before sceneLoaded (Unity's order: Awake/OnEnable, activeSceneChanged, sceneLoaded, Start). Additive loads don't
// defer: a SetActiveScene in their Awake or sceneLoaded reports at once.
int g_active_scene_defer = 0;
}  // namespace

int32_t g_next_scene_handle = 0;

// Scenes being unloaded: a nested unload of one of them (from OnDisable/OnDestroy) does nothing.
std::unordered_set<int32_t> g_unloading_scenes;

// Instance ids of the objects a scene's file made besides GameObjects and components (meshes,
// materials, settings objects): the scene's unload reclaims them unless something outside still
// references them.
std::unordered_map<int32_t, std::vector<int32_t>> g_scene_standalone_ids;
namespace {

// Nesting of load_scene_runtime/unload_scene_runtime: the graveyard is freed when the outermost one
// ends outside any managed callback.
int g_scene_op_depth = 0;

struct SceneOpScope {
    SceneOpScope() { g_scene_op_depth++; }
    ~SceneOpScope() {
        if (--g_scene_op_depth == 0 && managed::dispatch_depth() == 0) {
            flush_graveyard_and_prune_ticks();
            particles::prune_system_config_cache();
        }
    }
};

void fire_active_scene_changed_event(int32_t prev_handle, int32_t next_handle);

}  // namespace

bool scene_is_loaded(int32_t handle) {
    if (handle <= 0 || g_unloading_scenes.count(handle)) return false;
    for (const SceneRecord& s : g_scenes)
        if (s.handle == handle && s.loaded) return true;
    return false;
}

namespace {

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

}  // namespace

void record_scene_standalone(int32_t handle, const std::vector<Object*>& objects,
                             const std::vector<GameObject*>& game_objects) {
    if (objects.empty()) return;
    std::vector<int32_t>& ids = g_scene_standalone_ids[handle];
    ids.reserve(ids.size() + objects.size());
    for (Object* o : objects) {
        if (!o || o->destroyed) continue;
        ids.push_back(o->instance_id);
        if (o->class_id == ClassID::LightmapSettings)
            render::add_scene_lightmaps(handle, *static_cast<render::LightmapSettings*>(o), game_objects);
    }
}

namespace {

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

std::string scene_name_from_path(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.size() > 6 && base.compare(base.size() - 6, 6, ".unity") == 0) base.resize(base.size() - 6);
    return base;
}

namespace {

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

ResolvedSceneTarget resolve_scene_target(const std::string& name_or_path, int32_t build_index) {
    ResolvedSceneTarget out;
    const int32_t idx = resolve_build_index(name_or_path, build_index);
    if (idx >= 0) {
        out.build_index = idx;
        out.file_name = "level" + std::to_string(idx);
        if (assets::is_open() && size_t(idx) < assets::settings().scenes.size())
            out.scene_path = assets::settings().scenes[size_t(idx)];
        else
            out.scene_path = name_or_path;
        return out;
    }
    if (!name_or_path.empty()) {
        assets::StreamedSceneMatch match;
        if (assets::find_streamed_scene(name_or_path, match)) {
            out.build_index = -1;
            out.scene_path = std::move(match.scene_path);
            out.file_name = std::move(match.file_name);
            if (match.bundle) {
                out.bundle_instance_id = match.bundle->instance_id;
                out.bundle_ref = match.bundle->bundle();
            }
            return out;
        }
    }
    return out;
}

SceneLoadedObserver g_scene_loaded_observer = nullptr;

}  // namespace

void fire_scene_loaded_event(int32_t scene_handle, int32_t load_mode) {
    if (g_scene_loaded_observer) g_scene_loaded_observer(scene_handle);
    Il2CppClass* sm = managed::find_class("UnityEngine.SceneManagement", "SceneManager");
    if (!sm) return;
    if (il2cpp::il2cpp_array_data_ptr != nullptr) {
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(sm, "sceneLoaded")) {
            Il2CppObject* del = nullptr;
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (del) managed::invoke_dn2cpp_delegate(del, "SceneManager.sceneLoaded", scene_handle, load_mode);
            return;
        }
    }
    if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(sm, "Internal_SceneLoaded", 2)) {
        void* args[2] = {&scene_handle, &load_mode};
        managed::invoke(m, nullptr, args, "SceneManager.Internal_SceneLoaded");
    }
}

namespace {

SceneUnloadedObserver g_scene_unloaded_observer = nullptr;

void fire_scene_unloaded_event(int32_t scene_handle) {
    if (g_scene_unloaded_observer) g_scene_unloaded_observer(scene_handle);
    Il2CppClass* sm = managed::find_class("UnityEngine.SceneManagement", "SceneManager");
    if (!sm) return;
    if (il2cpp::il2cpp_array_data_ptr != nullptr) {
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(sm, "sceneUnloaded")) {
            Il2CppObject* del = nullptr;
            il2cpp::il2cpp_field_static_get_value(f, &del);
            if (del) managed::invoke_dn2cpp_delegate(del, "SceneManager.sceneUnloaded", scene_handle);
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
            if (del) managed::invoke_dn2cpp_delegate(del, "SceneManager.activeSceneChanged", prev_handle, next_handle);
            return;
        }
    }
    if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(sm, "Internal_ActiveSceneChanged", 2)) {
        void* args[2] = {&prev_handle, &next_handle};
        managed::invoke(m, nullptr, args, "SceneManager.Internal_ActiveSceneChanged");
    }
}

}  // namespace

// --- Multi-scene & DontDestroyOnLoad -----------------------------------------------------

void dont_destroy_on_load(Object* obj) {
    if (!obj) return;
    GameObject* go = nullptr;
    if (obj->class_id == ClassID::GameObject) go = static_cast<GameObject*>(obj);
    else if (auto* c = fast_object_cast<Component>(obj)) go = c->game_object;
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

int32_t loaded_scene_count() {
    int32_t n = 0;
    for (const SceneRecord& s : g_scenes)
        if (s.loaded) n++;
    return n;
}

bool can_streamed_level_be_loaded(const std::string& name_or_path) {
    return resolve_scene_target(name_or_path, -1).valid();
}

bool can_streamed_level_be_loaded(int32_t build_index) {
    return resolve_build_index(std::string(), build_index) >= 0;
}

int32_t build_index_by_scene_path(const std::string& name_or_path) {
    return resolve_build_index(name_or_path, -1);
}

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
    if (!scene_is_loaded(handle)) return false;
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
    if (!go || (handle != -1 && !scene_is_loaded(handle))) return;
    if (Transform* t = go->transform(); t && t->parent) return;  // Unity only moves root GameObjects
    std::vector<GameObject*> tree;
    collect_hierarchy(go, tree);
    for (GameObject* g : tree) g->scene_handle = handle;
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
    std::snprintf(tail, sizeof tail, "', mode=%s) -> handle %d (%llu GameObjects, %llu scripts) ",
                  load_mode == 0 ? "Single" : "Additive", int(handle),
                  static_cast<unsigned long long>(game_objects), static_cast<unsigned long long>(scripts));
    const std::string at = frame >= 0 ? "[frame " + std::to_string(frame) + "]" : "[before frame 0]";
    return head + name + tail + at;
}

bool unload_scene_runtime(int32_t handle) {
    static profile::Counter* const c_unload = profile::counter("scene: unload");
    profile::Scope prof_unload(c_unload);
    auto it = std::find_if(g_scenes.begin(), g_scenes.end(), [&](const SceneRecord& s) { return s.handle == handle; });
    if (it == g_scenes.end() || !it->loaded) return false;
    // Re-entrant unload of the same scene (from its OnDisable/OnDestroy) is a no-op: one sceneUnloaded.
    if (!g_unloading_scenes.insert(handle).second) return false;
    SceneOpScope scope;
    std::string name = it->name;
    RLOG("scene", "UnloadScene(%d '%s')", handle, name.c_str());
    first_use::scene_unloaded(handle);
    std::vector<GameObject*> roots = scene_root_game_objects(handle);
    std::vector<int32_t> root_ids;
    root_ids.reserve(roots.size());
    const bool check_trivial_unload = skip_trivial_single_unload_enabled();
    size_t scene_go_count = 0;
    std::vector<GameObject*> outgoing_gos;
    {
        ObjectSnapshot all_gos = objects_of_class_raw(ClassID::GameObject);
        for (Object* o : all_gos) {
            auto* go = static_cast<GameObject*>(o);
            if (go && !go->persistent_asset && !go->destroying && go->scene_handle == handle) {
                scene_go_count++;
                if (check_trivial_unload && outgoing_gos.size() < 128) outgoing_gos.push_back(go);
            }
        }
    }
    const size_t standalone_count =
        g_scene_standalone_ids.count(handle) ? g_scene_standalone_ids[handle].size() : 0;
    // Only when opt-in trivial-unload deferral is enabled: check small outgoing scenes for heavy
    // persistent assets (RenderTexture, AudioClip, AudioSource, or >= 4 MiB Texture2D data).
    bool had_heavy_asset = false;
    if (check_trivial_unload && scene_go_count < 128 && standalone_count < 256) {
        constexpr size_t kHeavyAssetThresholdBytes = size_t(4) << 20;
        size_t est_bytes = 0;
        std::unordered_set<const Object*> seen_assets;
        auto count_tex = [&](const render::Texture* t) {
            if (!t || t->is_destroyed() || !seen_assets.insert(t).second) return;
            if (t->class_id == ClassID::RenderTexture) {
                had_heavy_asset = true;
                return;
            }
            if (t->class_id == ClassID::Texture2D) {
                const auto* t2 = static_cast<const render::Texture2D*>(t);
                int w = 0, h = 0;
                t2->sampled_size(w, h);
                if (w > 0 && h > 0) est_bytes += size_t(w) * size_t(h) * 4u;
            }
        };
        auto count_sheet = [&](const render::PropertySheet& sheet) {
            for (const auto& [id, pv] : sheet.all()) {
                (void)id;
                if (const render::Texture* t = pv.texture()) count_tex(t);
            }
        };
        auto count_mat = [&](const render::Material* m) {
            if (!m || m->is_destroyed() || !seen_assets.insert(m).second) return;
            count_sheet(m->props);
        };
        auto count_sprite = [&](const render::Sprite* sp) {
            if (!sp || sp->is_destroyed() || !seen_assets.insert(sp).second) return;
            count_tex(sp->texture);
            count_tex(sp->alpha_texture);
            for (const auto& st : sp->secondary_textures) count_tex(st.texture);
        };
        for (GameObject* go : outgoing_gos) {
            for (Component* c : go->components) {
                if (!c || c->is_destroyed()) continue;
                if (c->class_id == ClassID::SpriteRenderer) {
                    count_sprite(static_cast<const render::SpriteRenderer*>(c)->sprite);
                } else if (c->class_id == ClassID::SpriteMask) {
                    count_sprite(static_cast<const render::SpriteMask*>(c)->sprite);
                } else if (c->class_id == ClassID::Camera) {
                    if (const Object* tt = static_cast<const Camera*>(c)->target_texture; tt && !tt->is_destroyed()) {
                        if (tt->class_id == ClassID::RenderTexture || tt->class_id == ClassID::Texture2D)
                            count_tex(static_cast<const render::Texture*>(tt));
                    }
                } else if (c->class_id == ClassID::CanvasRenderer) {
                    if (const auto* d = static_cast<const render::CanvasRenderer*>(c)->data()) {
                        count_tex(d->texture);
                        count_tex(d->alpha_texture);
                        for (const auto& st : d->secondary_textures) count_tex(st.texture);
                        for (const render::Material* m : d->materials) count_mat(m);
                        for (const render::Material* m : d->pop_materials) count_mat(m);
                    }
                } else if (c->class_id == ClassID::AudioSource) {
                    had_heavy_asset = true;
                }
                if (class_is_renderer_base(c->class_id)) {
                    const auto* r = static_cast<const render::Renderer*>(c);
                    for (size_t i = 0; i < r->shared_material_count(); ++i) count_mat(r->shared_material(i));
                    for (size_t i = 0; i < r->material_count(); ++i) count_mat(r->active_material(i));
                    r->for_each_property_block(count_sheet);
                }
                if (had_heavy_asset || est_bytes >= kHeavyAssetThresholdBytes) break;
            }
            if (had_heavy_asset || est_bytes >= kHeavyAssetThresholdBytes) break;
        }
        if (!had_heavy_asset && est_bytes < kHeavyAssetThresholdBytes) {
            if (auto sit = g_scene_standalone_ids.find(handle); sit != g_scene_standalone_ids.end()) {
                for (int32_t id : sit->second) {
                    Object* o = find_object(id);
                    if (!o || o->is_destroyed()) continue;
                    if (o->class_id == ClassID::RenderTexture || o->class_id == ClassID::AudioClip) {
                        had_heavy_asset = true;
                        break;
                    }
                    if (o->class_id == ClassID::Texture2D) count_tex(static_cast<const render::Texture2D*>(o));
                    else if (o->class_id == ClassID::Sprite) count_sprite(static_cast<const render::Sprite*>(o));
                    else if (o->class_id == ClassID::Material) count_mat(static_cast<const render::Material*>(o));
                    if (had_heavy_asset || est_bytes >= kHeavyAssetThresholdBytes) break;
                }
            }
        }
        // Count scene-owned baked lightmaps BEFORE remove_scene_lightmaps(handle) drops them so a
        // tiny scene releasing the last reference to a large shared lightmap cannot skip cleanup.
        if (!had_heavy_asset && est_bytes < kHeavyAssetThresholdBytes) {
            for (const render::LightmapData& lm : render::lightmaps()) {
                if (lm.scene != handle) continue;
                count_tex(lm.color());
                count_tex(lm.direction());
                count_tex(lm.shadow_mask());
                if (had_heavy_asset || est_bytes >= kHeavyAssetThresholdBytes) break;
            }
        }
        if (est_bytes >= kHeavyAssetThresholdBytes) had_heavy_asset = true;
    }
    for (GameObject* root : roots) root_ids.push_back(root->instance_id);
    for (int32_t id : root_ids) {
        if (GameObject* root = live_game_object(id)) destroy_immediate(root, false, true);
    }
    // Also clean up any stray non-root objects whose scene_handle matches.
    std::vector<GameObject*> remaining = objects_of_class<GameObject>(ClassID::GameObject);
    std::vector<int32_t> rem_ids;
    for (GameObject* go : remaining) {
        if (!go->persistent_asset && !go->destroying && go->scene_handle == handle) rem_ids.push_back(go->instance_id);
    }
    for (int32_t id : rem_ids) {
        if (GameObject* go = live_game_object(id); go && go->scene_handle == handle) destroy_immediate(go, false, true);
    }
    note_scene_objects_unloaded(scene_go_count, standalone_count, had_heavy_asset);
    render::remove_scene_lightmaps(handle);
    reclaim_scene_standalone(handle);
#ifdef RADICAL_NAVMESH
    navigation::deactivate(handle);
    navigation::update_obstacles(0);  // sceneUnloaded can query surviving additive surfaces
#endif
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
    render::merge_scene_lightmaps(source, destination);
    return unload_scene_runtime(source);
}

int32_t scene_handle_by_name_or_index(const std::string& name_or_path, int32_t build_index) {
    // Only match loaded scenes (never pending LoadSceneAsync records) so UnloadScene / UnloadSceneAsync
    // by name, path, or build index reject pending scenes consistently with Unity.
    if (build_index >= 0) {
        for (const SceneRecord& s : g_scenes)
            if (s.loaded && s.build_index == build_index) return s.handle;
    }
    if (!name_or_path.empty()) {
        const std::string want = to_lower_ascii(name_or_path);
        for (const SceneRecord& s : g_scenes)
            if (s.loaded && to_lower_ascii(s.name) == want) return s.handle;
        for (const SceneRecord& s : g_scenes)
            if (s.loaded && to_lower_ascii(s.path) == want) return s.handle;
        const int32_t idx = resolve_build_index(name_or_path, -1);
        if (idx >= 0) {
            for (const SceneRecord& s : g_scenes)
                if (s.loaded && s.build_index == idx) return s.handle;
        }
    }
    return 0;
}

bool g_post_start_shader_warmup = false;
std::vector<PendingPostStartPrewarm> g_post_start_prewarms;
std::unordered_set<int32_t> g_post_start_dirty_ids;
bool g_post_start_dirty_overflow = false;

void queue_post_start_prewarm(int32_t scene_handle) {
    if (scene_handle <= 0) return;
    PendingPostStartPrewarm p;
    p.scene_handle = scene_handle;
    p.creation_watermark = next_object_creation();
    p.go_gen_watermark = class_generation(ClassID::GameObject);
    g_post_start_prewarms.push_back(p);
}

void note_post_start_dirty_object(int32_t instance_id) {
    if (instance_id == 0 || g_post_start_prewarms.empty()) return;
    if (g_post_start_dirty_ids.count(instance_id) != 0) return;
    constexpr size_t kMaxTrackedDirtyIds = 4096;
    if (g_post_start_dirty_ids.size() >= kMaxTrackedDirtyIds) {
        g_post_start_dirty_overflow = true;
        return;
    }
    g_post_start_dirty_ids.insert(instance_id);
}

void note_post_start_prewarm_dirty(const Object* obj) {
    if (!obj || obj->is_destroyed() || g_post_start_prewarms.empty()) return;
    note_post_start_dirty_object(obj->instance_id);
}

size_t flush_post_start_prewarms() {
    if (g_post_start_prewarms.empty()) {
        g_post_start_dirty_ids.clear();
        g_post_start_dirty_overflow = false;
        return 0;
    }
    std::vector<PendingPostStartPrewarm> pending;
    pending.swap(g_post_start_prewarms);
    std::unordered_set<int32_t> dirty_ids;
    dirty_ids.swap(g_post_start_dirty_ids);
    const bool overflowed = g_post_start_dirty_overflow;
    g_post_start_dirty_overflow = false;
    const uint64_t cur_go_gen = class_generation(ClassID::GameObject);
    size_t total_visited = 0;
    std::unordered_set<Object*> seen;
    std::vector<Object*> roots;
    for (const PendingPostStartPrewarm& p : pending) {
        if (!scene_is_loaded(p.scene_handle)) continue;
        if (overflowed) {
            // Preserve coverage of dirty destinations (including active DontDestroyOnLoad
            // SpriteRenderers/CanvasRenderers mutated after the 4096 cap was reached) alongside
            // the full scene prewarm fallback.
            seen.clear();
            roots.clear();
            for (int32_t id : dirty_ids) {
                Object* o = find_object(id);
                if (o && !o->is_destroyed() && seen.insert(o).second) roots.push_back(o);
            }
            {
                ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
                for (Object* o : gos) {
                    auto* go = static_cast<GameObject*>(o);
                    if (!go || go->is_destroyed() || go->persistent_asset) continue;
                    if (go->scene_handle == -1 && go->active_in_hierarchy() && seen.insert(go).second)
                        roots.push_back(go);
                }
            }
            const render::ScenePrewarmStats st = render::prewarm_scene_textures(p.scene_handle, nullptr, &roots);
            total_visited += st.objects_visited;
            continue;
        }
        seen.clear();
        roots.clear();
        auto add_root = [&](Object* o) {
            if (!o || o->is_destroyed()) return;
            if (o->class_id == ClassID::GameObject) {
                auto* go = static_cast<GameObject*>(o);
                if (!go->persistent_asset && go->scene_handle == -1) {
                    // DontDestroyOnLoad subtrees (e.g. a persistent preloader activated in Start)
                    // are outside p.scene_handle; include their hierarchy so prewarm_objects_textures
                    // walks children while still respecting active_in_hierarchy().
                    std::vector<GameObject*> tree;
                    collect_hierarchy(go, tree);
                    for (GameObject* node : tree) {
                        if (node && !node->is_destroyed() && seen.insert(node).second) roots.push_back(node);
                    }
                    return;
                }
            }
            if (seen.insert(o).second) roots.push_back(o);
        };
        for (int32_t id : dirty_ids) {
            Object* o = find_object(id);
            if (!o || o->is_destroyed()) continue;
            if (o->class_id == ClassID::GameObject) {
                auto* go = static_cast<GameObject*>(o);
                if (!go->persistent_asset && go->scene_handle != p.scene_handle && go->scene_handle != -1) continue;
            } else if (o->is_component()) {
                auto* c = static_cast<Component*>(o);
                if (c->game_object && !c->game_object->persistent_asset &&
                    c->game_object->scene_handle != p.scene_handle && c->game_object->scene_handle != -1)
                    continue;
            }
            add_root(o);
        }
        if (cur_go_gen != p.go_gen_watermark) {
            ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
            for (Object* o : gos) {
                auto* go = static_cast<GameObject*>(o);
                if (!go || go->is_destroyed() || go->persistent_asset) continue;
                if (static_cast<int32_t>(go->creation - p.creation_watermark) < 0) continue;
                if (go->scene_handle != p.scene_handle && go->scene_handle != -1) continue;
                add_root(go);
            }
        }
        if (roots.empty()) continue;
        const render::ScenePrewarmStats st = render::prewarm_objects_textures(roots, p.scene_handle);
        total_visited += st.objects_visited;
    }
    return total_visited;
}

size_t run_post_start_prewarm_for_test() { return flush_post_start_prewarms(); }

namespace {

// A scene load once its build index (or streamed-scene AssetBundle file) is known: the Single unload, the scene's
// objects (`fill`: assets::load_scene_file, or an empty scene for tests), Awake/OnEnable (then `after_awake`, tests
// only), activeSceneChanged, sceneLoaded. When `pending_handle > 0`, promotes the pre-registered pending SceneRecord
// in place so callers that captured the handle via GetSceneAt(sceneCount - 1) observe it transition to loaded.
int32_t run_scene_load(int32_t idx, const std::string& name_or_path, int32_t load_mode,
                       const std::function<bool(assets::LoadedScene&)>& fill,
                       const std::function<void(int32_t)>& after_awake, int32_t pending_handle = 0) {
    SceneOpScope scope;
    DeferActiveSceneChanged defer_active(load_mode == 0);
    bool unloaded_single_scenes = false;
    bool same_single_scene = false;
    if (load_mode == 0) {
        // LoadSceneMode.Single: unload all currently loaded scenes (DontDestroyOnLoad objects have handle -1;
        // never unload the pending SceneRecord for this load itself).
        std::vector<int32_t> to_unload;
        to_unload.reserve(g_scenes.size());
        size_t loaded_count = 0;
        const SceneRecord* single_prev = nullptr;
        for (const SceneRecord& s : g_scenes) {
            if (!s.loaded || s.handle == pending_handle) continue;
            loaded_count++;
            single_prev = &s;
            to_unload.push_back(s.handle);
        }
        if (loaded_count == 1 && single_prev) {
            if (idx >= 0) {
                same_single_scene = (single_prev->build_index == idx);
            } else if (!name_or_path.empty()) {
                same_single_scene = (to_lower_ascii(single_prev->path) == to_lower_ascii(name_or_path) ||
                                     to_lower_ascii(single_prev->name) == to_lower_ascii(scene_name_from_path(name_or_path)));
            }
        }
        for (int32_t h : to_unload) unload_scene_runtime(h);
        if (skip_trivial_single_unload_enabled()) {
            constexpr size_t kHeavyAssetThresholdBytes = size_t(4) << 20;
            size_t lm_bytes = 0;
            std::unordered_set<const render::Texture2D*> seen_lm;
            auto count_lm_tex = [&](const render::Texture2D* t) {
                if (!t || t->is_destroyed() || !seen_lm.insert(t).second) return;
                int w = 0, h = 0;
                t->sampled_size(w, h);
                if (w > 0 && h > 0) lm_bytes += size_t(w) * size_t(h) * 4u;
            };
            for (const render::LightmapData& lm : render::lightmaps()) {
                count_lm_tex(lm.color());
                count_lm_tex(lm.direction());
                count_lm_tex(lm.shadow_mask());
                if (lm_bytes >= kHeavyAssetThresholdBytes) {
                    note_scene_objects_unloaded(0, 0, /*had_heavy_asset=*/true);
                    break;
                }
            }
        }
        render::reset_lightmaps();
        unloaded_single_scenes = !to_unload.empty();
        // Free retired old-scene objects before allocating the new scene so same-scene reloads
        // (which defer unload_unused_assets until after fill) don't hold a 2x C-heap spike of
        // old+new scene objects across fill(loaded).
        if (unloaded_single_scenes && g_scene_op_depth == 1 && managed::dispatch_depth() == 0) {
            flush_graveyard_and_prune_ticks();
            particles::prune_system_config_cache();
        }
        // When transitioning to a different scene, reclaim unreferenced assets from the old scene(s)
        // before loading the new scene's meshes and textures to avoid a 2x peak memory spike.
        // Same-scene reloads keep the post-load path so identical level assets stay cached.
        // Trivial unloads (e.g. splash cards or loading screens with few objects) defer the full
        // sweep until the next substantial transition or cumulative cap is reached.
        if (unloaded_single_scenes && !same_single_scene) {
            size_t skip_gos = 0, skip_standalone = 0;
            uint32_t skip_created = 0, skip_streak = 0;
            if (should_skip_trivial_single_unload(skip_gos, skip_standalone, skip_created, skip_streak)) {
                RLOG("assets",
                     "UnloadUnusedAssets(LoadScene(Single)): skipped trivial unload "
                     "(gos=%zu, standalone=%zu, created=%u, live=%zu, streak=%u)",
                     skip_gos, skip_standalone, skip_created, live_object_count(), skip_streak);
            } else {
                unload_unused_assets("LoadScene(Single)");
            }
        }
    }
    if (idx >= 0 && assets::is_open() && size_t(idx) < assets::settings().scenes.size())
        first_use::scene_load_begin(scene_name_from_path(assets::settings().scenes[size_t(idx)]));
    else if (!name_or_path.empty())
        first_use::scene_load_begin(scene_name_from_path(name_or_path));
    // Free reloadable font buffers before loading the next scene (even if UnloadUnusedAssets was skipped).
    text::Font::evict_all_reloadable_faces();
    // Keep Bundle's decompressed block cache boosted through the entire scene-load frame (load_scene,
    // Awake/OnEnable, Resources.LoadAll, shader warmup, and texture prewarm), then restore steady-state
    // budget at frame end in stats.cpp.
    serialize::Bundle::boost_for_frame();
    assets::LoadedScene loaded;
    if (!fill(loaded)) {
        RERROR("scene", "LoadScene(%d '%s'): assets::load_scene failed", idx, name_or_path.c_str());
        if (pending_handle > 0) {
            g_scenes.erase(std::remove_if(g_scenes.begin(), g_scenes.end(),
                                          [pending_handle](const SceneRecord& s) { return s.handle == pending_handle; }),
                           g_scenes.end());
        }
        if (unloaded_single_scenes && same_single_scene) unload_unused_assets("LoadScene(Single)");
        return 0;
    }
    first_use::scene_objects_loaded();
    SceneRecord rec;
    rec.handle = pending_handle > 0 ? pending_handle : ++g_next_scene_handle;
    rec.build_index = idx;
    rec.path = loaded.path;
    rec.name = scene_name_from_path(loaded.path);
    rec.loaded = true;
    rec.loading = false;
    bool updated_pending = false;
    if (pending_handle > 0) {
        for (SceneRecord& s : g_scenes) {
            if (s.handle == pending_handle) {
                s = rec;
                updated_pending = true;
                break;
            }
        }
    }
    if (!updated_pending) g_scenes.push_back(rec);
    for (GameObject* go : loaded.game_objects) go->scene_handle = rec.handle;
    record_scene_standalone(rec.handle, loaded.standalone_objects, loaded.game_objects);
#ifdef RADICAL_NAVMESH
    navigation::update_obstacles(0);  // include the newly assigned scene before Awake queries
    navigation::activate(rec.handle, std::move(loaded.navmesh));
#endif
    if (unloaded_single_scenes && same_single_scene) unload_unused_assets("LoadScene(Single)");
    if (load_mode == 0 || !scene_is_loaded(g_active_scene_handle)) g_active_scene_handle = rec.handle;
    RLOG("scene", "%s",
         scene_load_log_line(idx, rec.name, load_mode, rec.handle, loaded.game_objects.size(), loaded.scripts.size(),
                             g_coro_frame)
             .c_str());
    // The Vita's kernel objects at each load: a count that grows from scene to scene is a leak (core/kernel_objects.h).
    if (const std::string k = platform::kernel_object_summary(); !k.empty())
        RLOG("mem", "scene '%s' loaded: %s", rec.name.c_str(), k.c_str());
    std::vector<int32_t> loaded_script_ids;
    loaded_script_ids.reserve(loaded.scripts.size());
    for (MonoBehaviour* mb : loaded.scripts) loaded_script_ids.push_back(mb->instance_id);
    for (int32_t id : loaded_script_ids) {
        if (MonoBehaviour* mb = live_mono_behaviour(id)) awake_and_enable(mb);
    }
    if (after_awake) after_awake(rec.handle);
    // Only subsequent Single loads send the legacy message. Like Awake and OnEnable it sees the
    // previous clock, before timeSinceLevelLoad and shader _Time reset, even while paused.
    if (load_mode == 0) {
        dispatch_on_level_was_loaded(rec.build_index);
        state.level_load_time = state.time;
    }
    // A Single load (or an additive load into an empty scene list) made this scene active: reported here, after
    // Awake/OnEnable and before sceneLoaded.
    defer_active.release();
    notify_active_scene_changed();
    fire_scene_loaded_event(rec.handle, load_mode);
    render::warmup_scene_shaders();
    render::prewarm_scene_tilemaps();
    render::prewarm_scene_textures(rec.handle, &loaded.game_objects, &loaded.standalone_objects);
    g_post_start_shader_warmup = true;
    queue_post_start_prewarm(rec.handle);
    timing::note_scene_load();
    return rec.handle;
}

int32_t load_resolved_scene(const ResolvedSceneTarget& target, int32_t load_mode, int32_t pending_handle) {
    auto discard_pending = [&]() {
        if (pending_handle > 0) {
            g_scenes.erase(std::remove_if(g_scenes.begin(), g_scenes.end(),
                                          [pending_handle](const SceneRecord& s) { return s.handle == pending_handle; }),
                           g_scenes.end());
        }
    };

    // Resolves the exact SerializedFile pinned to the originating AssetBundle instance AND
    // serialize::Bundle generation (or BuildSettings level file). Called both before run_scene_load()
    // (so an already-unloaded bundle fails before destroying outgoing Single-mode scenes) AND again
    // inside fill() AFTER outgoing scenes unload (so a reentrant OnDestroy / sceneUnloaded callback
    // calling AssetBundle.Unload(true) on the incoming bundle can never cause a UAF).
    auto resolve_exact_file = [&]() -> serialize::SerializedFile* {
        if (target.bundle_instance_id != 0) {
            auto* ab = fast_object_cast<AssetBundle>(find_object(target.bundle_instance_id));
            std::shared_ptr<serialize::Bundle> orig_bundle = target.bundle_ref.lock();
            if (!ab || ab->is_destroyed() || !orig_bundle || ab->bundle().get() != orig_bundle.get() ||
                !assets::is_open()) {
                return nullptr;
            }
            return assets::db().file_in_bundle(orig_bundle.get(), target.file_name);
        }
        return assets::is_open() ? assets::db().file(target.file_name) : nullptr;
    };

    if (!resolve_exact_file()) {
        if (target.bundle_instance_id != 0) {
            RERROR("scene", "LoadScene('%s'): originating AssetBundle is no longer loaded/mounted",
                   target.scene_path.c_str());
        } else {
            RERROR("scene", "LoadScene(%d '%s'): scene file '%s' not found", target.build_index,
                   target.scene_path.c_str(), target.file_name.c_str());
        }
        discard_pending();
        return 0;
    }

    const int32_t handle = run_scene_load(
        target.build_index, target.scene_path, load_mode,
        [&](assets::LoadedScene& loaded) {
            serialize::SerializedFile* exact_file = resolve_exact_file();
            if (!exact_file) {
                RERROR("scene", "LoadScene('%s'): scene file '%s' was unloaded during scene transition",
                       target.scene_path.c_str(), target.file_name.c_str());
                return false;
            }
            return assets::load_scene_file(exact_file, target.scene_path, loaded);
        },
        {}, pending_handle);
    // The scene's first-use list (player/first_use.h): loaded now, in the frame that is already the load's hitch.
    if (const SceneRecord* rec = handle > 0 ? find_scene(handle) : nullptr) first_use::scene_load_end(handle, rec->name);
    return handle;
}

}  // namespace

int32_t load_scene_runtime(const std::string& name_or_path, int32_t build_index, int32_t load_mode) {
    ResolvedSceneTarget target = resolve_scene_target(name_or_path, build_index);
    if (!target.valid()) {
        RWARN("scene", "LoadScene('%s', %d): scene not found in BuildSettings or mounted AssetBundles",
              name_or_path.c_str(), build_index);
        return 0;
    }
    return load_resolved_scene(target, load_mode, 0);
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
void set_scene_unloaded_observer_for_test(SceneUnloadedObserver observer) { g_scene_unloaded_observer = observer; }

intptr_t create_completed_async_op() {
    return register_async_op(std::make_shared<AsyncOpState>());
}

intptr_t queue_resource_request(int32_t retained_object_id) {
    auto op = std::make_shared<AsyncOpState>();
    op->kind = SceneOpKind::Resource;
    op->done = false;
    if (retained_object_id != 0) op->retained_object_ids.push_back(retained_object_id);
    // Decoding has finished (progress 1), but the main thread hasn't published completion.
    return register_async_op(op);
}

intptr_t queue_async_op_with_payload(std::shared_ptr<void> payload,
                                     std::vector<int32_t> retained_object_ids) {
    auto op = std::make_shared<AsyncOpState>();
    op->kind = SceneOpKind::Resource;
    op->done = false;
    op->payload = std::move(payload);
    op->retained_object_ids = std::move(retained_object_ids);
    return register_async_op(op);
}

std::shared_ptr<void> async_op_payload(intptr_t op_id) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->payload : nullptr;
}

void async_op_complete_now(intptr_t op_id) {
    std::shared_ptr<AsyncOpState> op;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
        auto it = g_async_ops.find(op_id);
        if (it == g_async_ops.end() || it->second->done) return;
        if (it->second->kind != SceneOpKind::Resource) return;
        op = it->second;
        for (auto pit = g_pending_scene_ops.begin(); pit != g_pending_scene_ops.end(); ++pit) {
            if (pit->get() == op.get()) {
                g_pending_scene_ops.erase(pit);
                break;
            }
        }
        op->progress = 1.0f;
        op->done = true;
    }
    if (op) finish_scene_op(op, "AsyncOperation.WaitForCompletion");
}

intptr_t queue_load_scene_async(const std::string& name_or_path, int32_t build_index, int32_t load_mode,
                                bool must_complete_next_frame) {
    ResolvedSceneTarget target = resolve_scene_target(name_or_path, build_index);
    if (!target.valid()) {
        RWARN("scene", "LoadSceneAsync('%s', %d): scene not found in BuildSettings or mounted AssetBundles",
              name_or_path.c_str(), build_index);
        return 0;
    }
    // Register a pending Scene handle immediately so SceneManager.GetSceneAt(SceneManager.sceneCount - 1)
    // returns the valid loading Scene handle before activation (required by Unity Addressables SceneProvider).
    SceneRecord pending;
    pending.handle = ++g_next_scene_handle;
    pending.build_index = target.build_index;
    pending.path = target.scene_path;
    pending.name = scene_name_from_path(target.scene_path);
    pending.loaded = false;
    pending.loading = true;
    g_scenes.push_back(pending);

    auto op = std::make_shared<AsyncOpState>();
    op->done = false;
    op->progress = 0.0f;
    op->allow_scene_activation = true;
    op->kind = SceneOpKind::Load;
    op->scene_name_or_path = name_or_path;
    op->scene_path = std::move(target.scene_path);
    op->scene_file_name = std::move(target.file_name);
    op->scene_build_index = target.build_index;
    op->scene_load_mode = load_mode;
    op->scene_bundle_instance_id = target.bundle_instance_id;
    op->scene_bundle_ref = std::move(target.bundle_ref);
    op->pending_scene_handle = pending.handle;
    op->must_complete_next_frame = must_complete_next_frame;
    return register_async_op(op);
}

intptr_t queue_unload_scene_async(int32_t handle) {
    if (!scene_is_loaded(handle)) return 0;
    for (const std::shared_ptr<AsyncOpState>& op : g_pending_scene_ops)
        if (op->kind == SceneOpKind::Unload && op->scene_handle == handle) return 0;  // already queued
    auto op = std::make_shared<AsyncOpState>();
    op->done = false;
    op->progress = 0.0f;
    op->kind = SceneOpKind::Unload;
    op->scene_handle = handle;
    return register_async_op(op);
}

void async_op_set_managed(intptr_t op_id, Il2CppObject* self) {
    void* new_h = self ? il2cpp::il2cpp_gchandle_new_weakref(self, false) : nullptr;
    void* new_strong = self ? il2cpp::il2cpp_gchandle_new(self, false) : nullptr;
    void* old_h = nullptr;
    void* old_strong = nullptr;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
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
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    if (it == g_async_ops.end()) return;
    for (void** h : {&it->second->managed_handle, &it->second->strong_handle}) {
        if (*h) g_async_op_handles_to_free.push_back(*h);
        *h = nullptr;
    }
    g_async_ops.erase(it);
}

bool async_op_is_done(intptr_t op_id) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->done : true;
}

float async_op_progress(intptr_t op_id) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->progress : 1.0f;
}

int32_t async_op_get_priority(intptr_t op_id) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->priority : 0;
}

void async_op_set_priority(intptr_t op_id, int32_t value) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    if (it != g_async_ops.end()) it->second->priority = value;
}

bool async_op_get_allow_activation(intptr_t op_id) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    return it != g_async_ops.end() ? it->second->allow_scene_activation : true;
}

void async_op_set_allow_activation(intptr_t op_id, bool value) {
    std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
    auto it = g_async_ops.find(op_id);
    if (it != g_async_ops.end()) it->second->allow_scene_activation = value;
}

}  // namespace radical::player
