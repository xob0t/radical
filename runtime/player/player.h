// The player: scene objects, script messages, the frame loop and the run report.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/heap_bytes.h"
#include "core/math.h"
#include "core/object_fwd.h"
#include "scripting/il2cpp_api.h"

namespace radical::player {

struct Options {
    int frames = 0;  // frames to run; 0: no limit (until the game quits or the window is closed)
    // Unity quits at the end of the frame in which Application.Quit was called. With this set
    // the spike keeps running instead, to see what the frame loop would call next.
    bool ignore_quit = false;
    // Test mode: run the named probes (probe.cpp) after the scene is created, instead of the game.
    std::string probe;
    std::string game_dir;        // the folder with GameAssembly.dll
    std::string data_dir;        // <game>/<name>_Data
    std::string work_dir;        // --work
    std::string sandbox_dir;     // <work>/sandbox: persistentDataPath, PlayerPrefs and the temp cache
    std::string report_path;
    // Default for frames.tsv recording when RADICAL_FRAMES is unset (true on PC and automated
    // runs; false on interactive PS Vita launches to avoid periodic memory-card write stalls).
    bool record_frames = true;
};

// What Unity's player runs in managed code after il2cpp_init and before the first scene
// (ClassLibraryInitializer.Init, UnitySynchronizationContext, the [RuntimeInitializeOnLoadMethod]s up to
// BeforeSplashScreen), after applying the player settings (the project settings, screen, input and clock) so
// that code sees them. Every host calls it once, after icalls::bind_all and with the State paths set.
void engine_managed_init();

// Engine state the bindings read and write.
struct State {
    // Time (timing.h): real frame times, or a fixed step with RADICAL_FIXED_DT.
    int32_t frame_count = 0;
    double time = 0;
    double unscaled_time = 0;
    double fixed_time = 0;
    double level_load_time = 0;  // `time` when the last Single scene load finished (Time.timeSinceLevelLoad, _Time)
    float delta_time = 0;
    float smooth_delta_time = 0;
    float unscaled_delta_time = 0;
    float fixed_delta_time = 0.02f;       // TimeManager default; level/project data not loaded (Time.fixedDeltaTime)
    float fixed_step_delta_time = 0.02f;  // fixedDeltaTime snapshotted at the start of the in-flight fixed step
    float time_scale = 1;
    float maximum_delta_time = 1.0f / 3.0f;
    bool in_fixed_update = false;
    int32_t fixed_steps = 0;  // FixedUpdate steps run so far
    double realtime_since_startup() const;
    double time_since_level_load() const { return time - level_load_time; }

    // Application, Screen, QualitySettings.
    // Application.platform, as UnityEngine.RuntimePlatform. The PC host runs a Windows build's code (WindowsPlayer, 2);
    // the Vita host takes the value the game pack chose (its vita.platform, in radical-game.txt), since the game's
    // code was written for the players it shipped on and branches on this.
    int32_t platform = 2;
    int32_t target_frame_rate = -1;
    int32_t vsync_count = 1;
    int32_t active_color_space = 0;  // ColorSpace: 0 Gamma, 1 Linear (PlayerSettings)
    std::string company_name;        // PlayerSettings
    std::string product_name;
    int32_t screen_width = 960;
    int32_t screen_height = 544;
    bool full_screen = false;
    bool cursor_visible = true;
    bool quit_requested = false;
    int32_t quit_code = 0;
    std::string quit_stack;

    std::string data_path;               // Unity style, forward slashes
    std::string persistent_data_path;    // <sandbox>/<company>/<product>, Unity's rule inside the sandbox
    std::string prefs_path;              // the PlayerPrefs file, in the sandbox
    std::string temporary_cache_path;
    std::string streaming_assets_path;
};
extern State state;
// UnityEngine.Random's four state words (bindings/math.cpp), for observers such as player/state_hash.h.
void random_state_words(uint32_t out[4]);

// Creates a GameObject with a Transform. When `managed` is given (new GameObject(...) in
// script code), binds it as the wrapper; otherwise a wrapper is made on demand.
GameObject* create_game_object(const std::string& name, Il2CppObject* managed = nullptr);

// AddComponent: scripts get a constructed wrapper and Awake/OnEnable now, Start before
// the next frame's updates. Engine components we model are created natively; others become
// Placeholders. Returns null if `klass` is not a Component.
Component* add_component(GameObject* go, Il2CppClass* klass);

// Native components of engine classes modelled outside the player (AudioSource, ...), by the
// managed class's full name: AddComponent makes them with `make` instead of a Placeholder (then calls `added` once the
// component is on its GameObject), and Instantiate clones them with `clone` (falling back to `make` when null).
using ComponentMaker = Component* (*)();
using ComponentCloner = Component* (*)(const Component* src);
using ComponentAdded = void (*)(Component* c);
void register_component_maker(const char* class_full_name, ComponentMaker make, ComponentCloner clone = nullptr,
                              ComponentAdded added = nullptr);

// Stack-buffered Component* sink for GetComponents* icalls (zero heap allocations for <= 16 matches,
// seamless std::vector fallback for larger results).
struct ComponentBuffer {
    static constexpr size_t kInlineCap = 16;
    Component* inline_buf[kInlineCap];
    size_t inline_count = 0;
    std::vector<Component*> heap;

    void push_back(Component* c) {
        if (heap.empty() && inline_count < kInlineCap) {
            inline_buf[inline_count++] = c;
            return;
        }
        if (heap.empty()) {
            heap.reserve(kInlineCap * 2);
            heap.assign(inline_buf, inline_buf + inline_count);
        }
        heap.push_back(c);
    }
    Component* const* data() const noexcept { return heap.empty() ? inline_buf : heap.data(); }
    size_t size() const noexcept { return heap.empty() ? inline_count : heap.size(); }
    bool empty() const noexcept { return size() == 0; }
};

// First component of `go` whose managed class is `klass` or derives from it.
Component* get_component(GameObject* go, Il2CppClass* klass);
Component* get_component_by_name(GameObject* go, const std::string& name);
Component* get_component_in_children(GameObject* go, Il2CppClass* klass, bool include_inactive);
Component* get_component_in_parent(GameObject* go, Il2CppClass* klass, bool include_inactive);
void get_components(GameObject* go, Il2CppClass* klass, bool recursive, bool include_inactive, bool reverse,
                    std::vector<Component*>& out);
void get_components(GameObject* go, Il2CppClass* klass, bool recursive, bool include_inactive, bool reverse,
                    ComponentBuffer& out);

// GameObject.SetActive / Behaviour.enabled / Transform.SetParent lifecycle transitions (Awake, OnEnable, OnDisable).
void set_active(GameObject* go, bool active, bool from_animator = false);
void set_behaviour_enabled(Behaviour* b, bool enabled, bool from_animator = false);
// Returns true iff `t` was actually reparented (false for no-ops, cycles, or rejected destroy-phase reparents).
bool set_parent(Transform* t, Transform* new_parent, bool world_position_stays);

// Object.Instantiate: deep-clones a GameObject/Component hierarchy (remapping internal references)
// or a single ScriptableObject/Object, then runs Awake/OnEnable synchronously on active clones.
Object* instantiate(Object* original, Transform* parent = nullptr, bool world_position_stays = false,
                    const Vector3* pos = nullptr, const Quaternion* rot = nullptr);

// Object.Destroy / Object.DestroyImmediate.
void destroy(Object* obj, float delay = 0.0f);
void destroy_immediate(Object* obj, bool allow_destroying_assets = false, bool disable_children_first = false);
// Internal bulk retirement for persistent assets (e.g. AssetBundle.Unload(true)), bypassing
// destroy_immediate's persistent_asset guard. Sorts holders before leaf assets, forgets asset
// cache/origin entries, runs subsystem forget batches, retires objects, and flushes graveyard when safe.
void retire_assets_batch(std::vector<Object*> doomed);

// ScriptableObject.CreateInstance(type).
Object* create_scriptable_object(Il2CppClass* klass);

// The log line of a scene load: "LoadScene(<build index> '<name>', mode=Single|Additive) -> handle H (N GameObjects,
// M scripts) [frame F]", or "[before frame 0]" for the first scene (frame < 0). Tools that line a run up with another
// by scene loads read the frame from it: other lines can go hundreds of frames without naming one.
std::string scene_load_log_line(int32_t build_index, const std::string& name, int32_t load_mode, int32_t handle,
                                size_t game_objects, size_t scripts, int64_t frame);

// PlayableDirector playback & evaluation (minimal time + ActivationTrack + stopped/played/paused).
void director_play(PlayableDirector* pd);
// TimelineAsset.duration: FixedLength (1) is the fixed duration; BasedOnClips (0) is one tick (1e-12 s) before the
// clips' end, as in Unity, so a clip that runs to the end is still on at the end (Hold, and None's last evaluation).
double timeline_asset_duration(int32_t duration_mode, double fixed_duration, double clips_end);
// Unity Timeline's TimeUtility.GetAnimationClipLength: 0 for null/empty clips, else clip.length rounded to nearest
// even frame at clip.frameRate (when > 0) and divided back in double precision.
double timeline_animation_clip_length(const AnimationClip* clip);
void director_stop(PlayableDirector* pd);
void director_pause(PlayableDirector* pd);
void director_resume(PlayableDirector* pd);
void director_set_time(PlayableDirector* pd, double value);
// PlayableHandle.SetTime on the root playable: updates time directly without marking time_dirty, clearing any
// pending director.time seek and bumping play_epoch.
void director_set_root_time(PlayableDirector* pd, double value);
void director_set_wrap_mode(PlayableDirector* pd, int32_t mode);
void director_evaluate(PlayableDirector* pd);
// Flushes ActivationTrack post-playback actions queued by director_stop() (Unity runs ActivationMixerPlayable's
// OnPlayableDestroy at Update.DirectorUpdate or PostLateUpdate rather than synchronously inside Stop()).
void flush_director_post_playback();
double director_duration(PlayableDirector* pd);
// Moves the director's time by dt (its root playable's speed scales it, a paused root holds it) and evaluates it, with
// its wrap mode at either end (a negative speed stops at 0 in Hold and None, and wraps in Loop): the per-frame update,
// and PlayableGraph.Evaluate(dt).
void director_advance(PlayableDirector* pd, double dt);
// PlayableDirector.RebuildGraph: the graph there is goes (its activation post-playback runs) and a new one is made
// (new version, root speed 1), also before the first Play; playback stays as it was.
void director_rebuild_graph(PlayableDirector* pd);
// Surgical generic-binding updates (SetGenericBinding / ClearGenericBinding / RebindPlayableGraphOutputs):
// update only the targeted track in place without releasing sibling AnimationTracks or clearing
// ActivationTrack Revert initial states.
void director_set_generic_binding(PlayableDirector* pd, Object* key, Object* value);
void director_clear_generic_binding(PlayableDirector* pd, Object* key);
void director_rebind_outputs(PlayableDirector* pd);
// The director is being destroyed: its graph goes with it, running its activation post-playback.
void director_destroyed(PlayableDirector* pd);
void director_deactivate(PlayableDirector* pd);
void director_set_enabled(PlayableDirector* pd, bool enabled);

// A director's PlayableGraph as scripts hold it (UnityEngine.Playables.PlayableGraph, and the same pair for its root
// PlayableHandle): the director's instance id and the graph's version. Zero while the director has no graph, from
// Play() or RebuildGraph until Stop().
struct PlayableGraphHandle {
    intptr_t handle = 0;
    uint32_t version = 0;
};
PlayableGraphHandle director_graph(const PlayableDirector* pd);
// The director whose current graph this is; null for a null handle, a graph since destroyed, or a destroyed director.
PlayableDirector* director_of_graph(const PlayableGraphHandle& g);

// Multi-scene management & DontDestroyOnLoad.
struct SceneRecord {
    int32_t handle = 0;        // >0 for loaded/loading scenes, -1 for DontDestroyOnLoad
    int32_t build_index = -1;
    std::string path;
    std::string name;
    bool loaded = true;
    bool loading = false;      // true while LoadSceneAsync is pending activation
};
void dont_destroy_on_load(Object* obj);
int32_t scene_count();
int32_t loaded_scene_count();
int32_t active_scene_handle();
bool scene_is_loaded(int32_t handle);
bool can_streamed_level_be_loaded(const std::string& name_or_path);
bool can_streamed_level_be_loaded(int32_t build_index);
int32_t build_index_by_scene_path(const std::string& name_or_path);
bool set_active_scene(int32_t handle);
const SceneRecord* find_scene(int32_t handle);
int32_t scene_at(int32_t index);
int32_t scene_by_name(const std::string& name);
int32_t scene_by_path(const std::string& path);
int32_t scene_by_build_index(int32_t build_index);
int32_t load_scene_runtime(const std::string& name_or_path, int32_t build_index, int32_t load_mode);
intptr_t queue_load_scene_async(const std::string& name_or_path, int32_t build_index, int32_t load_mode,
                                bool must_complete_next_frame);
// Unloads now (SceneManager.UnloadScene). A nested unload of a scene already unloading does nothing.
bool unload_scene_runtime(int32_t handle);
int32_t scene_handle_by_name_or_index(const std::string& name_or_path, int32_t build_index);
// SceneManager.UnloadSceneAsync: queued behind earlier scene operations. 0 when the scene isn't loaded.
intptr_t queue_unload_scene_async(int32_t handle);
std::vector<GameObject*> scene_root_game_objects(int32_t handle);
// Of `doomed` (the unwrapped standalone objects of a scene being unloaded), the ones something outside `doomed` still
// reaches through native references. Roots: every live object not in `doomed` (surviving GameObjects' components,
// persistent and DontDestroyOnLoad objects, other scenes, wrapped objects kept by the unload), the global shader
// properties and live MaterialPropertyBlocks. Edges, followed transitively: camera targets, animator controllers,
// their base controllers, clips and overrides, avatars, director timelines and bindings, audio clips, material
// shaders and textures. Doomed objects are never roots. Managed fields are not scanned: the unload keeps every object
// managed code has seen.
std::unordered_set<Object*> still_referenced_scene_objects(const std::vector<Object*>& doomed);
struct UnloadUnusedAssetsStats {
    size_t unloaded = 0;
    size_t kept = 0;
    size_t textures = 0;
    size_t sprites = 0;
    size_t materials = 0;
    size_t meshes = 0;
    size_t animation_clips = 0;
    size_t audio_clips = 0;
    size_t prefabs = 0;
    size_t other = 0;
    bool gc_probed = false;
};
// Implements Unity's Resources.UnloadUnusedAssets() (also called by LoadSceneMode.Single after unloading old scenes):
// frees persistent, orphaned scene-standalone, and unreferenced runtime assets not reachable from live scenes,
// DontDestroyOnLoad, native engine holders, or the managed heap, so subsequent loads cleanly reload them from disk.
UnloadUnusedAssetsStats unload_unused_assets(const char* where = nullptr);
// Records an object (GameObject, Renderer, CanvasRenderer, Material, Animator, etc.) whose
// texture-bearing references changed while a post-Start texture prewarm is pending.
void note_post_start_prewarm_dirty(const Object* obj);
// TEST-ONLY seams for post-Start prewarm dedup and trivial-scene UnloadUnusedAssets skip verification.
size_t run_post_start_prewarm_for_test();
uint64_t unload_unused_run_count_for_test();
uint64_t unload_unused_skip_count_for_test();
void set_trivial_unload_c_heap_probe_for_test(int64_t (*probe)());
// TEST-ONLY seams for tests/player/scene_lifetime_test.cpp:
// - add_empty_scene_for_test registers a loaded scene whose file "made" `standalone` (reclaimed at its unload);
// - load_empty_scene_for_test runs LoadScene's sequence (Single unload, Awake/OnEnable -> `on_awake`,
//   activeSceneChanged, sceneLoaded) for a scene with no objects;
// - the observers see activeSceneChanged as (previous, next) handle pairs, and sceneLoaded.
int32_t add_empty_scene_for_test(const std::string& name, const std::vector<Object*>& standalone = {});
int32_t load_empty_scene_for_test(const std::string& name, int32_t load_mode, void (*on_awake)(int32_t handle));
int32_t load_scene_for_test(const std::string& name, int32_t load_mode,
                            const std::function<void(std::vector<GameObject*>&, std::vector<Object*>&)>& populate,
                            void (*on_awake)(int32_t handle) = nullptr);
using ActiveSceneChangedObserver = void (*)(int32_t prev_handle, int32_t next_handle);
void set_active_scene_changed_observer_for_test(ActiveSceneChangedObserver observer);
using SceneLoadedObserver = void (*)(int32_t handle);
void set_scene_loaded_observer_for_test(SceneLoadedObserver observer);
using SceneUnloadedObserver = void (*)(int32_t handle);
void set_scene_unloaded_observer_for_test(SceneUnloadedObserver observer);
// TEST-ONLY: parity verification between for_each_native_ref() and source_ref_mask().
std::vector<ClassID> native_ref_source_classes_for_test();
uint32_t source_ref_mask_for_test(ClassID id, bool component);
bool verify_native_ref_mask_for_test(Object* o);
void move_game_object_to_scene(GameObject* go, int32_t handle);
// SceneManager.MergeScenes: the source scene's root GameObjects move to the destination, the source is unloaded
// (sceneUnloaded), and when it was the active scene the destination becomes active. Merging a scene into itself
// does nothing. False (Unity throws ArgumentException) when either scene isn't loaded.
bool merge_scenes(int32_t source, int32_t destination);

// AsyncOperation native handles (owned by the player; safe across GC finalizer calls).
intptr_t create_completed_async_op();
intptr_t queue_resource_request(int32_t retained_object_id = 0);
intptr_t queue_async_op_with_payload(std::shared_ptr<void> payload,
                                     std::vector<int32_t> retained_object_ids = {});
std::shared_ptr<void> async_op_payload(intptr_t op_id);
// Synchronously completes a pending non-scene AsyncOperation (e.g. AssetBundleCreateRequest.assetBundle,
// AssetBundleRequest.asset / allAssets, AssetBundleUnloadOperation.WaitForCompletion), marking isDone = true,
// progress = 1.0f, removing it from the pending queue, and invoking completed callbacks cleanly.
void async_op_complete_now(intptr_t op_id);
void async_op_set_managed(intptr_t op_id, Il2CppObject* self);
void async_op_destroy(intptr_t op_id);
// TEST-ONLY seams for AsyncOperation queue & streamed-scene activation tests.
void tick_async_scene_ops_for_test(const std::string& where = "test", bool startup = false);
using AsyncOpCompletedObserver = void (*)(intptr_t op_id);
void set_async_op_completed_observer_for_test(AsyncOpCompletedObserver observer);
bool async_op_is_done(intptr_t op_id);
// Start-up's managed engine init: whether the method of this UnityEngine class (ClassLibraryInitializer,
// UnitySynchronizationContext) is skipped. Only ClassLibraryInitializer.Init, and only in a build that couldn't
// compile it (il2cpp::radical_method_invokable says so); every other engine init runs, and fails as usual.
bool skip_engine_init(const char* klass, const MethodInfo* method);
// A coroutine's yielded AsyncOperation (or subclass) wrapper: done when the native operation its m_Ptr names is, read
// directly (Unity 6's isDone is an icall, which no AOT build invokes by reflection); a wrapper without one asks its
// managed get_isDone. True for null.
bool async_op_wrapper_is_done(Il2CppObject* op_obj);
float async_op_progress(intptr_t op_id);
int32_t async_op_get_priority(intptr_t op_id);
void async_op_set_priority(intptr_t op_id, int32_t value);
bool async_op_get_allow_activation(intptr_t op_id);
void async_op_set_allow_activation(intptr_t op_id, bool value);

// Coroutines & Invoke.
// Calls a message the engine sends a script outside the player core's own dispatch (an AnimationEvent) on `self`,
// mb's wrapper; when the method returns IEnumerator the enumerator it returns runs as a coroutine on mb, as Unity
// does for an event naming a coroutine. False if it threw.
bool invoke_message(MonoBehaviour* mb, Il2CppObject* self, const MethodInfo* method, void** args, const char* what);
Il2CppObject* start_coroutine(MonoBehaviour* owner, Il2CppObject* enumerator, const std::string& method_name = {});
Il2CppObject* start_coroutine_by_name(MonoBehaviour* owner, const std::string& method_name, Il2CppObject* arg);
void stop_coroutine_ptr(MonoBehaviour* owner, intptr_t coroutine_ptr);
void stop_coroutine_enumerator(MonoBehaviour* owner, Il2CppObject* enumerator);
void stop_coroutine_name(MonoBehaviour* owner, const std::string& method_name);
void stop_all_coroutines(MonoBehaviour* owner);
void release_coroutine_ptr(intptr_t coroutine_ptr);
void invoke_delayed(MonoBehaviour* owner, const std::string& method_name, float delay, float repeat_rate);
void cancel_invoke(MonoBehaviour* owner, const std::string& method_name = {});
bool is_invoking(MonoBehaviour* owner, const std::string& method_name = {});

std::vector<Camera*> cameras();

// active_in_hierarchy() and active_in_hierarchy_for_scripts(): player/active.h.
// GameObject.SendMessage: calls the method `name` on every script of an active GameObject, enabled or not, with
// `value` when the method takes one parameter it fits, or none. With SendMessageOptions.RequireReceiver (0) and no
// receiver, logs it once per message name. Returns whether a script received it.
bool send_message(GameObject* go, const std::string& name, Il2CppObject* value, int32_t options);
// Unity's "SendMessage <name> has no receiver!" error (SendMessageOptions.RequireReceiver with no receiver).
void log_no_receiver(const std::string& name);
// MonoBehaviour.OnCancellationTokenCreated: the script's destroy will raise its destroyCancellationToken; one first
// asked for after the destroy raised it is cancelled at once.
void note_cancellation_token_created(MonoBehaviour* mb);

// GameObject.FindGameObjectsWithTag: the active scene GameObjects (no prefab assets) with that tag, sorted by instance_id.
std::vector<GameObject*> game_objects_with_tag(const std::string& tag);
// GameObject.FindWithTag: the active scene GameObject with that tag having the smallest instance_id (or null).
GameObject* find_game_object_with_tag(const std::string& tag);
// GameObject.Find: the first active scene GameObject named `path`; a path with '/' names its parents too (each part the
// parent of the next), and a leading '/' means the first part is a root. Of several matches, the one that became active
// first (Unity's active-object list: an object deactivated and activated again goes after the others), objects activated
// together in hierarchy order at the time. From a name index kept between calls: a call neither scans the object registry nor
// allocates (the index is rebuilt after a GameObject is made, destroyed or renamed).
GameObject* find_game_object(std::string_view path);

// Unity's hierarchy messages (OnCanvasGroupChanged, OnTransformParentChanged): the parameterless message to every
// awakened script on `root` and on its active descendants, parents first, enabled or not (as SendMessage). Scripts
// destroyed or deactivated by an earlier one are skipped.
void send_hierarchy_message(GameObject* root, const char* message);

// Unity's OnTransformChildrenChanged: the parameterless message to every script directly on `parent` only (never
// ancestors or children), in live component index order, regardless of enabled state, activeInHierarchy, or
// persistent_asset. Skips destroyed, destroying, and unloading-scene parents.
void send_transform_children_changed(GameObject* parent);

// A physics message (OnTriggerEnter2D, OnCollisionStay2D, ...) to every script on `go`, enabled or not, as Unity sends
// them: the overload with one parameter gets `arg`, else the parameterless one is called. Nothing when `go` is
// inactive or gone. has_physics_message: whether any script on `go` would receive it (so callers can skip building
// the argument).
enum PhysicsMsgBit : uint8_t {
    kPhysicsTriggerEnter2D   = 1u << 0,
    kPhysicsTriggerStay2D    = 1u << 1,
    kPhysicsTriggerExit2D    = 1u << 2,
    kPhysicsCollisionEnter2D = 1u << 3,
    kPhysicsCollisionStay2D  = 1u << 4,
    kPhysicsCollisionExit2D  = 1u << 5,
};
enum Physics3DMsgBit : uint8_t {
    kPhysicsTriggerEnter3D   = 1u << 0,
    kPhysicsTriggerStay3D    = 1u << 1,
    kPhysicsTriggerExit3D    = 1u << 2,
    kPhysicsCollisionEnter3D = 1u << 3,
    kPhysicsCollisionStay3D  = 1u << 4,
    kPhysicsCollisionExit3D  = 1u << 5,
};
enum class Physics2DMessage : uint8_t {
    TriggerEnter2D = 0,
    TriggerStay2D = 1,
    TriggerExit2D = 2,
    CollisionEnter2D = 3,
    CollisionStay2D = 4,
    CollisionExit2D = 5,
};
enum class Physics3DMessage : uint8_t {
    TriggerEnter = 0,
    TriggerStay = 1,
    TriggerExit = 2,
    CollisionEnter = 3,
    CollisionStay = 4,
    CollisionExit = 5,
};
void send_physics_message(GameObject* go, const char* message, Il2CppObject* arg);
void send_physics_message(GameObject* go, Physics2DMessage message, Il2CppObject* arg);
void send_physics_message(GameObject* go, Physics3DMessage message, Il2CppObject* arg);
bool has_physics_message(const GameObject* go, const char* message);
// Bitmask of PhysicsMsgBit for the 6 standard 2D physics callbacks implemented by any script on `go` (active or not).
uint8_t physics_message_mask(const GameObject* go);
// Bitmask of Physics3DMsgBit for the 6 standard 3D physics callbacks implemented by any script on `go` (active or not).
uint8_t physics3d_message_mask(const GameObject* go);
// TEST-ONLY: clears cached Physics2D method/mask tables (when unit tests swap fake IL2CPP tables).
void reset_physics_message_cache_for_test();

// Copies the project settings of the open game data (assets/settings.h) into `state`.
void apply_settings();

// Optional probe runner callback for `--probe` mode (implemented in the radical_probes library and
// registered by hosts that support `--probe`, leaving Vita game builds and unit tests without it).
using ProbeRunner = int (*)(const std::string& names);
void set_probe_runner(ProbeRunner fn);

// Runs test probes by name ("all", or a comma-separated list; see probe.cpp in radical_probes).
// Returns the process exit code: 0 when every check passed.
int run_probes(const std::string& names);

// PlayerPrefs (bindings/prefs.cpp): write pending changes; forget the in-memory copy and read the file again.
void save_player_prefs();
void reload_player_prefs();

// The swap interval for presents (timing.h): vSyncCount, or 0 when the frame loop paces itself.
int present_interval();

// Tables the player keeps for its scripts, for the stats log's breakdown: GameObject.Find's name index, and the script
// lists (the execution-order list and its per-message lists, the tick lists, the pending Starts and Destroys).
struct TableMemory {
    HeapBytes find_index, script_lists;
};
TableMemory table_memory();

// Runs the game: the first scene from the data, Awake/OnEnable/Start, then `frames` frames. Without open game
// data it fails (exit 1) before any script runs.
int run(const Options& options);

// Creates the native MonoBehaviour and its constructed managed wrapper. No messages.
MonoBehaviour* create_script(GameObject* go, Il2CppClass* script_class);

}  // namespace radical::player
