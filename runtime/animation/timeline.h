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

// The clip-local interval [prev_local, cur_local] the step from timeline time prev_t to t played, for replaying
// activation pulses that step skipped. Only a step played linearly inside the clip's body ([start, end], where
// local = (t - start) * time_scale + clip_in) has one; `fresh` when prev_t was before the clip contributed at all
// (prev_local is then clip_in, its entry). False when either end is in pre- or post-extrapolation (Hold, Loop,
// PingPong and Continue remap or freeze local time, so the two ends are not one forward interval of the source),
// when time went backwards, or for a recorded infinite clip stepped from before its start.
bool timeline_clip_interval(const PlayableDirector::AnimationClipState& c, double prev_t, double t, double& prev_local,
                            double& cur_local, bool& fresh);

// Unity's Quaternion.Euler (degrees; Z, then X, then Y).
Quaternion euler_degrees(const Vector3& e);

// What an AnimationTrack's root transform offsets come from, read from the top-level track (an override track
// takes its parent's offset mode and track transform, and keeps its own clips' offsets: AnimationTrack's
// CompileTrackPlayable / CreateInfiniteTrackPlayable).
struct TrackOffsetSource {
    int32_t track_offset = 0;    // AnimationTrack.m_TrackOffset: 0 ApplyTransformOffsets, 1 ApplySceneOffsets, 2 Auto
    bool has_controller = false;  // the bound Animator has a controller (Auto -> SceneOffsetLegacy)
    Vector3 position{0, 0, 0};    // the track's m_Position
    Vector3 euler{0, 0, 0};       // the track's m_EulerAngles (Timeline 1.8 keeps rotations as Euler angles)
};
// A clip's root offset (its AnimationPlayableAsset m_Position / m_EulerAngles, or the track's infinite clip offset)
// under its track's: false when Timeline applies none (SceneOffsetLegacy; ApplySceneOffsets isn't modelled). Else
// pos/rot, the track's offset composed over the clip's (AnimationOffsetPlayable over each).
bool timeline_root_offset(const TrackOffsetSource& track, const Vector3& clip_position, const Vector3& clip_euler,
                          Vector3& pos, Quaternion& rot);

}  // namespace radical::anim
