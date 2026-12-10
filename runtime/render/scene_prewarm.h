// Scene-scoped texture and device working-set prewarming.
//
// At scene load (and post-Start of the newly loaded scene), walks objects belonging to that scene
// and the prefabs/assets they reference — SpriteRenderers, Tilemaps, ParticleSystemRenderers,
// ParticleSystems, UI CanvasRenderers/Images, Animators (and all AnimationClip PPtr sprite
// keyframes), Materials/PropertyBlocks, and serialized MonoBehaviour/ScriptableObject references
// — then prewarms the device's shared texture memory working set and decodes/uploads every
// referenced Texture2D (skipping paged texture-pack stand-ins with pack_source >= 0).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace radical {
class GameObject;
class Object;
}

namespace radical::render {

struct ScenePrewarmStats {
    size_t objects_visited = 0;
    size_t textures_found = 0;
    size_t textures_uploaded = 0;
    size_t textures_skipped_pack = 0;
    size_t textures_already_ready = 0;
    size_t estimated_gpu_bytes = 0;
    size_t working_set_reserved = 0;
    double elapsed_ms = 0.0;
};

// Prewarms textures reachable from `scene_handle` (plus any explicit `loaded_game_objects`
// and `extra_roots` from that scene load, including ones that moved to DontDestroyOnLoad
// during Awake), as well as Animator clip sprite keyframes on non-UI (non-RectTransform)
// DontDestroyOnLoad world actors. Never crosses into other loaded scenes or unrelated
// DontDestroyOnLoad MonoBehaviour/UI graphs.
// Disabled when RADICAL_SCENE_PREWARM=0.
ScenePrewarmStats prewarm_scene_textures(int32_t scene_handle,
                                         const std::vector<GameObject*>* loaded_game_objects = nullptr,
                                         const std::vector<Object*>* extra_roots = nullptr);

// Core entry point operating on an explicit list of root objects (also used by unit tests).
// When `scope_scene_handle > 0`, GameObjects and attached Components belonging to a different
// non-prefab scene are not traversed. With `speculative_roots`, everything the roots reach is prewarmed as
// inactive-only textures are: within the speculative budget, and reclaimed first under pressure (the first-use list's
// textures, player/first_use.h).
ScenePrewarmStats prewarm_objects_textures(const std::vector<Object*>& roots, int32_t scope_scene_handle = 0,
                                           bool speculative_roots = false);

// Evicts reloadable, never-drawn prewarmed textures from fast texture memory under pressure
// (inactive-only first, largest first, older scene handle first) before anything spills to slower
// memory. Returns total device texture bytes freed.
size_t reclaim_unused_prewarmed_textures(size_t bytes_needed);

// Installs `reclaim_unused_prewarmed_textures` as the device's first-tier memory reclaim handler.
void ensure_prewarm_reclaim_installed();

// Test-only override for the C-heap free-bytes probe (default: platform::c_heap_free_bytes).
void set_prewarm_c_heap_probe_for_test(int64_t (*probe)());

}  // namespace radical::render
