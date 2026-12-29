// UnityEngine.AssetBundle, AssetBundleCreateRequest, AssetBundleRequest, AssetBundleUnloadOperation,
// UnityEngine.Caching / Cache, and core boot icalls (Application streamed levels & loading priority,
// GarbageCollector, Profiler memory queries). Compiled unconditionally for PC, Linux, Switch, and PS Vita.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "assets/asset_bundle.h"
#include "assets/assets.h"
#include "bindings/marshal.h"
#include "core/log.h"
#include "core/mutex.h"
#include "core/object.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;
using bindings::BlittableArrayWrapper;
using bindings::class_of;
using managed::ManagedSpanWrapper;

namespace {

// --- Helpers -----------------------------------------------------------------------------

FieldInfo* async_operation_ptr_field() {
    auto* cls = managed::find_class("UnityEngine", "AsyncOperation");
    return cls ? il2cpp::il2cpp_class_get_field_from_name(cls, "m_Ptr") : nullptr;
}

intptr_t operation_id_of(Il2CppObject* self) {
    intptr_t id = 0;
    if (auto* field = async_operation_ptr_field(); self && field) il2cpp::il2cpp_field_get_value(self, field, &id);
    return id;
}

template <class Start>
Il2CppObject* make_operation_wrapper(const char* class_name, Start start) {
    auto* field = async_operation_ptr_field();
    auto* cls = managed::find_class("UnityEngine", class_name);
    if (!field || !cls) return nullptr;
    Il2CppObject* wrapper = il2cpp::il2cpp_object_new(cls);
    if (!wrapper) return nullptr;
    intptr_t id = start();
    if (!id) return nullptr;
    std::memcpy(reinterpret_cast<uint8_t*>(wrapper) + il2cpp::il2cpp_field_get_offset(field), &id, sizeof id);
    player::async_op_set_managed(id, wrapper);
    return wrapper;
}

Il2CppArray* managed_object_array(const std::vector<Object*>& objs, Il2CppClass* elem_class) {
    Il2CppClass* elem = elem_class ? elem_class : managed::classes.object;
    if (!elem) return nullptr;
    std::vector<Il2CppObject*> wrappers;
    wrappers.reserve(objs.size());
    for (Object* o : objs)
        if (Il2CppObject* w = assets::managed(o)) wrappers.push_back(w);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, wrappers.size());
    if (!arr) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < wrappers.size(); ++i)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wrappers[i]);
    return arr;
}

// Payloads stored on AsyncOpState (freed automatically by async_op_destroy).
// Store instance_ids rather than raw Object* so destroyed objects never dangle.
struct BundleCreateOpPayload {
    int32_t bundle_instance_id = 0;
};

struct BundleRequestOpPayload {
    std::vector<int32_t> asset_instance_ids;
};

intptr_t start_load_from_file_async(const std::string& path, uint32_t crc, uint64_t offset) {
    AssetBundle* ab = assets::load_asset_bundle_from_file(path, crc, offset);
    auto payload = std::make_shared<BundleCreateOpPayload>();
    std::vector<int32_t> roots;
    if (ab) {
        payload->bundle_instance_id = ab->instance_id;
        roots.push_back(ab->instance_id);
    }
    return player::queue_async_op_with_payload(std::move(payload), std::move(roots));
}

intptr_t start_load_from_memory_async(const uint8_t* data, size_t size, uint32_t crc) {
    AssetBundle* ab = assets::load_asset_bundle_from_memory(data, size, crc);
    auto payload = std::make_shared<BundleCreateOpPayload>();
    std::vector<int32_t> roots;
    if (ab) {
        payload->bundle_instance_id = ab->instance_id;
        roots.push_back(ab->instance_id);
    }
    return player::queue_async_op_with_payload(std::move(payload), std::move(roots));
}

intptr_t start_load_asset_async(AssetBundle* ab, const std::string& name, Il2CppClass* type, bool with_sub_assets) {
    auto payload = std::make_shared<BundleRequestOpPayload>();
    if (ab && !ab->is_destroyed()) {
        if (with_sub_assets) {
            std::vector<Object*> objs = ab->load_asset_with_sub_assets(name, type);
            payload->asset_instance_ids.reserve(objs.size());
            for (Object* o : objs)
                if (o) payload->asset_instance_ids.push_back(o->instance_id);
        } else {
            if (Object* o = ab->load_asset(name, type)) payload->asset_instance_ids.push_back(o->instance_id);
        }
    }
    std::vector<int32_t> roots = payload->asset_instance_ids;
    return player::queue_async_op_with_payload(std::move(payload), std::move(roots));
}

Object* complete_and_get_bundle(intptr_t op_id) {
    player::async_op_complete_now(op_id);
    auto payload = std::static_pointer_cast<BundleCreateOpPayload>(player::async_op_payload(op_id));
    if (!payload || payload->bundle_instance_id == 0) return nullptr;
    return find_object(payload->bundle_instance_id);
}

Object* complete_and_get_first_asset(intptr_t op_id) {
    player::async_op_complete_now(op_id);
    auto payload = std::static_pointer_cast<BundleRequestOpPayload>(player::async_op_payload(op_id));
    if (!payload || payload->asset_instance_ids.empty()) return nullptr;
    return find_object(payload->asset_instance_ids[0]);
}

std::vector<Object*> complete_and_get_all_assets(intptr_t op_id) {
    player::async_op_complete_now(op_id);
    std::vector<Object*> out;
    auto payload = std::static_pointer_cast<BundleRequestOpPayload>(player::async_op_payload(op_id));
    if (!payload) return out;
    out.reserve(payload->asset_instance_ids.size());
    for (int32_t id : payload->asset_instance_ids)
        if (Object* o = find_object(id)) out.push_back(o);
    return out;
}

// --- UnityEngine.Caching / UnityEngine.Cache local state ---------------------------------

struct UnityCache {
    int32_t handle = -1;
};
static_assert(sizeof(UnityCache) == 4, "UnityEngine.Cache layout");

struct UnityHash128 {
    uint64_t u64_0 = 0;
    uint64_t u64_1 = 0;
};
static_assert(sizeof(UnityHash128) == 16, "UnityEngine.Hash128 layout");

struct CacheRecord {
    int32_t handle = 0;
    std::string path;
    int32_t expiration_delay = 150 * 24 * 3600;  // Unity default: 150 days
    int64_t max_bytes = int64_t(4) << 30;        // 4 GiB default
    bool is_readonly = false;
    bool valid = true;
};

platform::Mutex g_cache_mutex;
std::vector<CacheRecord> g_caches;
int32_t g_current_write_cache = 0;
bool g_cache_compression_enabled = true;

std::string normalize_cache_path(std::string p) {
    for (char& c : p) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

void ensure_default_cache_locked() {
    if (!g_caches.empty()) return;
    CacheRecord def;
    def.handle = 0;
    def.path = player::state.temporary_cache_path;
    def.valid = true;
    g_caches.push_back(std::move(def));
    g_current_write_cache = 0;
}

CacheRecord* find_cache_locked(int32_t handle) {
    ensure_default_cache_locked();
    for (CacheRecord& c : g_caches)
        if (c.valid && c.handle == handle) return &c;
    return nullptr;
}

int32_t get_cache_by_path_impl(const std::string& raw_path) {
    const std::string want = normalize_cache_path(raw_path);
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    ensure_default_cache_locked();
    for (const CacheRecord& c : g_caches) {
        if (c.valid && normalize_cache_path(c.path) == want) return c.handle;
    }
    return -1;
}

int32_t add_cache_impl(const std::string& raw_path, bool is_readonly) {
    const std::string want = normalize_cache_path(raw_path);
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    ensure_default_cache_locked();
    for (const CacheRecord& c : g_caches) {
        if (c.valid && normalize_cache_path(c.path) == want) return c.handle;
    }
    CacheRecord rec;
    rec.handle = int32_t(g_caches.size());
    rec.path = raw_path;
    rec.is_readonly = is_readonly;
    rec.valid = true;
    g_caches.push_back(std::move(rec));
    return g_caches.back().handle;
}

int32_t cache_index_locked(int32_t handle) {
    ensure_default_cache_locked();
    int32_t idx = 0;
    for (const CacheRecord& c : g_caches) {
        if (!c.valid) continue;
        if (c.handle == handle) return idx;
        ++idx;
    }
    return -1;
}

// --- Boot state (Application priority & GarbageCollector mode) ---------------------------

std::atomic<int32_t> g_bg_loading_priority{2};  // ThreadPriority.Normal = 2
platform::Mutex g_gc_mode_mutex;
int32_t g_gc_mode = 1;  // GarbageCollector.Mode: 0 Disabled, 1 Enabled, 2 Manual

}  // namespace

// --- UnityEngine.AssetBundle -------------------------------------------------------------

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromFile_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32,System.UInt64)",
              intptr_t, assetbundle_load_from_file, (ManagedSpanWrapper* path, uint32_t crc, uint64_t offset)) {
    return managed::return_object(assets::load_asset_bundle_from_file(managed::to_utf8(path), crc, offset));
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromFile_Internal(System.String,System.UInt32,System.UInt64)",
              Il2CppObject*, assetbundle_load_from_file_direct,
              (Il2CppString* path, uint32_t crc, uint64_t offset)) {
    return assets::managed(assets::load_asset_bundle_from_file(managed::to_utf8(path), crc, offset));
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromFileAsync_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32,System.UInt64)",
              intptr_t, assetbundle_load_from_file_async, (ManagedSpanWrapper* path, uint32_t crc, uint64_t offset)) {
    return start_load_from_file_async(managed::to_utf8(path), crc, offset);
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromFileAsync_Internal(System.String,System.UInt32,System.UInt64)",
              Il2CppObject*, assetbundle_load_from_file_async_direct,
              (Il2CppString* path, uint32_t crc, uint64_t offset)) {
    return make_operation_wrapper("AssetBundleCreateRequest",
                                  [&] { return start_load_from_file_async(managed::to_utf8(path), crc, offset); });
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromMemory_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32)",
              intptr_t, assetbundle_load_from_memory, (ManagedSpanWrapper* binary, uint32_t crc)) {
    if (!binary || !binary->begin || binary->length <= 0) return 0;
    return managed::return_object(
        assets::load_asset_bundle_from_memory(static_cast<const uint8_t*>(binary->begin), size_t(binary->length), crc));
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromMemory_Internal(System.Byte[],System.UInt32)", Il2CppObject*,
              assetbundle_load_from_memory_direct, (Il2CppArray* binary, uint32_t crc)) {
    if (!binary) return nullptr;
    const size_t len = il2cpp::il2cpp_array_length(binary);
    const auto* ptr = static_cast<const uint8_t*>(managed::array_data(binary));
    if (!ptr || len == 0) return nullptr;
    return assets::managed(assets::load_asset_bundle_from_memory(ptr, len, crc));
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromMemoryAsync_Internal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.UInt32)",
              intptr_t, assetbundle_load_from_memory_async, (ManagedSpanWrapper* binary, uint32_t crc)) {
    const uint8_t* ptr = (binary && binary->begin && binary->length > 0) ? static_cast<const uint8_t*>(binary->begin) : nullptr;
    const size_t len = ptr ? size_t(binary->length) : 0;
    return start_load_from_memory_async(ptr, len, crc);
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadFromMemoryAsync_Internal(System.Byte[],System.UInt32)", Il2CppObject*,
              assetbundle_load_from_memory_async_direct, (Il2CppArray* binary, uint32_t crc)) {
    return make_operation_wrapper("AssetBundleCreateRequest", [&] {
        const size_t len = binary ? il2cpp::il2cpp_array_length(binary) : 0;
        const auto* ptr = (binary && len > 0) ? static_cast<const uint8_t*>(managed::array_data(binary)) : nullptr;
        return start_load_from_memory_async(ptr, len, crc);
    });
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAsset_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, assetbundle_load_asset,
              (intptr_t self, ManagedSpanWrapper* name, Il2CppReflectionType* type)) {
    auto* ab = object_cast<AssetBundle>(self);
    return ab ? managed::return_object(ab->load_asset(managed::to_utf8(name), class_of(type))) : 0;
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAsset_Internal(System.String,System.Type)", Il2CppObject*,
              assetbundle_load_asset_direct, (Il2CppObject* self, Il2CppString* name, Il2CppReflectionType* type)) {
    auto* ab = object_cast<AssetBundle>(managed::cached_ptr(self));
    return ab ? assets::managed(ab->load_asset(managed::to_utf8(name), class_of(type))) : nullptr;
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAssetAsync_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, assetbundle_load_asset_async,
              (intptr_t self, ManagedSpanWrapper* name, Il2CppReflectionType* type)) {
    return start_load_asset_async(object_cast<AssetBundle>(self), managed::to_utf8(name), class_of(type), false);
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAssetAsync_Internal(System.String,System.Type)", Il2CppObject*,
              assetbundle_load_asset_async_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppReflectionType* type)) {
    return make_operation_wrapper("AssetBundleRequest", [&] {
        return start_load_asset_async(object_cast<AssetBundle>(managed::cached_ptr(self)), managed::to_utf8(name),
                                      class_of(type), false);
    });
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAssetWithSubAssets_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              Il2CppArray*, assetbundle_load_asset_with_sub_assets,
              (intptr_t self, ManagedSpanWrapper* name, Il2CppReflectionType* type)) {
    auto* ab = object_cast<AssetBundle>(self);
    std::vector<Object*> objs = ab ? ab->load_asset_with_sub_assets(managed::to_utf8(name), class_of(type))
                                   : std::vector<Object*>{};
    return managed_object_array(objs, managed::classes.object);
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAssetWithSubAssets_Internal(System.String,System.Type)", Il2CppArray*,
              assetbundle_load_asset_with_sub_assets_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppReflectionType* type)) {
    auto* ab = object_cast<AssetBundle>(managed::cached_ptr(self));
    std::vector<Object*> objs = ab ? ab->load_asset_with_sub_assets(managed::to_utf8(name), class_of(type))
                                   : std::vector<Object*>{};
    return managed_object_array(objs, managed::classes.object);
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAssetWithSubAssetsAsync_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, assetbundle_load_asset_with_sub_assets_async,
              (intptr_t self, ManagedSpanWrapper* name, Il2CppReflectionType* type)) {
    return start_load_asset_async(object_cast<AssetBundle>(self), managed::to_utf8(name), class_of(type), true);
}

RADICAL_ICALL("UnityEngine.AssetBundle::LoadAssetWithSubAssetsAsync_Internal(System.String,System.Type)", Il2CppObject*,
              assetbundle_load_asset_with_sub_assets_async_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppReflectionType* type)) {
    return make_operation_wrapper("AssetBundleRequest", [&] {
        return start_load_asset_async(object_cast<AssetBundle>(managed::cached_ptr(self)), managed::to_utf8(name),
                                      class_of(type), true);
    });
}

RADICAL_ICALL("UnityEngine.AssetBundle::Unload_Injected(System.IntPtr,System.Boolean)", void, assetbundle_unload,
              (intptr_t self, bool unload_all_loaded_objects)) {
    if (auto* ab = object_cast<AssetBundle>(self)) assets::unload_asset_bundle(ab, unload_all_loaded_objects);
}

RADICAL_ICALL("UnityEngine.AssetBundle::Unload(System.Boolean)", void, assetbundle_unload_direct,
              (Il2CppObject* self, bool unload_all_loaded_objects)) {
    if (auto* ab = object_cast<AssetBundle>(managed::cached_ptr(self)))
        assets::unload_asset_bundle(ab, unload_all_loaded_objects);
}

RADICAL_ICALL("UnityEngine.AssetBundle::UnloadAsync_Injected(System.IntPtr,System.Boolean)", intptr_t,
              assetbundle_unload_async, (intptr_t self, bool unload_all_loaded_objects)) {
    if (auto* ab = object_cast<AssetBundle>(self)) assets::unload_asset_bundle(ab, unload_all_loaded_objects);
    return player::queue_resource_request();
}

RADICAL_ICALL("UnityEngine.AssetBundle::UnloadAsync(System.Boolean)", Il2CppObject*, assetbundle_unload_async_direct,
              (Il2CppObject* self, bool unload_all_loaded_objects)) {
    return make_operation_wrapper("AssetBundleUnloadOperation", [&] {
        if (auto* ab = object_cast<AssetBundle>(managed::cached_ptr(self)))
            assets::unload_asset_bundle(ab, unload_all_loaded_objects);
        return player::queue_resource_request();
    });
}

RADICAL_ICALL("UnityEngine.AssetBundle::UnloadAllAssetBundles(System.Boolean)", void, assetbundle_unload_all,
              (bool unload_all_loaded_objects)) {
    assets::unload_all_asset_bundles(unload_all_loaded_objects);
}

RADICAL_ICALL("UnityEngine.AssetBundle::GetAllLoadedAssetBundles_Native()", Il2CppArray*,
              assetbundle_get_all_loaded_native, ()) {
    std::vector<AssetBundle*> bundles = assets::all_loaded_asset_bundles();
    std::vector<Object*> objs(bundles.begin(), bundles.end());
    return managed_object_array(objs, assets::engine_class(int32_t(ClassID::AssetBundle)));
}

RADICAL_ICALL("UnityEngine.AssetBundle::GetAllAssetNames_Injected(System.IntPtr)", Il2CppArray*,
              assetbundle_get_all_asset_names, (intptr_t self)) {
    auto* ab = object_cast<AssetBundle>(self);
    return bindings::string_array(ab ? ab->all_asset_names() : std::vector<std::string>{});
}

RADICAL_ICALL("UnityEngine.AssetBundle::GetAllAssetNames()", Il2CppArray*, assetbundle_get_all_asset_names_direct,
              (Il2CppObject* self)) {
    return assetbundle_get_all_asset_names(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.AssetBundle::GetAllScenePaths_Injected(System.IntPtr)", Il2CppArray*,
              assetbundle_get_all_scene_paths, (intptr_t self)) {
    auto* ab = object_cast<AssetBundle>(self);
    return bindings::string_array(ab ? ab->all_scene_paths() : std::vector<std::string>{});
}

RADICAL_ICALL("UnityEngine.AssetBundle::GetAllScenePaths()", Il2CppArray*, assetbundle_get_all_scene_paths_direct,
              (Il2CppObject* self)) {
    return assetbundle_get_all_scene_paths(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.AssetBundle::get_isStreamedSceneAssetBundle_Injected(System.IntPtr)", bool,
              assetbundle_is_streamed_scene, (intptr_t self)) {
    auto* ab = object_cast<AssetBundle>(self);
    return ab && ab->is_streamed_scene();
}

RADICAL_ICALL("UnityEngine.AssetBundle::get_isStreamedSceneAssetBundle()", bool, assetbundle_is_streamed_scene_direct,
              (Il2CppObject* self)) {
    return assetbundle_is_streamed_scene(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.AssetBundle::Contains_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, assetbundle_contains, (intptr_t self, ManagedSpanWrapper* name)) {
    auto* ab = object_cast<AssetBundle>(self);
    return ab && ab->contains(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.AssetBundle::Contains(System.String)", bool, assetbundle_contains_direct,
              (Il2CppObject* self, Il2CppString* name)) {
    auto* ab = object_cast<AssetBundle>(managed::cached_ptr(self));
    return ab && ab->contains(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.AssetBundle::returnMainAsset_Injected(System.IntPtr)", intptr_t,
              assetbundle_return_main_asset, (intptr_t self)) {
    auto* ab = object_cast<AssetBundle>(self);
    return ab ? managed::return_object(ab->main_asset()) : 0;
}

RADICAL_ICALL("UnityEngine.AssetBundle::returnMainAsset(UnityEngine.AssetBundle)", Il2CppObject*,
              assetbundle_return_main_asset_direct, (Il2CppObject* self)) {
    auto* ab = object_cast<AssetBundle>(managed::cached_ptr(self));
    return ab ? assets::managed(ab->main_asset()) : nullptr;
}

// --- AssetBundleCreateRequest / AssetBundleRequest / AssetBundleUnloadOperation ----------

RADICAL_ICALL("UnityEngine.AssetBundleCreateRequest::get_assetBundle_Injected(System.IntPtr)", intptr_t,
              assetbundle_create_request_get_bundle, (intptr_t self)) {
    return managed::return_object(complete_and_get_bundle(self));
}

RADICAL_ICALL("UnityEngine.AssetBundleCreateRequest::get_assetBundle()", Il2CppObject*,
              assetbundle_create_request_get_bundle_direct, (Il2CppObject* self)) {
    return assets::managed(complete_and_get_bundle(operation_id_of(self)));
}

RADICAL_ICALL("UnityEngine.AssetBundleCreateRequest::SetEnableCompatibilityChecks_Injected(System.IntPtr,System.Boolean)",
              void, assetbundle_create_request_set_compat, (intptr_t /*self*/, bool /*value*/)) {}

RADICAL_ICALL("UnityEngine.AssetBundleCreateRequest::SetEnableCompatibilityChecks(System.Boolean)", void,
              assetbundle_create_request_set_compat_direct, (Il2CppObject* /*self*/, bool /*value*/)) {}

RADICAL_ICALL("UnityEngine.AssetBundleRequest::GetResult_Injected(System.IntPtr)", intptr_t,
              assetbundle_request_get_result, (intptr_t self)) {
    return managed::return_object(complete_and_get_first_asset(self));
}

RADICAL_ICALL("UnityEngine.AssetBundleRequest::GetResult()", Il2CppObject*, assetbundle_request_get_result_direct,
              (Il2CppObject* self)) {
    return assets::managed(complete_and_get_first_asset(operation_id_of(self)));
}

RADICAL_ICALL("UnityEngine.AssetBundleRequest::get_allAssets_Injected(System.IntPtr)", Il2CppArray*,
              assetbundle_request_get_all_assets, (intptr_t self)) {
    return managed_object_array(complete_and_get_all_assets(self), managed::classes.object);
}

RADICAL_ICALL("UnityEngine.AssetBundleRequest::get_allAssets()", Il2CppArray*,
              assetbundle_request_get_all_assets_direct, (Il2CppObject* self)) {
    return managed_object_array(complete_and_get_all_assets(operation_id_of(self)), managed::classes.object);
}

RADICAL_ICALL("UnityEngine.AssetBundleUnloadOperation::WaitForCompletion_Injected(System.IntPtr)", void,
              assetbundle_unload_op_wait, (intptr_t self)) {
    player::async_op_complete_now(self);
}

RADICAL_ICALL("UnityEngine.AssetBundleUnloadOperation::WaitForCompletion()", void, assetbundle_unload_op_wait_direct,
              (Il2CppObject* self)) {
    player::async_op_complete_now(operation_id_of(self));
}

// --- UnityEngine.Caching & UnityEngine.Cache (local generic stubs) -----------------------

RADICAL_ICALL("UnityEngine.Caching::get_ready()", bool, caching_get_ready, ()) { return true; }

RADICAL_ICALL("UnityEngine.Caching::get_compressionEnabled()", bool, caching_get_compression_enabled, ()) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    return g_cache_compression_enabled;
}

RADICAL_ICALL("UnityEngine.Caching::set_compressionEnabled(System.Boolean)", void, caching_set_compression_enabled,
              (bool value)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    g_cache_compression_enabled = value;
}

RADICAL_ICALL("UnityEngine.Caching::get_cacheCount()", int32_t, caching_get_cache_count, ()) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    ensure_default_cache_locked();
    int32_t n = 0;
    for (const CacheRecord& c : g_caches)
        if (c.valid) ++n;
    return n;
}

RADICAL_ICALL("UnityEngine.Caching::get_spaceFree()", int64_t, caching_get_space_free, ()) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(g_current_write_cache);
    return c ? c->max_bytes : (int64_t(4) << 30);
}

RADICAL_ICALL("UnityEngine.Caching::get_spaceOccupied()", int64_t, caching_get_space_occupied, ()) { return 0; }

RADICAL_ICALL("UnityEngine.Caching::get_maximumAvailableDiskSpace()", int64_t, caching_get_max_disk_space, ()) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(g_current_write_cache);
    return c ? c->max_bytes : (int64_t(4) << 30);
}

RADICAL_ICALL("UnityEngine.Caching::set_maximumAvailableDiskSpace(System.Int64)", void, caching_set_max_disk_space,
              (int64_t value)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    if (CacheRecord* c = find_cache_locked(g_current_write_cache)) c->max_bytes = std::max<int64_t>(0, value);
}

RADICAL_ICALL("UnityEngine.Caching::get_expirationDelay()", int32_t, caching_get_expiration_delay, ()) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(g_current_write_cache);
    return c ? c->expiration_delay : 150 * 24 * 3600;
}

RADICAL_ICALL("UnityEngine.Caching::set_expirationDelay(System.Int32)", void, caching_set_expiration_delay,
              (int32_t value)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    if (CacheRecord* c = find_cache_locked(g_current_write_cache)) c->expiration_delay = std::max<int32_t>(0, value);
}

RADICAL_ICALL("UnityEngine.Caching::get_defaultCache_Injected(UnityEngine.Cache&)", void, caching_get_default_cache,
              (UnityCache* ret)) {
    if (!ret) return;
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    ensure_default_cache_locked();
    ret->handle = 0;
}

RADICAL_ICALL("UnityEngine.Caching::get_currentCacheForWriting_Injected(UnityEngine.Cache&)", void,
              caching_get_current_cache_for_writing, (UnityCache* ret)) {
    if (!ret) return;
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    ensure_default_cache_locked();
    ret->handle = g_current_write_cache;
}

RADICAL_ICALL("UnityEngine.Caching::set_currentCacheForWriting_Injected(UnityEngine.Cache&)", void,
              caching_set_current_cache_for_writing, (const UnityCache* value)) {
    if (!value) return;
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    if (find_cache_locked(value->handle)) g_current_write_cache = value->handle;
}

RADICAL_ICALL("UnityEngine.Caching::GetCacheAt_Injected(System.Int32,UnityEngine.Cache&)", void, caching_get_cache_at,
              (int32_t cache_index, UnityCache* ret)) {
    if (!ret) return;
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    ensure_default_cache_locked();
    int32_t idx = 0;
    for (const CacheRecord& c : g_caches) {
        if (!c.valid) continue;
        if (idx == cache_index) {
            ret->handle = c.handle;
            return;
        }
        ++idx;
    }
    ret->handle = -1;
}

RADICAL_ICALL("UnityEngine.Caching::GetCacheByPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Cache&)",
              void, caching_get_cache_by_path, (ManagedSpanWrapper* cache_path, UnityCache* ret)) {
    if (ret) ret->handle = get_cache_by_path_impl(managed::to_utf8(cache_path));
}

RADICAL_ICALL("UnityEngine.Caching::GetCacheByPath_Injected(System.String,UnityEngine.Cache&)", void,
              caching_get_cache_by_path_legacy_injected, (Il2CppString* cache_path, UnityCache* ret)) {
    if (ret) ret->handle = get_cache_by_path_impl(managed::to_utf8(cache_path));
}

RADICAL_ICALL("UnityEngine.Caching::GetCacheByPath(System.String)", UnityCache, caching_get_cache_by_path_direct,
              (Il2CppString* cache_path)) {
    return UnityCache{get_cache_by_path_impl(managed::to_utf8(cache_path))};
}

RADICAL_ICALL("UnityEngine.Caching::AddCache_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean,UnityEngine.Cache&)",
              void, caching_add_cache, (ManagedSpanWrapper* cache_path, bool is_readonly, UnityCache* ret)) {
    if (ret) ret->handle = add_cache_impl(managed::to_utf8(cache_path), is_readonly);
}

RADICAL_ICALL("UnityEngine.Caching::AddCache_Injected(System.String,System.Boolean,UnityEngine.Cache&)", void,
              caching_add_cache_legacy_ro_injected, (Il2CppString* cache_path, bool is_readonly, UnityCache* ret)) {
    if (ret) ret->handle = add_cache_impl(managed::to_utf8(cache_path), is_readonly);
}

RADICAL_ICALL("UnityEngine.Caching::AddCache_Injected(System.String,UnityEngine.Cache&)", void,
              caching_add_cache_legacy_injected, (Il2CppString* cache_path, UnityCache* ret)) {
    if (ret) ret->handle = add_cache_impl(managed::to_utf8(cache_path), false);
}

RADICAL_ICALL("UnityEngine.Caching::AddCache(System.String)", UnityCache, caching_add_cache_direct,
              (Il2CppString* cache_path)) {
    return UnityCache{add_cache_impl(managed::to_utf8(cache_path), false)};
}

RADICAL_ICALL("UnityEngine.Caching::RemoveCache_Injected(UnityEngine.Cache&)", bool, caching_remove_cache,
              (const UnityCache* cache)) {
    if (!cache || cache->handle == 0) return false;
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    if (CacheRecord* c = find_cache_locked(cache->handle)) {
        c->valid = false;
        if (g_current_write_cache == cache->handle) g_current_write_cache = 0;
        return true;
    }
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::MoveCacheBefore_Injected(UnityEngine.Cache&,UnityEngine.Cache&)", void,
              caching_move_cache_before, (const UnityCache* /*src*/, const UnityCache* /*dst*/)) {}

RADICAL_ICALL("UnityEngine.Caching::MoveCacheAfter_Injected(UnityEngine.Cache&,UnityEngine.Cache&)", void,
              caching_move_cache_after, (const UnityCache* /*src*/, const UnityCache* /*dst*/)) {}

RADICAL_ICALL("UnityEngine.Caching::ClearCache()", bool, caching_clear_cache, ()) { return true; }

RADICAL_ICALL("UnityEngine.Caching::ClearCache_Int(System.Int32)", bool, caching_clear_cache_int,
              (int32_t /*expiration*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::IsVersionCached_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
              bool, caching_is_version_cached,
              (ManagedSpanWrapper* /*url*/, ManagedSpanWrapper* /*bundle_name*/, const UnityHash128* /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::IsVersionCached_Injected(System.String,System.String,UnityEngine.Hash128&)", bool,
              caching_is_version_cached_legacy3,
              (Il2CppString* /*url*/, Il2CppString* /*bundle_name*/, const UnityHash128* /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::IsVersionCached_Injected(System.String,UnityEngine.Hash128&)", bool,
              caching_is_version_cached_legacy2, (Il2CppString* /*url*/, const UnityHash128* /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::IsVersionCached(System.String,UnityEngine.Hash128)", bool,
              caching_is_version_cached_direct, (Il2CppString* /*url*/, UnityHash128 /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::MarkAsUsed_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
              bool, caching_mark_as_used,
              (ManagedSpanWrapper* /*url*/, ManagedSpanWrapper* /*bundle_name*/, const UnityHash128* /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::MarkAsUsed_Injected(System.String,System.String,UnityEngine.Hash128&)", bool,
              caching_mark_as_used_legacy3,
              (Il2CppString* /*url*/, Il2CppString* /*bundle_name*/, const UnityHash128* /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::MarkAsUsed_Injected(System.String,UnityEngine.Hash128&)", bool,
              caching_mark_as_used_legacy2, (Il2CppString* /*url*/, const UnityHash128* /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::MarkAsUsed(System.String,UnityEngine.Hash128)", bool,
              caching_mark_as_used_direct, (Il2CppString* /*url*/, UnityHash128 /*hash*/)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Caching::ClearCachedVersionInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&)",
              bool, caching_clear_cached_version_internal,
              (ManagedSpanWrapper* /*bundle_name*/, const UnityHash128* /*hash*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::ClearCachedVersionInternal_Injected(System.String,UnityEngine.Hash128&)", bool,
              caching_clear_cached_version_internal_legacy,
              (Il2CppString* /*bundle_name*/, const UnityHash128* /*hash*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::ClearCachedVersionInternal(System.String,UnityEngine.Hash128)", bool,
              caching_clear_cached_version_internal_direct,
              (Il2CppString* /*bundle_name*/, UnityHash128 /*hash*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::ClearCachedVersions_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Hash128&,System.Boolean)",
              bool, caching_clear_cached_versions,
              (ManagedSpanWrapper* /*bundle_name*/, const UnityHash128* /*hash*/, bool /*keep_input_version*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::ClearCachedVersions_Injected(System.String,UnityEngine.Hash128&,System.Boolean)",
              bool, caching_clear_cached_versions_legacy,
              (Il2CppString* /*bundle_name*/, const UnityHash128* /*hash*/, bool /*keep_input_version*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::ClearCachedVersions(System.String,UnityEngine.Hash128,System.Boolean)", bool,
              caching_clear_cached_versions_direct,
              (Il2CppString* /*bundle_name*/, UnityHash128 /*hash*/, bool /*keep_input_version*/)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Caching::GetCachedVersions_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, caching_get_cached_versions,
              (ManagedSpanWrapper* /*bundle_name*/, BlittableArrayWrapper* out_hashes)) {
    bindings::fill_blittable_array(out_hashes, nullptr, 0, sizeof(UnityHash128));
}

RADICAL_ICALL("UnityEngine.Caching::GetCachedVersions(System.String)", Il2CppArray*,
              caching_get_cached_versions_array, (Il2CppString* /*bundle_name*/)) {
    Il2CppClass* hash_cls = managed::find_class("UnityEngine", "Hash128");
    return hash_cls ? il2cpp::il2cpp_array_new(hash_cls, 0) : nullptr;
}

RADICAL_ICALL("UnityEngine.Caching::GetCachedVersions(System.String,System.Collections.Generic.List`1<UnityEngine.Hash128>)",
              void, caching_get_cached_versions_list,
              (Il2CppString* /*bundle_name*/, Il2CppObject* /*out_hashes*/)) {}

RADICAL_ICALL("UnityEngine.Cache::Cache_IsValid(System.Int32)", bool, cache_is_valid, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    return find_cache_locked(handle) != nullptr;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_IsReady(System.Int32)", bool, cache_is_ready, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    return find_cache_locked(handle) != nullptr;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_IsReadonly(System.Int32)", bool, cache_is_readonly, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(handle);
    return c && c->is_readonly;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetIndex(System.Int32)", int32_t, cache_get_index, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    return cache_index_locked(handle);
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetPath_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              cache_get_path, (int32_t handle, ManagedSpanWrapper* ret)) {
    std::string path;
    {
        std::lock_guard<platform::Mutex> lock(g_cache_mutex);
        if (CacheRecord* c = find_cache_locked(handle)) path = c->path;
    }
    managed::set_out_string(ret, path);
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetPath(System.Int32)", Il2CppString*, cache_get_path_direct,
              (int32_t handle)) {
    std::string path;
    {
        std::lock_guard<platform::Mutex> lock(g_cache_mutex);
        if (CacheRecord* c = find_cache_locked(handle)) path = c->path;
    }
    return il2cpp::il2cpp_string_new_len(path.data(), uint32_t(path.size()));
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetSpaceFree(System.Int32)", int64_t, cache_get_space_free, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(handle);
    return c ? c->max_bytes : 0;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetCachingDiskSpaceUsed(System.Int32)", int64_t, cache_get_space_used,
              (int32_t /*handle*/)) {
    return 0;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetMaximumDiskSpaceAvailable(System.Int32)", int64_t,
              cache_get_max_disk_space, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(handle);
    return c ? c->max_bytes : 0;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_SetMaximumDiskSpaceAvailable(System.Int32,System.Int64)", void,
              cache_set_max_disk_space, (int32_t handle, int64_t value)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    if (CacheRecord* c = find_cache_locked(handle)) c->max_bytes = std::max<int64_t>(0, value);
}

RADICAL_ICALL("UnityEngine.Cache::Cache_GetExpirationDelay(System.Int32)", int32_t, cache_get_expiration_delay,
              (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    CacheRecord* c = find_cache_locked(handle);
    return c ? c->expiration_delay : 0;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_SetExpirationDelay(System.Int32,System.Int32)", void,
              cache_set_expiration_delay, (int32_t handle, int32_t value)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    if (CacheRecord* c = find_cache_locked(handle)) c->expiration_delay = std::max<int32_t>(0, value);
}

RADICAL_ICALL("UnityEngine.Cache::Cache_ClearCache(System.Int32)", bool, cache_clear_cache, (int32_t handle)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    return find_cache_locked(handle) != nullptr;
}

RADICAL_ICALL("UnityEngine.Cache::Cache_ClearCache_Expiration(System.Int32,System.Int32)", bool,
              cache_clear_cache_expiration, (int32_t handle, int32_t /*expiration*/)) {
    std::lock_guard<platform::Mutex> lock(g_cache_mutex);
    return find_cache_locked(handle) != nullptr;
}

// --- Core Boot Icalls (Application, GarbageCollector, Profiler) --------------------------

RADICAL_ICALL("UnityEngine.Application::CanStreamedLevelBeLoaded_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, application_can_streamed_level_be_loaded, (ManagedSpanWrapper* level_name)) {
    return player::can_streamed_level_be_loaded(managed::to_utf8(level_name));
}

RADICAL_ICALL("UnityEngine.Application::CanStreamedLevelBeLoaded(System.String)", bool,
              application_can_streamed_level_be_loaded_direct, (Il2CppString* level_name)) {
    return player::can_streamed_level_be_loaded(managed::to_utf8(level_name));
}

RADICAL_ICALL("UnityEngine.Application::CanStreamedLevelBeLoaded(System.Int32)", bool,
              application_can_streamed_level_be_loaded_index, (int32_t level_index)) {
    return player::can_streamed_level_be_loaded(level_index);
}

RADICAL_ICALL("UnityEngine.Application::get_backgroundLoadingPriority()", int32_t,
              application_get_background_loading_priority, ()) {
    return g_bg_loading_priority.load(std::memory_order_relaxed);
}

RADICAL_ICALL("UnityEngine.Application::set_backgroundLoadingPriority(UnityEngine.ThreadPriority)", void,
              application_set_background_loading_priority, (int32_t priority)) {
    g_bg_loading_priority.store(priority, std::memory_order_relaxed);
}

RADICAL_ICALL("UnityEngine.Scripting.GarbageCollector::GetMode()", int32_t, gc_get_mode, ()) {
    std::lock_guard<platform::Mutex> lock(g_gc_mode_mutex);
    return g_gc_mode;
}

RADICAL_ICALL("UnityEngine.Scripting.GarbageCollector::SetMode(UnityEngine.Scripting.GarbageCollector/Mode)", void,
              gc_set_mode, (int32_t mode)) {
    std::lock_guard<platform::Mutex> lock(g_gc_mode_mutex);
    if (mode < 0 || mode > 2) return;
    const bool was_enabled = (g_gc_mode == 1);
    const bool now_enabled = (mode == 1);
    g_gc_mode = mode;
    if (was_enabled && !now_enabled) {
        if (il2cpp::il2cpp_gc_disable) il2cpp::il2cpp_gc_disable();
    } else if (!was_enabled && now_enabled) {
        if (il2cpp::il2cpp_gc_enable) il2cpp::il2cpp_gc_enable();
    }
}

RADICAL_ICALL("UnityEngine.Scripting.GarbageCollector::get_isIncremental()", bool, gc_get_is_incremental, ()) {
    return il2cpp::il2cpp_gc_is_incremental ? il2cpp::il2cpp_gc_is_incremental() : false;
}

RADICAL_ICALL("UnityEngine.Profiling.Profiler::GetMonoHeapSizeLong()", int64_t, profiler_get_mono_heap_size_long, ()) {
    return il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : 0;
}

RADICAL_ICALL("UnityEngine.Profiling.Profiler::GetMonoUsedSizeLong()", int64_t, profiler_get_mono_used_size_long, ()) {
    return il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : 0;
}

RADICAL_ICALL("UnityEngine.Profiling.Profiler::GetTotalAllocatedMemoryLong()", int64_t,
              profiler_get_total_allocated_memory_long, ()) {
    return il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : 0;
}

RADICAL_ICALL("UnityEngine.Profiling.Profiler::GetTotalReservedMemoryLong()", int64_t,
              profiler_get_total_reserved_memory_long, ()) {
    return il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : 0;
}

RADICAL_ICALL("UnityEngine.Profiling.Profiler::GetTotalUnusedReservedMemoryLong()", int64_t,
              profiler_get_total_unused_reserved_memory_long, ()) {
    const int64_t heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : 0;
    const int64_t used = il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : 0;
    return heap > used ? (heap - used) : 0;
}

RADICAL_ICALL("UnityEngine.Profiling.Profiler::get_usedHeapSizeLong()", int64_t, profiler_get_used_heap_size_long, ()) {
    return il2cpp::il2cpp_gc_get_used_size ? il2cpp::il2cpp_gc_get_used_size() : 0;
}
