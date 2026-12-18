// Timeline's clip timing for a PlayableDirector's AnimationTracks (player/player.cpp evaluates the tracks,
// animation/animator_timeline.cpp applies the pose).
#pragma once

#include "core/object.h"
#include "player/director.h"

namespace radical::anim {

// A clip's local time at timeline time t (TimelineClip.ToLocalTime with its extrapolation: None, Hold, Loop,
// PingPong, Continue) and its weight, as Timeline's RuntimeClip.EvaluateAt gives it: inside the clip its mix in
// and out (the authored mix curves, else Timeline's ease-in-out defaults); in pre-extrapolation the mix-in
// curve's value at the clip's start, in post-extrapolation the mix-out curve's at its end. A track's recorded
// infinite clip plays at timeline time less its offset over the whole timeline. False outside the clip and its
// extrapolation. `at_end`: the director holds its last frame, which still shows a clip ending there.
bool timeline_clip_at(const PlayableDirector::AnimationClipState& c, double t, bool at_end, double& local,
                      float& weight);

// Unity Timeline's Extrapolation.CalculateExtrapolationTimes(): sorts clips by start time and recomputes each
// clip's pre_time and post_time from the surrounding gaps, suppressing extrapolation across overlapping clips
// (script-created TimelineAssets serialize 0 for both).
void calculate_extrapolation_times(std::vector<PlayableDirector::AnimationClipState>& clips);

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
