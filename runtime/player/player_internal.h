// What player.cpp and the files split out of it share (coroutines.cpp: coroutines and Invoke; director.cpp: the
// PlayableDirector and its Timeline; scene.cpp: scene ownership). Private to runtime/player: everything else goes
// through player/player.h.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "scripting/il2cpp_api.h"

namespace radical::player {

// ---- player.cpp ----

inline MonoBehaviour* live_mono_behaviour(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::MonoBehaviour) ? static_cast<MonoBehaviour*>(o) : nullptr;
}

inline GameObject* live_game_object(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::GameObject) ? static_cast<GameObject*>(o) : nullptr;
}

inline PlayableDirector* live_director(int32_t id) {
    Object* o = find_object(id);
    return (o && o->class_id == ClassID::PlayableDirector) ? static_cast<PlayableDirector*>(o) : nullptr;
}

void flush_graveyard_and_prune_ticks();
void awake_and_enable(MonoBehaviour* mb);
void dispatch_on_level_was_loaded(int32_t build_index);
void collect_hierarchy(GameObject* root, std::vector<GameObject*>& out);
bool returns_enumerator(const MethodInfo* method);
void start_message_coroutine(int32_t mb_id, Il2CppObject* enumerator, const char* message);
bool send(MonoBehaviour* mb, const MethodInfo* method, const char* message, void** args = nullptr,
          bool coroutine = false);

// Single-parameter matching and numeric coercion shared by SendMessage* and StartCoroutine(string, object).
enum class MessageNumericKind : uint8_t {
    None = 0,
    I1,
    U1,
    I2,
    U2,
    I4,
    U4,
    I8,
    U8,
    R4,
    R8,
};

struct MessageArgPlan {
    bool valid = false;
    bool value_type = false;  // direct unbox when src_numeric == None
    MessageNumericKind src_numeric = MessageNumericKind::None;
    MessageNumericKind dst_numeric = MessageNumericKind::None;
};

struct CoercedArgStorage {
    alignas(8) uint8_t bytes[8] = {};
};

MessageArgPlan plan_message_arg(const Il2CppType* param_type, Il2CppClass* param_class, Il2CppClass* value_class);
bool prepare_message_arg(const MessageArgPlan& plan, Il2CppObject* value, CoercedArgStorage& storage, void** out_arg);

inline FieldInfo* find_field_hier(Il2CppClass* klass, const char* name) {
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k))
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(k, name)) return f;
    return nullptr;
}

// ---- coroutines.cpp ----

enum class WaitKind { NextFrame, Time, FixedUpdate, EndOfFrame, AsyncOp, Coroutine, CustomYield };

extern int64_t g_coro_frame;  // -1 during initial scene Awake/OnEnable, then 0, 1, 2, ... per frame

void tick_coroutines(WaitKind phase, const std::string& where);
// The coroutines waiting on an operation that has just finished resume at once, in the order they were started, before
// its `completed` (Unity resumes them in the frame-start pass that finished it, not in the next coroutine pass).
void resume_coroutines_waiting_on(Il2CppObject* op_obj, const std::string& where);
void tick_invokes(const std::string& where);

// ---- director.cpp ----

void update_directors(const std::string& where);

// ---- scene.cpp ----

extern std::vector<SceneRecord> g_scenes;
extern int32_t g_active_scene_handle;
// The active scene SceneManager.activeSceneChanged last reported (the boot scene counts as reported).
extern int32_t g_reported_active_scene;
extern int32_t g_next_scene_handle;
// Scenes being unloaded: a nested unload of one of them (from OnDisable/OnDestroy) does nothing.
extern std::unordered_set<int32_t> g_unloading_scenes;
// Instance ids of the objects a scene's file made besides GameObjects and components.
extern std::unordered_map<int32_t, std::vector<int32_t>> g_scene_standalone_ids;

void tick_async_scene_ops(const std::string& where, bool startup = false);
// Collects native Objects retained by live AsyncOperations (e.g. AssetBundleRequest / ResourceRequest)
// so UnloadUnusedAssets keeps them alive until the AsyncOperation is finalized/destroyed.
void collect_async_op_roots(std::vector<Object*>& out);
void record_scene_standalone(int32_t handle, const std::vector<Object*>& objects,
                             const std::vector<GameObject*>& game_objects = {});
std::string scene_name_from_path(const std::string& path);
void fire_scene_loaded_event(int32_t scene_handle, int32_t load_mode);

// After a scene load: the shader warm-up and incremental post-Start texture prewarm wait for Start.
extern bool g_post_start_shader_warmup;
struct PendingPostStartPrewarm {
    int32_t scene_handle = 0;
    uint32_t creation_watermark = 0;
    uint64_t go_gen_watermark = 0;
};
extern std::vector<PendingPostStartPrewarm> g_post_start_prewarms;
extern std::unordered_set<int32_t> g_post_start_dirty_ids;
extern bool g_post_start_dirty_overflow;
void queue_post_start_prewarm(int32_t scene_handle);
void note_post_start_dirty_object(int32_t instance_id);
size_t flush_post_start_prewarms();

// Trivial-scene UnloadUnusedAssets deferral state (shared between scene.cpp and player.cpp).
bool skip_trivial_single_unload_enabled();
void note_unload_unused_assets_ran();
void note_scene_objects_unloaded(size_t gos, size_t standalone, bool had_heavy_asset = false);
bool should_skip_trivial_single_unload(size_t& out_gos, size_t& out_standalone, uint32_t& out_created,
                                       uint32_t& out_streak);

}  // namespace radical::player
