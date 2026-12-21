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
#include "render/lightmap.h"
#include "render/scene_prewarm.h"
#include "render/shader.h"
#include "render/tilemap.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "core/mutex.h"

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
    int32_t scene_build_index = -1;
    int32_t scene_load_mode = 0;
    int32_t scene_handle = 0;  // Unload: the scene
    bool must_complete_next_frame = false;
};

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
                try {
                    invoke_dn2cpp_action1(del, self);
                } catch (...) {
                    managed::record_delegate_exception("AsyncOperation.completed");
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
    if (g_pending_scene_ops.empty()) return;
    // Only operations requested before this tick run now: ones queued by the Awake/sceneLoaded of a
    // load below wait for the next frame. A mustCompleteNextFrame operation forces itself and every
    // operation before it through, past allowSceneActivation.
    const size_t requested = g_pending_scene_ops.size();
    size_t forced = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
        for (size_t i = 0; i < requested; i++)
            if (g_pending_scene_ops[i]->must_complete_next_frame) forced = i + 1;
    }
    for (size_t processed = 0; processed < requested && !g_pending_scene_ops.empty(); processed++) {
        std::shared_ptr<AsyncOpState> op = g_pending_scene_ops.front();
        // At boot, only the initial run of resource requests is eligible. Do not activate
        // a queued scene early or let requests behind it skip the queue.
        if (startup && op->kind != SceneOpKind::Resource) break;
        const bool force = processed < forced;
        SceneOpKind kind;
        std::string name_or_path;
        int32_t build_index, load_mode, handle;
        {
            std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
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
        g_pending_scene_ops.pop_front();
        if (kind == SceneOpKind::Load) load_scene_runtime(name_or_path, build_index, load_mode);
        else if (kind == SceneOpKind::Unload) unload_scene_runtime(handle);
        {
            std::lock_guard<platform::Mutex> lock(g_async_ops_mutex);
            op->progress = 1.0f;
            op->done = true;
        }
        finish_scene_op(op, where);
    }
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
        if (--g_scene_op_depth == 0 && managed::dispatch_depth() == 0) flush_graveyard_and_prune_ticks();
    }
};

void fire_active_scene_changed_event(int32_t prev_handle, int32_t next_handle);

}  // namespace

bool scene_is_loaded(int32_t handle) {
    if (handle <= 0 || g_unloading_scenes.count(handle)) return false;
    for (const SceneRecord& s : g_scenes)
        if (s.handle == handle) return true;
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

}  // namespace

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
                    managed::record_delegate_exception("SceneManager.sceneLoaded");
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
            if (del) {
                try {
                    invoke_dn2cpp_scene_cb1(del, scene_handle);
                } catch (...) {
                    managed::record_delegate_exception("SceneManager.sceneUnloaded");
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
                    managed::record_delegate_exception("SceneManager.activeSceneChanged");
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

bool g_post_start_shader_warmup = false;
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

namespace {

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
        render::reset_lightmaps();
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
    record_scene_standalone(rec.handle, loaded.standalone_objects, loaded.game_objects);
#ifdef RADICAL_NAVMESH
    navigation::update_obstacles(0);  // include the newly assigned scene before Awake queries
    navigation::activate(rec.handle, std::move(loaded.navmesh));
#endif
    if (unloaded_single_scenes) unload_unused_assets("LoadScene(Single)");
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
    // Awake and OnEnable still see the previous level's clock. A Single load resets
    // timeSinceLevelLoad and shader _Time before activeSceneChanged, even while paused.
    if (load_mode == 0) state.level_load_time = state.time;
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
void set_scene_unloaded_observer_for_test(SceneUnloadedObserver observer) { g_scene_unloaded_observer = observer; }

intptr_t create_completed_async_op() {
    return register_async_op(std::make_shared<AsyncOpState>());
}

intptr_t queue_resource_request() {
    auto op = std::make_shared<AsyncOpState>();
    op->kind = SceneOpKind::Resource;
    op->done = false;
    // Decoding has finished (progress 1), but the main thread hasn't published completion.
    return register_async_op(op);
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
