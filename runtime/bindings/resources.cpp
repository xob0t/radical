// Resources, AsyncOperation, object lookup (FindObjectsByType, instance ids) and the
// non-render asset classes (TextAsset, AudioClip).
//
// Type filtering: a System.Type argument becomes its Il2CppClass; an object matches when its
// managed class is that class or derives from it. For objects not loaded yet (Resources) the
// class comes from the data: the engine class of its class id, or the MonoScript's class.
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "player/player.h"
#include "render/texture_pack.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

Il2CppClass* class_of(Il2CppReflectionType* type) {
    return type ? il2cpp::il2cpp_class_from_system_type(type) : nullptr;
}

Il2CppClass* class_of_object(Object* o) {
    Il2CppClass* k = o->managed_class.load(std::memory_order_acquire);
    if (!k) {
        k = assets::engine_class(assets::class_id_of(o));
        if (k) {
            Il2CppClass* expected = nullptr;
            if (!o->managed_class.compare_exchange_strong(expected, k, std::memory_order_acq_rel,
                                                          std::memory_order_acquire))
                k = expected;
        }
    }
    return k;
}

std::string normalize_resource_path(std::string p) {
    for (char& c : p)
        if (c == '\\') c = '/';
    while (!p.empty() && p.back() == '/') p.pop_back();
    return p;
}

// Resources.Load: the first object at `path` whose class matches. A Component type asked of a
// prefab finds the component on its root GameObject, as in Unity.
Object* load_resource(const std::string& raw_path, Il2CppClass* type) {
    if (!assets::is_open()) return nullptr;
    std::string path = normalize_resource_path(raw_path);
    std::vector<serialize::ObjectHandle> found = assets::db().find_resources(path);
    for (serialize::ObjectHandle h : found) {
        Il2CppClass* k = assets::managed_class_of(h);
        if (!type || managed::is_subclass(k, type)) return assets::load(h);
    }
    if (type && managed::is_subclass(type, managed::classes.component)) {
        for (serialize::ObjectHandle h : found) {
            if (h.info->class_id != int32_t(ClassID::GameObject)) continue;
            if (Component* c = player::get_component(dynamic_cast<GameObject*>(assets::load(h)), type)) return c;
        }
    }
    static int misses = 0;
    if (misses++ < 20)
        RWARN("resources", "Resources.Load(\"%s\", %s): %s", raw_path.c_str(),
              type ? managed::class_full_name(type).c_str() : "null",
              found.empty() ? "no such path" : "no object of that type at the path");
    return nullptr;
}

// A managed UnityEngine.Object[] (element type `type` when it is an Object class).
Il2CppArray* object_array(const std::vector<Object*>& objs, Il2CppClass* type) {
    Il2CppClass* elem = type && managed::is_subclass(type, managed::classes.object) ? type : managed::classes.object;
    std::vector<Il2CppObject*> wrappers;
    for (Object* o : objs)
        if (Il2CppObject* w = assets::managed(o)) wrappers.push_back(w);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, wrappers.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < wrappers.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wrappers[i]);
    return arr;
}

bool active_for_find(Object* o) {
    if (o->class_id == ClassID::GameObject) return player::active_in_hierarchy(static_cast<GameObject*>(o));
    if (auto* c = dynamic_cast<Component*>(o)) return c->game_object && player::active_in_hierarchy(c->game_object);
    return true;
}

// Scene objects: what FindObjectsByType sees. Assets (objects from non-scene files) are not.
bool is_scene_object(Object* o) {
    if (o->persistent_asset) return false;
    if (o->class_id == ClassID::GameObject) return true;
    if (auto* c = dynamic_cast<Component*>(o)) {
        if (!o->is_component()) return true;
        return c->game_object && !c->game_object->persistent_asset;
    }
    return true;
}

// --- AsyncOperation ----------------------------------------------------------------------------

// The native side of an AsyncOperation. Every operation here completes when it is created.
struct AsyncOp {
    bool done = true;
    float progress = 1.0f;
    int32_t priority = 0;
    bool allow_scene_activation = true;
    void* managed_handle = nullptr;  // weak: the managed object owns us (InternalDestroy)
};
std::mutex g_ops_mutex;
std::unordered_set<AsyncOp*> g_ops;

AsyncOp* new_op() {
    auto* op = new AsyncOp();
    std::lock_guard<std::mutex> lock(g_ops_mutex);
    g_ops.insert(op);
    return op;
}

AsyncOp* op_from(intptr_t p) {
    std::lock_guard<std::mutex> lock(g_ops_mutex);
    auto* op = reinterpret_cast<AsyncOp*>(p);
    return g_ops.count(op) ? op : nullptr;
}

}  // namespace

// --- Resources -----------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::Load_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, resources_load, (ManagedSpanWrapper* path, Il2CppReflectionType* type)) {
    return managed::return_object(load_resource(managed::to_utf8(path), class_of(type)));
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::LoadAsyncInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, resources_load_async, (ManagedSpanWrapper* path, Il2CppReflectionType* type)) {
    // Loads now; the managed ResourceRequest's asset getter calls Resources.Load, which then
    // finds the object cached.
    load_resource(managed::to_utf8(path), class_of(type));
    return reinterpret_cast<intptr_t>(new_op());
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::LoadAll_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              Il2CppArray*, resources_load_all, (ManagedSpanWrapper* path, Il2CppReflectionType* type)) {
    std::vector<Object*> out;
    Il2CppClass* want = class_of(type);
    if (assets::is_open()) {
        std::string p = normalize_resource_path(managed::to_utf8(path));
        std::vector<serialize::ObjectHandle> found = assets::db().find_resources_prefix(p);
        std::unordered_set<Object*> seen;
        for (serialize::ObjectHandle h : found) {
            Il2CppClass* k = assets::managed_class_of(h);
            if (!want || managed::is_subclass(k, want)) {
                if (Object* o = assets::load(h); o && seen.insert(o).second) out.push_back(o);
            } else if (managed::is_subclass(want, managed::classes.component) &&
                       h.info->class_id == int32_t(ClassID::GameObject)) {
                if (Component* c = player::get_component(dynamic_cast<GameObject*>(assets::load(h)), want);
                    c && seen.insert(c).second)
                    out.push_back(c);
            }
        }
    }
    return object_array(out, managed::classes.object);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::FindObjectsOfTypeAll(System.Type)", Il2CppArray*,
              resources_find_objects_of_type_all, (Il2CppReflectionType* type)) {
    Il2CppClass* k = class_of(type);
    const ObjectSnapshot snap = all_objects();
    std::vector<Object*> out;
    for (Object* o : snap)
        if (managed::is_subclass(class_of_object(o), k)) out.push_back(o);
    return object_array(out, k);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::UnloadAsset_Injected(System.IntPtr)", void, resources_unload_asset,
              (intptr_t asset)) {
    // Unity frees the asset's data and reloads it on next use. Ours stays loaded.
    static bool logged = false;
    if (!logged) {
        logged = true;
        Object* o = object_from_ptr(asset);
        RLOG("resources", "Resources.UnloadAsset(%s): assets stay loaded (logged once)", o ? o->name.c_str() : "null");
    }
}

RADICAL_ICALL("UnityEngine.Resources::UnloadUnusedAssets_Injected()", intptr_t, resources_unload_unused, ()) {
    return reinterpret_cast<intptr_t>(new_op());
}

// --- AsyncOperation ------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.AsyncOperation::InternalSetManagedObject(System.IntPtr,UnityEngine.AsyncOperation)", void,
              async_set_managed, (intptr_t ptr, Il2CppObject* self)) {
    if (AsyncOp* op = op_from(ptr)) {
        if (op->managed_handle) il2cpp::il2cpp_gchandle_free(op->managed_handle);
        op->managed_handle = self ? il2cpp::il2cpp_gchandle_new_weakref(self, false) : nullptr;
    }
}

RADICAL_ICALL("UnityEngine.AsyncOperation::InternalDestroy(System.IntPtr)", void, async_destroy, (intptr_t ptr)) {
    AsyncOp* op = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ops_mutex);
        op = reinterpret_cast<AsyncOp*>(ptr);
        if (!g_ops.erase(op)) return;
    }
    if (op->managed_handle) il2cpp::il2cpp_gchandle_free(op->managed_handle);
    delete op;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_isDone_Injected(System.IntPtr)", bool, async_is_done, (intptr_t ptr)) {
    AsyncOp* op = op_from(ptr);
    return op ? op->done : true;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_progress_Injected(System.IntPtr)", float, async_progress, (intptr_t ptr)) {
    AsyncOp* op = op_from(ptr);
    return op ? op->progress : 1.0f;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_priority_Injected(System.IntPtr)", int32_t, async_get_priority,
              (intptr_t ptr)) {
    AsyncOp* op = op_from(ptr);
    return op ? op->priority : 0;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::set_priority_Injected(System.IntPtr,System.Int32)", void, async_set_priority,
              (intptr_t ptr, int32_t value)) {
    if (AsyncOp* op = op_from(ptr)) op->priority = value;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_allowSceneActivation_Injected(System.IntPtr)", bool,
              async_get_allow_activation, (intptr_t ptr)) {
    AsyncOp* op = op_from(ptr);
    return op ? op->allow_scene_activation : true;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::set_allowSceneActivation_Injected(System.IntPtr,System.Boolean)", void,
              async_set_allow_activation, (intptr_t ptr, bool value)) {
    if (AsyncOp* op = op_from(ptr)) op->allow_scene_activation = value;
}

// --- Object lookup -----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Object::FindObjectsByType(System.Type,UnityEngine.FindObjectsInactive,UnityEngine.FindObjectsSortMode)",
              Il2CppArray*, object_find_objects_by_type,
              (Il2CppReflectionType* type, int32_t find_inactive, int32_t sort_mode)) {
    // FindObjectsInactive: 0 Exclude, 1 Include. FindObjectsSortMode: 0 None, 1 InstanceID.
    Il2CppClass* k = class_of(type);
    const ObjectSnapshot snap = all_objects();
    std::vector<Object*> out;
    for (Object* o : snap) {
        if (!managed::is_subclass(class_of_object(o), k) || !is_scene_object(o)) continue;
        if (find_inactive == 0 && !active_for_find(o)) continue;
        out.push_back(o);
    }
    if (sort_mode == 1)
        std::stable_sort(out.begin(), out.end(), [](Object* a, Object* b) { return a->instance_id < b->instance_id; });
    return object_array(out, k);
}

RADICAL_ICALL("UnityEngine.Object::FindObjectsOfType(System.Type,System.Boolean)", Il2CppArray*,
              object_find_objects_of_type, (Il2CppReflectionType* type, bool include_inactive)) {
    return object_find_objects_by_type(type, include_inactive ? 1 : 0, 1);
}

RADICAL_ICALL("UnityEngine.Object::ForceLoadFromInstanceID_Injected(System.Int32)", intptr_t, object_force_load,
              (int32_t instance_id)) {
    return managed::return_object(find_object(instance_id));
}

RADICAL_ICALL("UnityEngine.Object::ToString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              object_to_string, (intptr_t self, ManagedSpanWrapper* ret)) {
    Object* o = object_from_ptr(self);
    std::string s;
    if (o) s = o->name + " (" + managed::class_full_name(class_of_object(o)) + ")";
    managed::set_out_string(ret, s);
}

// --- TextAsset -------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.TextAsset::get_bytes_Injected(System.IntPtr)", Il2CppArray*, text_asset_get_bytes,
              (intptr_t self)) {
    static Il2CppClass* byte_class = managed::find_class("System", "Byte");
    auto* t = object_cast<TextAsset>(self);
    size_t n = t ? t->byte_size() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(byte_class, n);
    if (n && arr) {
        void* dst = managed::array_data(arr);
        if (!t->read_bytes(dst, n)) std::memset(dst, 0, n);
        // LoadImage on these bytes then finds their TextAsset without comparing them (render/texture_pack.h).
        render::texture_pack::note_text_asset_bytes(dst, n, t);
    }
    return arr;
}

RADICAL_ICALL("UnityEngine.TextAsset::Internal_CreateInstance_Injected(UnityEngine.TextAsset,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, text_asset_create, (Il2CppObject* self, ManagedSpanWrapper* text)) {
    auto* t = new TextAsset();
    t->bytes = managed::to_utf8(text);
    managed::bind_wrapper(t, self);
}

// --- AudioClip (data only) -------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.AudioClip::get_length_Injected(System.IntPtr)", float, audio_clip_get_length, (intptr_t self)) {
    auto* c = object_cast<AudioClip>(self);
    return c ? c->length : 0.0f;
}

// The other AudioClip properties (samples, channels, frequency, loadType, ambisonic) are in the
// native AudioClip; this binary has no icalls for them.

// --- SceneManager & Scene --------------------------------------------------------------------------

namespace {

struct LoadSceneParameters {
    int32_t load_scene_mode;
    int32_t local_physics_mode;
};

}  // namespace

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::GetNumScenesInBuildSettings()", int32_t,
              scene_api_num_build_scenes, ()) {
    return assets::is_open() ? int32_t(assets::settings().scenes.size()) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::GetSceneByBuildIndex_Injected(System.Int32,UnityEngine.SceneManagement.Scene&)",
              void, scene_api_get_by_build_index, (int32_t build_index, int32_t* ret)) {
    *ret = player::scene_by_build_index(build_index);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::LoadSceneAsyncNameIndexInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,UnityEngine.SceneManagement.LoadSceneParameters&,System.Boolean)",
              intptr_t, scene_api_load_scene_async,
              (ManagedSpanWrapper* scene_name, int32_t scene_build_index, LoadSceneParameters* params,
               bool must_complete_next_frame)) {
    int32_t mode = params ? params->load_scene_mode : 0;
    player::load_scene_runtime(managed::to_utf8(scene_name), scene_build_index, mode);
    return reinterpret_cast<intptr_t>(new_op());
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::UnloadSceneNameIndexInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Boolean,UnityEngine.SceneManagement.UnloadSceneOptions,System.Boolean&)",
              intptr_t, scene_api_unload_scene_name_index,
              (ManagedSpanWrapper* scene_name, int32_t scene_build_index, bool immediately, int32_t options,
               bool* out_success)) {
    bool ok = player::unload_scene_by_name_or_index(managed::to_utf8(scene_name), scene_build_index);
    if (out_success) *out_success = ok;
    return ok ? reinterpret_cast<intptr_t>(new_op()) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::get_sceneCount()", int32_t, scene_manager_count, ()) {
    return player::scene_count();
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::get_loadedSceneCount()", int32_t, scene_manager_loaded_count,
              ()) {
    return player::scene_count();
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetActiveScene_Injected(UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_active, (int32_t* ret)) {
    *ret = player::active_scene_handle();
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::SetActiveScene_Injected(UnityEngine.SceneManagement.Scene&)",
              bool, scene_manager_set_active, (int32_t* scene)) {
    return scene && player::set_active_scene(*scene);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::CanSetAsActiveScene_Injected(UnityEngine.SceneManagement.Scene&)",
              bool, scene_manager_can_set_active, (int32_t* scene)) {
    return scene && *scene > 0 && player::find_scene(*scene) != nullptr;
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetSceneByPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_by_path, (ManagedSpanWrapper* path, int32_t* ret)) {
    *ret = player::scene_by_path(managed::to_utf8(path));
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetSceneByName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_by_name, (ManagedSpanWrapper* name, int32_t* ret)) {
    *ret = player::scene_by_name(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetSceneAt_Injected(System.Int32,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_at, (int32_t index, int32_t* ret)) {
    *ret = player::scene_at(index);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::UnloadSceneInternal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.SceneManagement.UnloadSceneOptions)",
              bool, scene_manager_unload_internal, (int32_t* scene, int32_t options)) {
    return scene && player::unload_scene_runtime(*scene);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::UnloadSceneAsyncInternal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.SceneManagement.UnloadSceneOptions)",
              intptr_t, scene_manager_unload_async_internal, (int32_t* scene, int32_t options)) {
    bool ok = scene && player::unload_scene_runtime(*scene);
    return ok ? reinterpret_cast<intptr_t>(new_op()) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::MoveGameObjectToScene_Injected(System.IntPtr,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_move_go, (intptr_t go, int32_t* scene)) {
    if (scene) player::move_game_object_to_scene(object_cast<GameObject>(go), *scene);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::IsValidInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              bool, scene_is_valid, (int32_t* handle)) {
    return handle && player::find_scene(*handle) != nullptr;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetPathInternal_Injected(UnityEngine.SceneManagement.SceneHandle&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_get_path, (int32_t* handle, ManagedSpanWrapper* ret)) {
    const player::SceneRecord* s = handle ? player::find_scene(*handle) : nullptr;
    managed::set_out_string(ret, s ? s->path : std::string());
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetNameInternal_Injected(UnityEngine.SceneManagement.SceneHandle&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_get_name, (int32_t* handle, ManagedSpanWrapper* ret)) {
    const player::SceneRecord* s = handle ? player::find_scene(*handle) : nullptr;
    managed::set_out_string(ret, s ? s->name : std::string());
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetIsLoadedInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              bool, scene_get_is_loaded, (int32_t* handle)) {
    const player::SceneRecord* s = handle ? player::find_scene(*handle) : nullptr;
    return s && s->loaded;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetLoadingStateInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              int32_t, scene_get_loading_state, (int32_t* handle)) {
    const player::SceneRecord* s = handle ? player::find_scene(*handle) : nullptr;
    return (s && s->loaded) ? 2 : 0;  // LoadingState.Loaded = 2
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetBuildIndexInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              int32_t, scene_get_build_index, (int32_t* handle)) {
    const player::SceneRecord* s = handle ? player::find_scene(*handle) : nullptr;
    return s ? s->build_index : -1;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetRootCountInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              int32_t, scene_get_root_count, (int32_t* handle)) {
    return handle ? int32_t(player::scene_root_game_objects(*handle).size()) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetRootGameObjectsInternal_Injected(UnityEngine.SceneManagement.SceneHandle&,System.Object)",
              void, scene_get_root_game_objects, (int32_t* handle, Il2CppObject* result_list)) {
    if (!handle || !result_list) return;
    std::vector<GameObject*> roots = player::scene_root_game_objects(*handle);
    Il2CppClass* list_class = il2cpp::il2cpp_object_get_class(result_list);
    FieldInfo* items_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_items");
    FieldInfo* size_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_size");
    if (!items_f || !size_f) return;
    std::vector<Il2CppObject*> wrappers;
    wrappers.reserve(roots.size());
    for (GameObject* go : roots)
        if (Il2CppObject* w = managed::wrapper_of(go)) wrappers.push_back(w);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(managed::classes.game_object, wrappers.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < wrappers.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wrappers[i]);
    auto* lb = reinterpret_cast<uint8_t*>(result_list);
    managed::store_ref(result_list, lb + il2cpp::il2cpp_field_get_offset(items_f), reinterpret_cast<Il2CppObject*>(arr));
    int32_t sz = int32_t(wrappers.size());
    std::memcpy(lb + il2cpp::il2cpp_field_get_offset(size_f), &sz, sizeof sz);
}
