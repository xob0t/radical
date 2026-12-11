// What player.cpp and the files split out of it share (coroutines.cpp: coroutines and Invoke; director.cpp: the
// PlayableDirector and its Timeline). Private to runtime/player: everything else goes through player/player.h.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>

#include "core/object.h"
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

bool returns_enumerator(const MethodInfo* method);
void start_message_coroutine(int32_t mb_id, Il2CppObject* enumerator, const char* message);
bool send(MonoBehaviour* mb, const MethodInfo* method, const char* message, void** args = nullptr,
          bool coroutine = false);

inline FieldInfo* find_field_hier(Il2CppClass* klass, const char* name) {
    for (Il2CppClass* k = klass; k; k = il2cpp::il2cpp_class_get_parent(k))
        if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(k, name)) return f;
    return nullptr;
}

// Scenes being unloaded: a nested unload of one of them (from OnDisable/OnDestroy) does nothing.
extern std::unordered_set<int32_t> g_unloading_scenes;

void invoke_dn2cpp_action1(Il2CppObject* del, Il2CppObject* arg);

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

}  // namespace radical::player
