// The native PlayableDirector (UnityEngine.Playables.PlayableDirector) and its parsed Timeline tracks. player/director.cpp
// plays it; animation/timeline.h times its AnimationTracks.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "core/math.h"
#include "core/object.h"

namespace radical {

struct NativeAnimationCurve;
namespace audio {
struct Source;
}

class PlayableDirector final : public Behaviour {
public:
    PlayableDirector() : Behaviour(ClassID::PlayableDirector, DeferRegister{}) { register_object(); }
    ~PlayableDirector() override { begin_destroy(); }
    int32_t playable_asset_id = 0;
    int32_t initial_state = 1;  // 0 Paused, 1 Playing (playOnAwake)
    int32_t wrap_mode = 2;      // 0 Hold, 1 Loop, 2 None
    int32_t update_mode = 1;    // 0 DSPClock, 1 GameTime, 2 UnscaledGameTime, 3 Manual
    double initial_time = 0.0;
    double time = 0.0;
    double duration = 0.0;
    int32_t play_state = 0;     // 0 Paused, 1 Playing
    bool graph_active = false;  // true from Play() until Stop(), including while Paused
    // The PlayableGraph scripts reach through playableGraph: a new version each time a graph is made, so a handle to
    // a destroyed graph stops being valid, and its root playable's speed (time moves by dt * speed; 0 holds it).
    uint32_t graph_version = 0;
    double root_speed = 1.0;
    double root_previous_time = 0.0;
    bool root_paused = false;  // the root playable's Pause() (PlayableHandle.Pause): holds time like speed 0
    bool root_done = false;
    bool root_done_cleared = false;
    bool started_initial = false;
    bool resume_on_enable = false;  // paused by director.enabled = false while playing; resumes on enabled = true
    bool tracks_parsed = false;
    bool bindings_stale_on_stop = false;
    // Monotonic binding-mutation generation: bumped whenever surgical track rebinding modifies
    // animation_tracks (target change or root-offset refresh) so reentrant pose application in
    // evaluate_animation_tracks() never applies stale poses for tracks unbound mid-evaluation.
    uint64_t binding_epoch = 0;
    // The directors' pass (player.cpp's update_directors) it holds its start time on after Play(): Unity's director
    // doesn't advance on its first update after Play, so time is 0 at LateUpdate on the frame it is played from
    // Awake/playOnAwake, Start or Update, and on the next frame when it is played from another director's stopped
    // event.
    int64_t hold_pass = -1;
    // Play() made or restarted the graph and it hasn't been evaluated yet: Unity evaluates a played graph (its activation
    // and animation tracks) in its first directors' pass (hold_pass), not inside Play().
    bool eval_pending = false;
    // PlayableDirector.time = v: the next evaluation (Evaluate() or update_directors) consumes this and evaluates at
    // pd->time with dt = 0 (unclamped/unwrapped).
    bool time_dirty = false;
    // Explicit audio seek / loop-wrap flag: set by director_set_time, director_set_root_time, and Loop wraps so
    // evaluate_audio_tracks() and director_resume() re-seek active AudioTrack voices even for small (< 0.25 s) jumps.
    bool audio_seek_dirty = false;
    // Evaluate() on a playing DirectorWrapMode.None timeline with an ActivationTrack at time >= duration: Unity's
    // PlayableDirector.state reports Paused while update_directors still runs its end-clamp, evaluation, and stop.
    bool eval_done = false;
    // DirectorWrapMode.None without an ActivationTrack already evaluated at >= duration (via previous advance or
    // Evaluate()), so its next update_directors pass stops it.
    bool end_evaluated = false;
    // Monotonic playback-state generation: bumped on Play, Stop, Pause, Resume, time seeks, Evaluate, RebuildGraph,
    // wrap-mode changes, destruction, and active deactivation resets. Guards Pass 2 auto-stops in update_directors
    // so a callback that restarts or seeks another director cancels its pending stop.
    uint64_t play_epoch = 0;
    // Monotonic post-playback generation: bumped on Play, active Stop, Evaluate, RebuildGraph, destruction, and
    // active deactivation resets (not on bare SetTime while stopped). Guards queued ActivationTrack post-playback
    // entries so callbacks that start fresh playback or explicitly Evaluate() are never overwritten by stale actions.
    uint64_t post_playback_epoch = 0;

    Object* playable_asset() const;
    void set_playable_asset(Object* o);

    // Keyed by instance_id so bindings never dangle across graveyard flushes or Transform->RectTransform upgrades.
    struct SceneBinding {
        int32_t key_id = 0;
        int32_t value_id = 0;
    };
    std::vector<SceneBinding> scene_bindings;
    // The exposed-reference table (ExposedReference.Resolve, GetReferenceValue): PropertyName id -> instance id.
    struct ExposedReference {
        int32_t name_id = 0;
        int32_t value_id = 0;
    };
    std::vector<ExposedReference> exposed_references;

    struct ActivationTrackState {
        int32_t track_id = 0;
        int32_t target_id = 0;
        int32_t post_playback_state = 2;  // 0 Active, 1 Inactive, 2 Revert, 3 LeaveAsIs
        bool initial_active = false;
        bool captured_initial = false;
        struct Clip {
            double start = 0.0;
            double end = 0.0;
        };
        std::vector<Clip> clips;
    };
    std::vector<ActivationTrackState> activation_tracks;
    bool has_activation_track = false;  // any unmuted ActivationTrack, bound or not (director_advance)

    // An AnimationTrack (TimelineClips of AnimationPlayableAssets, or its recorded infinite clip) and its override
    // tracks, driving the Animator it is bound to.
    struct AnimationClipState {
        double start = 0.0, end = 0.0;  // timeline seconds
        double clip_in = 0.0, time_scale = 1.0;
        int32_t pre_mode = 0, post_mode = 0;  // TimelineClip.ClipExtrapolation: 0 None, 1 Hold, 2 Loop, 3 PingPong, 4 Continue
        double pre_time = 0.0, post_time = 0.0;
        double mix_in = 0.0, mix_out = 0.0;  // blend (or ease) durations
        // The clip's authored mix curves (TimelineClip.mixInCurve / mixOutCurve); null: Timeline's defaults.
        std::shared_ptr<NativeAnimationCurve> mix_in_curve, mix_out_curve;
        int32_t clip_id = 0;                 // the AnimationClip
        int32_t loop = 0;                    // AnimationPlayableAsset.LoopMode: 0 UseSourceAsset, 1 On, 2 Off
        // Root transform offsets (the track's composed with the clip's, see anim::TimelineSample), when the track
        // applies transform offsets; remove_start: AnimationPlayableAsset.removeStartOffset.
        bool root_offset = false, remove_start = false;
        Vector3 offset_pos{0, 0, 0};
        Quaternion offset_rot{0, 0, 0, 1};
        // Authored clip/infinite-clip offset inputs retained so changing controller presence on the target
        // Animator can recompute Auto root offsets in place without re-parsing the TimelineAsset.
        Vector3 clip_offset_pos{0, 0, 0};
        Vector3 clip_offset_euler{0, 0, 0};
        // A track's recorded infinite clip: plays at timeline time for the whole timeline (start = 0).
        bool infinite = false;
        double reach() const { return start - pre_time; }  // the earliest time it contributes
    };
    struct AnimationTrackState {
        int32_t track_id = 0;
        int32_t animator_id = 0;
        bool parsed_has_controller = false;
        bool parent_muted = false;
        bool has_offset_source = false;
        int32_t track_offset = 0;  // AnimationTrack.m_TrackOffset: 0 ApplyTransformOffsets, 1 ApplySceneOffsets, 2 Auto
        Vector3 track_offset_pos{0, 0, 0};
        Vector3 track_offset_euler{0, 0, 0};
        // [0] the track, then its override tracks in order; each layer's clips by reach().
        std::vector<std::vector<AnimationClipState>> layers;
    };
    std::vector<AnimationTrackState> animation_tracks;

    // An AudioTrack (TimelineClips of AudioPlayableAssets), driving an optional bound AudioSource or master output.
    struct AudioClipState {
        double start = 0.0, end = 0.0;
        double clip_in = 0.0, time_scale = 1.0;
        double mix_in = 0.0, mix_out = 0.0;
        std::shared_ptr<NativeAnimationCurve> mix_in_curve, mix_out_curve;
        int32_t clip_id = 0;
        bool loop = false;
        float clip_volume = 1.0f;
        bool playing = false;
        std::shared_ptr<audio::Source> voice;
    };
    struct AudioTrackState {
        int32_t track_id = 0;
        int32_t audio_source_id = 0;
        float volume = 1.0f;
        float stereo_pan = 0.0f;
        float spatial_blend = 0.0f;
        std::vector<AudioClipState> clips;
    };
    std::vector<AudioTrackState> audio_tracks;
};

RADICAL_OBJECT_CAST_CLASS_ID(PlayableDirector, ClassID::PlayableDirector);

}  // namespace radical
