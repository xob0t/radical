// UnityEngine.Playables.PlayableGraph / PlayableHandle for a PlayableDirector's graph.
//
// Radical plays a director's timeline itself (player/player.cpp), without a graph of playables. Scripts still reach
// the graph through PlayableDirector.playableGraph, mostly to pause a cutscene and resume it later:
//
//     director.playableGraph.GetRootPlayable(0).SetSpeed(0);   // hold the timeline (a dialogue plays over it)
//     ...GetRootPlayable(0).SetSpeed(1);                        // and let it go on
//
// So a director's graph is a handle naming the director (player::PlayableGraphHandle), valid from Play() until
// Stop(), and its one root playable is the timeline: its speed scales the director's time step, its time and
// duration are the director's. Both structs are {IntPtr m_Handle; UInt32 m_Version}. Instance methods of these
// structs get the struct's address first. Other graphs (PlayableGraph.Create, Animator graphs) stay stubs: a null
// handle, which Unity reports as invalid.
#include <cstdint>

#include "core/object.h"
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

PlayableDirector* director_of(const ManagedHandle* h) {
    return h ? player::director_of_graph(PlayableGraphHandle{h->handle, h->version}) : nullptr;
}

void store(ManagedHandle* out, const PlayableGraphHandle& g) {
    if (out) *out = {g.handle, g.version};
}

}  // namespace

// --- PlayableDirector.playableGraph ---------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)",
              void, director_get_graph_handle, (intptr_t self, ManagedHandle* ret)) {
    store(ret, player::director_graph(object_cast<PlayableDirector>(self)));
}

// --- PlayableGraph --------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsValid()", bool, playable_graph_is_valid, (ManagedHandle* self)) {
    return director_of(self) != nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::IsPlaying()", bool, playable_graph_is_playing,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self);
    return pd && pd->play_state == 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableCount()", int32_t, playable_graph_root_count,
              (ManagedHandle* self)) {
    return director_of(self) ? 1 : 0;
}

// The timeline is the one root playable; any other index is a null handle.
RADICAL_ICALL("UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Int32,UnityEngine.Playables.PlayableHandle&)",
              void, playable_graph_get_root, (ManagedHandle* self, int32_t index, ManagedHandle* ret)) {
    PlayableDirector* pd = index == 0 ? director_of(self) : nullptr;
    store(ret, pd ? player::director_graph(pd) : PlayableGraphHandle{});
}

// --- PlayableHandle (the root playable) -----------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsNull()", bool, playable_handle_is_null, (ManagedHandle* self)) {
    return !self || !self->handle;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::IsValid()", bool, playable_handle_is_valid,
              (ManagedHandle* self)) {
    return director_of(self) != nullptr;
}

// Unity throws for an invalid handle; here it reads as 0 and writes are dropped.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetSpeed()", double, playable_handle_get_speed,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self);
    return pd ? pd->root_speed : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::SetSpeed(System.Double)", void, playable_handle_set_speed,
              (ManagedHandle* self, double value)) {
    if (PlayableDirector* pd = director_of(self)) pd->root_speed = value;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetTime()", double, playable_handle_get_time,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self);
    return pd ? pd->time : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetDuration()", double, playable_handle_get_duration,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self);
    return pd ? player::director_duration(pd) : 0.0;
}

// PlayState: 0 Paused, 1 Playing.
RADICAL_ICALL("UnityEngine.Playables.PlayableHandle::GetPlayState()", int32_t, playable_handle_get_play_state,
              (ManagedHandle* self)) {
    PlayableDirector* pd = director_of(self);
    return pd ? pd->play_state : 0;
}
