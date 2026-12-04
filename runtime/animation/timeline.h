// Timeline's clip timing for a PlayableDirector's AnimationTracks (player/player.cpp evaluates the tracks,
// animation/animator.cpp applies the pose).
#pragma once

#include "core/object.h"

namespace radical::anim {

// A clip's local time at timeline time t (TimelineClip.ToLocalTime with its extrapolation: None, Hold, Loop,
// PingPong, Continue) and its weight, as Timeline's RuntimeClip.EvaluateAt gives it: inside the clip its mix in
// and out (the authored mix curves, else Timeline's ease-in-out defaults); in pre-extrapolation the mix-in
// curve's value at the clip's start, in post-extrapolation the mix-out curve's at its end. A track's recorded
// infinite clip plays at timeline time less its offset over the whole timeline. False outside the clip and its
// extrapolation. `at_end`: the director holds its last frame, which still shows a clip ending there.
bool timeline_clip_at(const PlayableDirector::AnimationClipState& c, double t, bool at_end, double& local,
                      float& weight);

}  // namespace radical::anim
