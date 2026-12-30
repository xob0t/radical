// PlayableGraph lifecycle hooks called by PlayableDirector (player/director.cpp) into bindings/playables.cpp.
#pragma once

#include "player/player.h"

namespace radical::bindings {

// Releases all PlayableNode/PlayableOutput handles, stops any AudioClipPlayable voices, and drops all GC
// references belonging to `graph`. Safe to call for a graph with no registered nodes/outputs.
void playables_release_graph(player::PlayableGraphHandle graph);

// Stops all active AudioClipPlayable voices belonging to `graph` while keeping the graph's handles alive.
void playables_stop_graph_audio(player::PlayableGraphHandle graph);

}  // namespace radical::bindings
