// Persistent objects: the game's serialized files as native objects and managed wrappers.
//
// The AssetDatabase (runtime/serialize) reads the data; this layer turns an object of it into
// a native Object (core/object.h) on first use, caches it by (file, path id), gives it a
// positive instance id like Unity's, and hands out its managed wrapper. Areas register a
// factory per native class (the renderer registers Texture2D, Shader, Material, Mesh,
// RenderTexture); classes nobody models become Placeholders that keep identity.
//
// open() can run before il2cpp_init (settings need no managed code); load() and managed() need
// the managed runtime (managed::init() done), since objects get their UnityEngine classes.
#pragma once

#include <string>
#include <vector>

#include "core/object_fwd.h"
#include "serialize/object_handle.h"

namespace radical::serialize {
class AssetDatabase;
namespace unity {
struct PPtr;
}  // namespace unity
}  // namespace radical::serialize

struct Il2CppClass;
struct Il2CppObject;
struct MethodInfo;

namespace radical::assets {

serialize::AssetDatabase& db();                       // opened once at startup on the game's _Data dir
// The native object for a persistent object, created on first use and cached by (file, path id).
// Unknown classes get a Placeholder with identity. Returns nullptr for null PPtrs.
Object* load(serialize::ObjectHandle h);
Object* load(serialize::SerializedFile* from, const serialize::unity::PPtr& p);
bool is_loaded(serialize::ObjectHandle h);
// Non-loading lookup: returns the already-loaded native object for (from, file_id, path_id), or nullptr without
// opening files or invoking factories.
Object* find_loaded(serialize::SerializedFile* from, int32_t file_id, int64_t path_id);
// Records first-use bookkeeping (preload_pinned -> first_use::note_used) when a caller uses
// find_loaded() as a cache-hit shortcut instead of going through load().
void touch_loaded(Object* o);
// Native object for a class, built from its serialized data. Registered by static initializers
// in other areas (the renderer registers Texture2D, Shader, Material, Mesh, RenderTexture).
using Factory = Object* (*)(serialize::ObjectHandle h);
// Registers (or clears, when `f == nullptr`) the factory for `id`, returning the previous factory (or nullptr).
Factory register_factory(ClassID id, Factory f);
// The managed wrapper for a native object, created on demand (right UnityEngine class, m_CachedPtr set,
// GC handle kept). Reuse the spike's existing wrapper code if it has one.
Il2CppObject* managed(Object* o);

// --- Beyond the shared interface ---------------------------------------------------------------

// Opens the database once (data_dir: the *_Data folder; schema_dir: where <version>.bin
// schemas live) and discovers the files reachable from globalgamemanagers. False if
// globalgamemanagers can't be read.
bool open(const std::string& data_dir, const std::string& schema_dir);
bool is_open();

// For a factory whose object can be reached again while it is still being built (a GameObject
// and its components point at each other): caches `o` for `h` right away, so load(h) returns it
// instead of recursing. Optional; load() caches the factory's result either way.
void adopt(serialize::ObjectHandle h, Object* o);

// Loads a component's owning GameObject (which attaches the component in m_Component order).
// Deferred during load_scene() Pass 1 for same-file PPtrs so the scene file streams sequentially
// in byte_start order instead of chasing recursive hierarchy jumps across large level files.
void attach_game_object(serialize::ObjectHandle h, const serialize::unity::PPtr& game_object);
// If a scene load is deferring link wiring for `file`, queues an OnAfterDeserialize callback to run right
// after transforms, components, and deferred ObjectRefs are wired and returns true; otherwise returns false.
bool defer_after_deserialize(const serialize::SerializedFile* file, Il2CppObject* obj, const MethodInfo* method,
                             std::string what);
// If a scene load is deferring managed ObjectRef resolution for `file`, queues a fixup targeting
// `slot` inside `holder` (keeping `holder` strongly GC-rooted until resolution or rollback) to be
// loaded sorted by (target_file, byte_start) and written in original serialized order before
// OnAfterDeserialize and Awake/OnEnable run. Returns true if deferred, false otherwise.
bool defer_object_ref(const serialize::SerializedFile* file, Il2CppObject* holder, uint8_t* slot,
                      Il2CppClass* expected_klass, const serialize::unity::PPtr& pptr, const char* owner_class,
                      const char* owner_file, int64_t owner_path_id, const char* field_name);
// Cancels any earlier pending deferred ObjectRef for `(holder, slot)` when a subsequent write to
// the same aliased slot resolves immediately (e.g. null or already-loaded object), preserving
// last-write-wins semantics.
void cancel_deferred_object_ref(const serialize::SerializedFile* file, Il2CppObject* holder, uint8_t* slot);
// Snapshot / rollback of deferred ObjectRefs and transient nested OnAfterDeserialize callbacks queued
// during container deserialization (used if array/List deserialization fails mid-container). Callbacks
// queued for independently cached persistent ScriptableObjects (distinct owner_token) are preserved.
struct SceneDeferMark {
    size_t object_refs = 0;
    size_t callbacks = 0;
    uint64_t owner_token = 0;
};
SceneDeferMark deferred_scene_mark(const serialize::SerializedFile* file);
void rollback_deferred_scene(const serialize::SerializedFile* file, SceneDeferMark mark);

// Where a native object came from; an empty handle for objects made at run time. Main-thread only.
serialize::ObjectHandle handle_of(const Object* o);
// Fast check for bool(handle_of(o)): O(1) without locking g_origin_mutex outside an active SceneLoadScope.
// Main-thread only (reads Object::has_asset_origin alongside sibling main-thread bitfields).
bool has_handle(const Object* o);
// Removes a destroyed object from the asset/scene load cache so reloading its scene makes fresh objects.
void forget_object(const Object* o);
// Batch variant of forget_object() for UnloadUnusedAssets: removes all entries in one linear pass over g_loaded.
void forget_objects_batch(const std::vector<Object*>& objs);
// Purges all remaining asset cache, origin, and retired-persistent-id entries backed by closed
// SerializedFiles (called by AssetBundle.Unload(true) right before AssetDatabase frees the files).
void purge_closed_files(const std::vector<serialize::SerializedFile*>& files);
// Replaces a cached serialized object with a newly created replacement (e.g. Transform -> RectTransform upgrade).
void replace_object(const Object* old_obj, Object* new_obj);

// Scoped per-scene-load cache: while active for a scene file, load() and adopt() for objects in
// that file resolve within this scope instead of the global persistent cache, so loading the same
// scene multiple times (or reloading after DontDestroyOnLoad) always creates distinct copies.
class SceneLoadScope {
public:
    explicit SceneLoadScope(const serialize::SerializedFile* scene_file);
    ~SceneLoadScope();
    SceneLoadScope(const SceneLoadScope&) = delete;
    SceneLoadScope& operator=(const SceneLoadScope&) = delete;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};
// Every persistent object loaded so far, in load order.
const std::vector<Object*>& loaded();

// The UnityEngine class for a native class id (UnityEngine.Object when unknown or stripped).
Il2CppClass* engine_class(int32_t class_id);
// The class id a native object stands for (Placeholders: the serialized class).
int32_t class_id_of(const Object* o);
// The managed class an object in the data would have, without loading it: the script class
// for MonoBehaviours, the engine class otherwise. Null when unknown.
Il2CppClass* managed_class_of(serialize::ObjectHandle h);
// A script class's execution order, as Unity's player gives it: the order its MonoScript has in the data (the Script
// Execution Order settings), else its [DefaultExecutionOrder] (managed::default_execution_order). Scene loads take it
// from the MonoScript they load; AddComponent asks here. Worked out once per class (the data's MonoScripts are indexed
// on the first call for a class whose MonoScript isn't loaded), then cached.
int32_t script_execution_order(Il2CppClass* klass);

struct TableMemoryStats {
    HeapBytes cache;
    HeapBytes origin;
    HeapBytes loaded;
    HeapBytes field_results;
    HeapBytes exec_order;
    size_t field_result_count = 0;
};
TableMemoryStats table_memory_stats();

}  // namespace radical::assets
