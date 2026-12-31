// Unity's Animator: state machines, parameters, clip evaluation applied to the scene, animation events and root
// motion. The data comes from animation/load.cpp (animation/data.h); the managed API is bindings/animation.cpp.
//
// Each frame the player calls update() at PreLateUpdate.DirectorUpdateAnimationBegin (after Update and the
// directors, before LateUpdate) for Normal and UnscaledTime Animators, and update_fixed() in each FixedUpdate step
// (after the FixedUpdate messages) for AnimatePhysics ones. An Animator:
//   1. advances its state machines: Entry's transitions at start-up, state times, transitions (conditions on
//      parameters, exit time, fixed or normalized duration, offset, Any State, interruption as Unity queues it),
//      triggers consumed by the transitions they fire once every layer has seen them;
//   2. weighs the motions of each layer (the current and next states of a transition, blend trees: 1D, 2D simple
//      directional, freeform by inverse distance, direct);
//   3. samples their clips and writes the blended values to what the clip's bindings name: Transform position,
//      rotation (quaternion and Euler) and scale, GameObject active, Behaviour and Renderer enabled, SpriteRenderer
//      sprite (pptrCurveMapping) and color and size, material properties (through the renderer's
//      MaterialPropertyBlock), CanvasGroup and RectTransform fields, MonoBehaviour fields (float, int, bool, enum,
//      their struct members, object references) and whatever another module registers (register_float_property);
//      properties of the controller's clips that no playing state animates get their default (the value at bind
//      time) for the part of the weight whose state writes defaults (each state of a blend its own setting), and
//      keep what they hold apart from the Animator for the rest (never its own previous result); a layer at
//      weight 0 changes nothing; an additive layer adds its clips' difference from their first frame;
//   4. turns a root position curve into root motion when apply_root_motion is set or a script has OnAnimatorMove;
//   5. fires the AnimationEvents its clips crossed (SendMessage semantics, once per crossing, loops included), also
//      those of a destination at weight 0 as its transition starts and of a source in the step the blend ends.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/heap_bytes.h"
#include "core/math.h"
#include "core/object_fwd.h"

struct Il2CppClass;

namespace radical::anim {

struct Event;

// An animated bool (GameObject active, enabled, flipX, a script's bool field) from its curve's or blend's float, as
// Unity's: any value off zero is true. A crossfade from a state that writes false into one that writes true (its
// default included) turns it on as the transition starts, not halfway (tests/conformance animator-crossfade).
inline bool float_to_bool(float v) { return v > 0.001f || v < -0.001f; }

// ---- the player loop ----

// Normal and UnscaledTime Animators, for the frame. `time_scale` scales root motion velocity (see velocity()).
void update(float delta_time, float unscaled_delta_time, float time_scale);
// AnimatePhysics Animators, for one fixed step.
void update_fixed(float fixed_delta_time, float time_scale);
// After a camera culls, expose the current pose of a newly visible skinned humanoid.
void apply_newly_visible_humanoids();
// Animator.Update(deltaTime): one step of one Animator now, whatever its update mode.
void update_one(Animator* a, float delta_time);
// Called from player::set_behaviour_enabled() so the active-Animator index tracks enabled toggles.
void behaviour_enabled_changed(Behaviour* b);
// Called when Animator::update_mode changes so the active-Animator index keeps its fixed-update count exact.
void update_mode_changed(Animator* a);
// For tests/diagnostics: number of Animators currently in the active-Animator index.
size_t active_animator_index_size();
size_t active_fixed_animator_count();

// ---- state control ----

// Animator.Play / PlayInFixedTime: `time` is normalized (or seconds when fixed_time), -inf keeps the current time
// when the state is already playing. layer -1: the first layer that has the state.
void play(Animator* a, int32_t state_hash, int32_t layer, float time, bool fixed_time);
// Animator.CrossFade / CrossFadeInFixedTime.
void cross_fade(Animator* a, int32_t state_hash, float duration, int32_t layer, float offset, float transition_time,
                bool fixed_time);
bool has_state(Animator* a, int32_t layer, int32_t state_hash);
bool is_in_transition(Animator* a, int32_t layer);
// Back to the default states and parameters, unbound (Rebind, ResetControllerState, a disable without
// keepAnimatorStateOnDisable).
void reset(Animator* a);
// Animator.WriteDefaultValues: every bound property back to its value at bind time.
void write_defaults(Animator* a);
// Animator.Rebind: the scene is bound again (and the state reset) at the next evaluation.
void rebind(Animator* a);
// Animator.runtimeAnimatorController = c. A controller with the same state machines (an AnimatorOverrideController
// built on the current one, or back) keeps the state and parameters; another one writes the defaults and starts over.
void set_controller(Animator* a, RuntimeAnimatorController* c);
// Matching StateMachineBehaviour instances in controller order, optionally stopping at the first.
std::vector<int32_t> behaviour_ids(Animator* a, Il2CppClass* type, bool first);

// UnityEngine.AnimatorStateInfo, as managed code reads it.
struct StateInfo {
    int32_t short_name_hash;
    int32_t path_hash;
    int32_t full_path_hash;
    float normalized_time;
    float length;
    float speed;
    float speed_multiplier;
    int32_t tag_hash;
    int32_t loop;
};
static_assert(sizeof(StateInfo) == 36, "UnityEngine.AnimatorStateInfo layout");
// The layer's current (next = false) or next state; zeroed and false when there is none.
bool state_info(Animator* a, int32_t layer, bool next, StateInfo* out);

// UnityEngine.AnimatorTransitionInfo.
struct TransitionInfo {
    int32_t full_path_hash;
    int32_t user_name_hash;
    int32_t name_hash;
    uint8_t has_fixed_duration;
    uint8_t pad0[3];
    float duration;
    float normalized_time;
    uint8_t any_state;
    uint8_t pad1[3];
    int32_t transition_type;
};
static_assert(sizeof(TransitionInfo) == 32, "UnityEngine.AnimatorTransitionInfo layout");
bool transition_info(Animator* a, int32_t layer, TransitionInfo* out);

struct ClipWeight {
    AnimationClip* clip;
    float weight;
};
// The clips of the layer's current or next state and their weights (AnimatorClipInfo).
void clip_weights(Animator* a, int32_t layer, bool next, std::vector<ClipWeight>& out);

int32_t layer_count(Animator* a);
// For observers (player/state_hash.h): each layer's current state (full path hash) and normalized time, read from the
// runtime the Animator already has, without making, dropping or advancing one (state_info may make one). Calls
// fn(layer, full_path_hash, normalized_time) per layer with a current state; nothing when there is no runtime.
void peek_layer_states(const Animator* a, void (*fn)(void* ctx, int32_t layer, int32_t full_path_hash, float time),
                       void* ctx);
float layer_weight(Animator* a, int32_t layer);
void set_layer_weight(Animator* a, int32_t layer, float weight);
int32_t layer_index(Animator* a, const std::string& name);
std::string layer_name(Animator* a, int32_t layer);
// m_TOS: a hash's name in the controller ("" if unknown).
std::string resolve_hash(Animator* a, int32_t hash);
// UnityEngine.AnimatorRecorderMode
enum class RecorderMode : int32_t {
    Offline = 0,
    Playback = 1,
    Record = 2,
};

// Animator recorder and playback state.
// playbackTime defaults to -1 when offline / without an active recorder buffer; finite negative writes clamp to 0.
// recorderStartTime / recorderStopTime return -1 when no recorded data exists.
float playback_time(const Animator* a);
void set_playback_time(Animator* a, float time);
void start_playback(Animator* a);
void stop_playback(Animator* a);
void start_recording(Animator* a, int32_t frame_count);
void stop_recording(Animator* a);
RecorderMode recorder_mode(const Animator* a);
float recorder_start_time(const Animator* a);
float recorder_stop_time(const Animator* a);

// ---- parameters (by Animator.StringToHash) ----

bool set_float(Animator* a, int32_t hash, float v);
bool set_int(Animator* a, int32_t hash, int32_t v);
bool set_bool(Animator* a, int32_t hash, bool v);
bool set_trigger(Animator* a, int32_t hash, bool v);  // SetTrigger (true) / ResetTrigger (false)
float get_float(Animator* a, int32_t hash);
bool parameter_controlled_by_curve(Animator* a, int32_t hash);
int32_t get_int(Animator* a, int32_t hash);
bool get_bool(Animator* a, int32_t hash);  // bools and triggers
// SetFloat(name, value, dampTime, deltaTime): eases towards the value.
void set_float_damp(Animator* a, int32_t hash, float v, float damp_time, float delta_time);
// Animator.parameters: count, and each one's name hash, type and defaults.
int32_t parameter_count(Animator* a);
bool parameter_at(Animator* a, int32_t index, uint32_t* hash, uint32_t* type, float* f, int32_t* i, bool* b);

// ---- root motion ----

bool has_root_motion(Animator* a);
Vector3 delta_position(Animator* a);
Quaternion delta_rotation(Animator* a);
// Animator.velocity: the root motion of the last evaluation in world space, per second of real time (the delta over
// deltaTime, times timeScale for Normal and AnimatePhysics Animators). Games that divide by Time.timeScale to get
// game-time speed rely on this (measured in a Vita port's emulator runs).
Vector3 velocity(Animator* a);

// ---- Timeline ----

// A clip an AnimationTrack plays this frame: the AnimationClip (instance id), its clip-local time in seconds and its
// weight in the track's mix (ease and blend).
struct TimelineSample {
    int32_t clip_id = 0;
    float time = 0;
    float weight = 1;
    // Timeline's root transform offsets (AnimationOffsetPlayable) on a track that applies transform offsets: the
    // root's animated local position and rotation become offset_pos + offset_rot * value, after (remove_start) the
    // clip's first-frame root pose is taken out. Only the root's own Transform curves (path "") are affected, so a
    // clip without them is unchanged.
    bool root_offset = false;
    bool remove_start = false;
    Vector3 offset_pos{0, 0, 0};
    Quaternion offset_rot{0, 0, 0, 1};
    bool additive = false;  // Legacy Animation: relative to the first sample.
    int32_t track_id = 0;   // Originating AnimationTrack instance_id (for surgical pending-sample pruning)
    int32_t layer_index = -1;
    int32_t clip_index = -1;
};
// What a PlayableDirector's AnimationTracks give the Animator they are bound to this frame: each track's clips, then
// its override tracks', track after track; each layer goes over the ones before it where it animates something.
// While a director holds an Animator, its own controller doesn't run (no state changes, events or root motion), as
// in Unity, where Timeline's output replaces it. The pose is applied in the frame's animation update (or at once
// with apply_timeline_now). Every property the tracks' clips have animated and no clip animates now (a gap) goes
// back to its value from before the tracks bound.
void set_timeline_pose(Animator* a, int32_t director_id, std::vector<std::vector<TimelineSample>> layers);
// PlayableDirector.Evaluate: the pose set for the Animator, applied now rather than in the animation update.
void apply_timeline_now(Animator* a);
// The director whose tracks hold the Animator now (0: none).
int32_t timeline_director(const Animator* a);
// Release the tracks without reverting their last pose. The controller resumes writing its own
// bindings on its next update. A destroyed director lets go at the next animation update.
void release_timeline(Animator* a, int32_t director_id);
// Surviving tracks and clips on a director targeting a shared Animator after a surgical detach
// or root-offset recomputation (passed to prune_timeline_clips).
struct TimelineSurvivingClip {
    int32_t track_id = 0;
    int32_t layer_index = -1;
    int32_t clip_index = -1;
    int32_t clip_id = 0;
    bool root_offset = false;
    bool remove_start = false;
    Vector3 offset_pos{0, 0, 0};
    Quaternion offset_rot{0, 0, 0, 1};
};
struct TimelinePruneSpec {
    std::vector<int32_t> surviving_track_ids;
    std::vector<TimelineSurvivingClip> surviving_clips;
};
// Prune slots and pending samples from a shared TimelineRuntime that no longer belong to any
// surviving track/clip (or synthetic root offset channel) on `director_id` targeting `a`,
// preserving surviving slots' original rest defaults.
void prune_timeline_clips(Animator* a, int32_t director_id, const TimelinePruneSpec& spec);

// Calls `visit(instance_id, ctx)` for every non-zero saved object/asset instance_id retained inside an Animator's
// runtime and active Timeline slots (def_obj, hold_obj, controller_id, timeline sample clip_id).
void for_each_saved_asset_id(const Animator* a, void (*visit)(int32_t, void*), void* ctx);

// ---- extension points ----

// A float property an Animator can drive on a component class it doesn't model itself, by Unity class id and the
// binding's attribute name ("m_Size.x"). Another module (Physics2D's collider shapes, ...) registers its own.
using FloatGetter = float (*)(Component* c);
using FloatSetter = void (*)(Component* c, float v);
void register_float_property(int32_t class_id, const char* attribute, FloatGetter get, FloatSetter set,
                             bool pure = false, uint8_t write_domain = 0xffu);
// Direct float-member registration (byte offset from Object*): avoids indirect getter/setter calls on hot
// built-in float properties like SpriteRenderer.m_Color, CanvasGroup.m_Alpha, and Camera fields.
void register_float_field(int32_t class_id, const char* attribute, uint32_t byte_offset);
// True while Animator::evaluate() is executing a controller write_slot() (used by domain-tagged registered
// property setters like Collider2D to distinguish controller writes from external/Timeline/write_defaults writes).
bool in_controller_write() noexcept;

// RADICAL_PARALLEL_ANIM defaults on. Counts exclude stationary cache hits.
bool parallel_anim_enabled();
void set_parallel_anim_for_test(int mode);  // -1 restores the environment setting.
size_t parallel_anim_jobs_for_test();
size_t parallel_anim_commits_for_test();
uint64_t parallel_anim_dirty_slot_commits_for_test();
uint64_t parallel_anim_dirty_slot_bails_for_test();
uint64_t parallel_anim_arena_reallocs_for_test();

// Test/diagnostic hooks for RADICAL_ANIM_SKIP_UNCHANGED (-1: read env, 0: force off, 1: force on).
struct SkipWriteStats {
    uint64_t paused_animators = 0;
    uint64_t whole_skipped_animators = 0;
    uint64_t whole_skipped_slots = 0;
    uint64_t slot_skipped = 0;
    uint64_t slot_written = 0;
};
void set_skip_unchanged_for_test(int override_mode);
void set_write_eps_for_test(float eps);
SkipWriteStats skip_write_stats();
void reset_skip_write_stats();
void log_skip_write_summary();

struct CullingCacheStats {
    uint64_t list_rebuilds = 0;            // full player::cameras() list rebuilds
    uint64_t camera_chain_walks = 0;       // rearming camera subtree invalidation after a move
    uint64_t frustum_rebuilds = 0;         // build_culling_cam() frustum extractions
    uint64_t cache_hits = 0;               // animator_visible() calls reusing cached camera list
    uint64_t bounds_cache_hits = 0;        // renderer_visible() reused cached world bounds
    uint64_t bounds_quiet_hits = 0;        // renderer_visible() O(1) quiet-transform hits
    uint64_t bounds_recomputes = 0;        // renderer_visible() compute_world_bounds() calls
    uint64_t cull_completely_hint_hits = 0;  // update_mode() skipped evaluate() via cull_completely_hint
};
CullingCacheStats culling_cache_stats();
void reset_culling_cache_stats();

// TEST-ONLY: sees every animation event as it fires (before it is sent to the scripts), with the receiving
// GameObject. Runs even when no managed runtime is loaded.
using EventObserver = void (*)(GameObject* go, const Event& e);
void set_event_observer_for_test(EventObserver observer);

// Read-only C-heap accounting for stats.cpp (only invoked inside log_memory()).
struct MemoryStats {
    HeapBytes runtimes;          // live Animator::runtime instances
    HeapBytes bind_caches;       // live Animator::bind_cache instances (deduplicated)
    HeapBytes timelines;         // live Animator::timeline instances
    HeapBytes controller_plans;  // CompiledControllerBindings + ParameterCurvePlan (deduplicated)
    HeapBytes pools;             // pooled AnimatorRuntime + EvalScratch
    size_t runtime_count = 0;
    size_t bind_cache_count = 0;
    size_t timeline_count = 0;
    size_t controller_plan_count = 0;
};
void add_animator_memory(const Animator* a, std::unordered_set<const void*>& seen_shared, HeapBytes& out,
                         MemoryStats* breakdown = nullptr);
void add_controller_plan_memory(const RuntimeAnimatorController* ctrl, std::unordered_set<const void*>& seen_shared,
                                HeapBytes& out, MemoryStats* breakdown = nullptr);
HeapBytes pool_memory_bytes();

}  // namespace radical::anim
