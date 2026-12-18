// UnityEngine.Playables.PlayableGraph / PlayableHandle for a PlayableDirector's graph.
//
// Radical plays a director's timeline itself (player/player.cpp), without a graph of playables. Scripts still reach
// the graph through PlayableDirector.playableGraph, mostly to pause a cutscene and resume it later:
//
//     director.playableGraph.GetRootPlayable(0).SetSpeed(0);   // hold the timeline (a dialogue plays over it)
//     ...GetRootPlayable(0).SetSpeed(1);                        // and let it go on
//
// So a director's graph is a handle naming the director (player::PlayableGraphHandle), valid from Play() (or
// RebuildGraph) until Stop(), and its one playable, the root, is the timeline: its speed scales the director's time
// step and Pause() holds it; its time, duration and wrap mode are the director's; graph.Evaluate(dt) advances it (a
// Manual director moves only so). The track and clip playables under the root aren't modelled: the graph reports one
// playable and no outputs, the root no inputs or outputs, and says so once in the log. Other graphs
// (PlayableGraph.Create, Animator graphs) stay null handles, which Unity reports as invalid. Both structs are
// {IntPtr m_Handle; UInt32 m_Version}; instance methods of these structs get the struct's address first.
#include <cstdint>
#include <set>
#include <string>

#include "core/log.h"
#include "core/object.h"
#include "player/director.h"
#include "player/player.h"
#include "scripting/icalls.h"

using namespace radical;
using player::PlayableGraphHandle;

namespace {

// UnityEngine.Playables.PlayableGraph and PlayableHandle.
struct ManagedHandle {
    intptr_t handle;
    uint32_t version;
};
static_assert(sizeof(ManagedHandle) == sizeof(void*) * 2, "PlayableGraph/PlayableHandle: IntPtr + UInt32");

// Logs each limitation once (Unity throws for an invalid handle; here the read is 0 and a write is dropped).
void once(const std::string& what) {
    RWARN_ONCE_KEY("playables", what.c_str(), "%s", what.c_str());
}

PlayableDirector* director_of(const ManagedHandle* h, const char* api) {
    PlayableDirector* pd = h ? player::director_of_graph(PlayableGraphHandle{h->handle, h->version}) : nullptr;
    if (!pd && h && h->handle) once(std::string(api) + " on a stopped or destroyed graph: Unity throws; ignored");
    return pd;
}

void store(ManagedHandle* out, const PlayableGraphHandle& g) {
    if (out) *out = {g.handle, g.version};
}

bool root_done(const PlayableDirector* pd) {
    return pd->duration > 0.0 && pd->wrap_mode != 1 && pd->time >= pd->duration;
}

}  // namespace

// --- PlayableDirector.playableGraph ---------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)",
              void, director_get_graph_handle, (intptr_t self, ManagedHandle* ret)) {
    store(ret, player::director_graph(object_cast<PlayableDirector>(self)));
}

// --- PlayableGraph --------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsValid()", bool, playable_graph_is_valid, (ManagedHandle* self)) {
    return self && player::director_of_graph(PlayableGraphHandle{self->handle, self->version}) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsPlaying()", bool, playable_graph_is_playing,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.IsPlaying");
    return pd && pd->play_state == 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsDone()", bool, playable_graph_is_done, (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.IsDone");
    return pd && root_done(pd);
}

// Advances the timeline by dt, whatever its update mode: how a Manual director moves.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::Evaluate(System.Single)", void, playable_graph_evaluate,
              (ManagedHandle* self, float dt)) {
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.Evaluate")) player::director_advance(pd, double(dt));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetTimeUpdateMode()", int32_t, playable_graph_get_update_mode,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.GetTimeUpdateMode");
    return pd ? pd->update_mode : 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::SetTimeUpdateMode(UnityEngine.Playables.DirectorUpdateMode)", void,
              playable_graph_set_update_mode, (ManagedHandle* self, int32_t mode)) {
    if (PlayableDirector* pd = director_of(self, "PlayableGraph.SetTimeUpdateMode")) pd->update_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetPlayableCount()", int32_t, playable_graph_playable_count,
              (ManagedHandle* self)) {
    if (!director_of(self, "PlayableGraph.GetPlayableCount")) return 0;
    once("PlayableGraph.GetPlayableCount: a director's graph has only its root here (no track or clip playables)");
    return 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableCount()", int32_t, playable_graph_root_count,
              (ManagedHandle* self)) {
    return director_of(self, "PlayableGraph.GetRootPlayableCount") ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetOutputCount()", int32_t, playable_graph_output_count,
              (ManagedHandle* self)) {
    if (director_of(self, "PlayableGraph.GetOutputCount"))
        once("PlayableGraph.GetOutputCount: a director's graph has no playable outputs here (tracks drive their "
             "bindings directly)");
    return 0;
}

// The timeline is the one root playable; any other index is a null handle.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_get_root, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
    PlayableDirector* pd = director_of(self, "PlayableGraph.GetRootPlayable");
    if (pd && index != 0)
        once("PlayableGraph.GetRootPlayable(" + std::to_string(index) + "): a director's graph has one root");
    store(ret, pd && index == 0 ? player::director_graph(pd) : PlayableGraphHandle{});
}

// --- PlayableHandle (the root playable) -----------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsNull()", bool, playable_handle_is_null, (ManagedHandle* self)) {
    return !self || !self->handle;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsValid()", bool, playable_handle_is_valid,
              (ManagedHandle* self)) {
    return self && player::director_of_graph(PlayableGraphHandle{self->handle, self->version}) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetGraph_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableGraph&)",
              void, playable_handle_get_graph, (ManagedHandle* self, ManagedHandle* ret)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetGraph");
    store(ret, pd ? player::director_graph(pd) : PlayableGraphHandle{});
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetSpeed()", double, playable_handle_get_speed,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetSpeed");
    return pd ? pd->root_speed : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetSpeed(System.Double)", void, playable_handle_set_speed,
              (ManagedHandle* self, double value)) {
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetSpeed")) pd->root_speed = value;
}

// PlayState: 0 Paused, 1 Playing. The root's own state: a paused director's graph stops, its root stays Playing.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayState()", int32_t, playable_handle_get_play_state,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetPlayState");
    return pd && !pd->root_paused ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::Play()", void, playable_handle_play, (ManagedHandle* self)) {
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.Play")) pd->root_paused = false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::Pause()", void, playable_handle_pause, (ManagedHandle* self)) {
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.Pause")) pd->root_paused = true;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTime()", double, playable_handle_get_time,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetTime");
    return pd ? pd->time : 0.0;
}

// Like PlayableDirector.time: the timeline is evaluated there on its next update or Evaluate.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetTime(System.Double)", void, playable_handle_set_time,
              (ManagedHandle* self, double value)) {
    if (PlayableDirector* pd = director_of(self, "PlayableHandle.SetTime")) {
        pd->time = value;
        pd->eval_done = false;
        pd->end_evaluated = false;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetDuration()", double, playable_handle_get_duration,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetDuration");
    return pd ? player::director_duration(pd) : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsDone()", bool, playable_handle_is_done, (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.IsDone");
    return pd && root_done(pd);
}

// DirectorWrapMode: 0 Hold, 1 Loop, 2 None.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTimeWrapMode()", int32_t, playable_handle_get_wrap_mode,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self, "PlayableHandle.GetTimeWrapMode");
    return pd ? pd->wrap_mode : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetInputCount()", int32_t, playable_handle_input_count,
              (ManagedHandle* self)) {
    if (director_of(self, "PlayableHandle.GetInputCount"))
        once("PlayableHandle.GetInputCount: a director's root has no track playables here");
    return 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetOutputCount()", int32_t, playable_handle_output_count,
              (ManagedHandle* self)) {
    if (director_of(self, "PlayableHandle.GetOutputCount"))
        once("PlayableHandle.GetOutputCount: a director's root has no playable outputs here");
    return 0;
}
