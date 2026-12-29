// Scenes from the data: level<N>'s GameObjects, Transforms, Cameras, AudioListeners and
// MonoBehaviours as native objects, script instances constructed and their fields read.
// No messages are sent: the player does Awake/OnEnable/Start in Unity's order.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "assets/managed_fields.h"
#include "core/object_fwd.h"

namespace radical::navigation { struct Surface; }
namespace radical::serialize { class SerializedFile; }

namespace radical::assets {

struct LoadedScene {
    std::string file;                       // "level0"
    std::string path;                       // "Assets/scene.unity"
    std::vector<GameObject*> game_objects;  // file order
    std::vector<MonoBehaviour*> scripts;    // file order, then stable by script execution order
    // Objects serialized directly in the scene file other than GameObjects and their attached components (meshes,
    // materials, settings objects, embedded ScriptableObjects) created by this load's SceneLoadScope.
    std::vector<Object*> standalone_objects;
#ifdef RADICAL_NAVMESH
    std::shared_ptr<navigation::Surface> navmesh;
#endif
};

// Loads build scene `index`. False if it doesn't exist or doesn't parse.
bool load_scene(int index, LoadedScene& out);
// Loads a scene from any SerializedFile in AssetDatabase (e.g. "level0" or a streamed-scene AssetBundle member).
bool load_scene_file(const std::string& file_name, const std::string& scene_path, LoadedScene& out);
// Loads a scene from an already-resolved exact SerializedFile (prevents cross-generation CAB-* aliasing).
bool load_scene_file(serialize::SerializedFile* file, const std::string& scene_path, LoadedScene& out);

// TEST-ONLY: fires right after deferred OnAfterDeserialize / ScriptableObject.OnEnable callbacks
// and immediately before Pass 2 iterates f->objects() in load_scene_file().
using SceneLoadMidCallbackForTest = void (*)();
void set_scene_load_mid_callback_for_test(SceneLoadMidCallbackForTest cb);

// Recomputes active_in_hierarchy across loaded scene roots in one O(n) iterative pass (called at the end of
// load_scene() before any Awake runs; exposed for tests of deferred scene-load wiring).
void refresh_loaded_scene_active(const std::vector<GameObject*>& game_objects);

// Erases cached scene metadata for a destroyed object (called by assets::forget_object).
void forget_scene_metadata(const Object* o);

// The script execution order of a MonoBehaviour loaded from data (0 otherwise).
int32_t execution_order(const MonoBehaviour* mb);

// Whether to retain per-MonoBehaviour FieldReadResult summaries in memory (needed only by --probe fields).
void set_keep_field_results(bool keep);

// How reading the managed fields of a MonoBehaviour loaded from data went; null unless retained.
const FieldReadResult* field_result(const Object* mb);

void scene_metadata_memory(HeapBytes& field_results, HeapBytes& exec_order, size_t& field_result_count);

}  // namespace radical::assets
