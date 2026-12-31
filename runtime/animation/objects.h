// The animation system's native objects: AnimationClip, RuntimeAnimatorController (and AnimatorOverrideController) and
// Animator. Their data and playing state are animation/data.h's and animation/animator.cpp's.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

#include "core/math.h"
#include "core/object.h"
#include "serialize/deferred_source.h"
#include "serialize/object_handle.h"

struct Il2CppClass;

namespace radical {

struct NativeAnimationCurve;

namespace anim {
struct ClipData;
struct RuntimeClipCurves;
struct Event;
struct ControllerData;
struct CompiledControllerBindings;
struct ParameterCurvePlan;
struct AnimatorBindCache;
struct AnimatorRuntime;
struct HumanRig;
struct TimelineRuntime;
}  // namespace anim

class AnimationClip final : public Object {
public:
    AnimationClip() : Object(ClassID::AnimationClip, DeferRegister{}) { register_object(); }
    ~AnimationClip() override;
    void on_retire() override;
    float length = 0.0f;
    float sample_rate = 60.0f;
    float start_time = 0.0f;
    float stop_time = 0.0f;
    bool legacy = false;
    int32_t wrap_mode = 0;
    bool wrap_mode_override = false;
    bool loop_time = false;
    bool runtime_created = false;
    bool has_pptr_curves = false;
    bool has_events = false;
    Vector3 local_bounds_center{0, 0, 0};
    Vector3 local_bounds_extents{0, 0, 0};
    // Serialized asset origin for demand-loaded clips (empty for legacy, runtime, or mutated clips).
    serialize::ObjectRef source;
    serialize::DeferredSourceInfo source_info;
    // Curves, bindings and events (animation/data.h); null until ensure_bindings() or for a clip with none.
    // Shared once loaded; curve arrays inside ClipData are populated on demand by ensure_curves().
    mutable std::shared_ptr<const anim::ClipData> data;
    // Monotonic version bumped whenever `data` is replaced at runtime (prevents raw ClipData* ABA reuse in caches).
    mutable uint64_t data_version = 0;
    // Runtime-authored curves (AnimationClip.SetCurve / ClearCurves / EnsureQuaternionContinuity).
    std::shared_ptr<anim::RuntimeClipCurves> runtime_curves;
    // Tier-1 Animator float parameter curve attribute hashes (typeID == ClassID::Animator, path == 0,
    // customType == 0, !isPPtr, !isInt), populated at header load without decoding ClipData bindings/curves.
    mutable std::vector<uint32_t> param_curve_hashes;
    mutable bool param_curve_hashes_loaded = false;

    bool bindings_loaded() const noexcept { return bindings_loaded_.load(std::memory_order_acquire); }
    bool curves_loaded() const noexcept { return curves_loaded_.load(std::memory_order_acquire); }
    void sync_param_curve_hashes_from_data();

    // Ensures ClipData bindings, events, and PPtr tables are decoded (Tier 2a; curve arrays remain unloaded).
    const std::shared_ptr<const anim::ClipData>& ensure_bindings() const {
        if (!source || destroyed || destroying || bindings_loaded_.load(std::memory_order_acquire)) return data;
        return load_bindings_slow();
    }
    // Ensures ClipData curve arrays are decoded (Tier 2b; implies ensure_bindings()).
    const std::shared_ptr<const anim::ClipData>& ensure_curves() const {
        if (!source || destroyed || destroying || curves_loaded_.load(std::memory_order_acquire)) return data;
        return load_curves_slow();
    }
    const std::shared_ptr<const anim::ClipData>& ensure_data() const { return ensure_curves(); }
    void mark_mutated() {
        source = {};
        source_info = {};
        bindings_loaded_.store(true, std::memory_order_release);
        curves_loaded_.store(true, std::memory_order_release);
    }

    bool set_curve(const std::string& path, int32_t type_id, Il2CppClass* script_class, const std::string& prop,
                   const NativeAnimationCurve* curve);
    void clear_curves();
    void ensure_quaternion_continuity();
    void add_event(anim::Event ev);
    void set_events(std::vector<anim::Event> events);
    AnimationClip* clone_clip(const std::string& new_name, int32_t first_frame, int32_t last_frame,
                              bool add_loop_frame) const;
    void sample_animation(GameObject* go, float time, int32_t wrap) const;

private:
    const std::shared_ptr<const anim::ClipData>& load_bindings_slow() const;
    const std::shared_ptr<const anim::ClipData>& load_curves_slow() const;
    mutable std::atomic<bool> bindings_loaded_{false};
    mutable std::atomic<bool> curves_loaded_{false};
};

class RuntimeAnimatorController final : public Object {
public:
    explicit RuntimeAnimatorController(ClassID id = ClassID::AnimatorController) : Object(id, DeferRegister{}) {
        register_object();
    }
    ~RuntimeAnimatorController() override;
    void on_retire() override;

    // Layers, state machines and parameters (animation/data.h); null for an override controller.
    std::shared_ptr<const anim::ControllerData> data;
    std::vector<AnimationClip*> clips;
    // Cached deduplicated binding plan built on demand by animation/animator_binding.cpp; cleared on retire.
    mutable std::shared_ptr<anim::CompiledControllerBindings> binding_plan;
    // Lightweight Tier-1 parameter-curve plan built without triggering Tier-2a ensure_bindings(); cleared on retire.
    mutable std::shared_ptr<anim::ParameterCurvePlan> param_curve_plan;

    // For AnimatorOverrideController (ClassID 221):
    // Versioned override list so O(1) version checks replace O(N) vector comparisons whenever
    // AnimatorOverrideController clips are mutated (through icalls, asset load, retire detach, or direct edits).
    class OverrideList {
    public:
        using Value = std::pair<AnimationClip*, AnimationClip*>;
        using Vec = std::vector<Value>;

        OverrideList() = default;
        OverrideList& operator=(std::initializer_list<Value> il) {
            vec_.assign(il);
            ++version_;
            return *this;
        }
        OverrideList& operator=(const Vec& v) {
            vec_ = v;
            ++version_;
            return *this;
        }
        OverrideList& operator=(const OverrideList& o) {
            if (this != &o) {
                vec_ = o.vec_;
                ++version_;
            }
            return *this;
        }

        uint64_t version() const noexcept { return version_; }

        bool empty() const noexcept { return vec_.empty(); }
        size_t size() const noexcept { return vec_.size(); }
        size_t capacity() const noexcept { return vec_.capacity(); }
        void reserve(size_t n) { vec_.reserve(n); }

        const Value& operator[](size_t i) const { return vec_[i]; }
        Vec::const_iterator begin() const noexcept { return vec_.begin(); }
        Vec::const_iterator end() const noexcept { return vec_.end(); }
        Vec::const_iterator cbegin() const noexcept { return vec_.cbegin(); }
        Vec::const_iterator cend() const noexcept { return vec_.cend(); }
        const Vec& vec() const noexcept { return vec_; }

        void push_back(const Value& v) {
            vec_.push_back(v);
            ++version_;
        }
        void push_back(Value&& v) {
            vec_.push_back(std::move(v));
            ++version_;
        }
        template <class... Args>
        void emplace_back(Args&&... args) {
            vec_.emplace_back(std::forward<Args>(args)...);
            ++version_;
        }
        void clear() {
            if (!vec_.empty()) {
                vec_.clear();
                ++version_;
            }
        }
        template <class Pred>
        size_t erase_if(Pred&& pred) {
            auto it = std::remove_if(vec_.begin(), vec_.end(), std::forward<Pred>(pred));
            const size_t removed = size_t(vec_.end() - it);
            if (removed > 0) {
                vec_.erase(it, vec_.end());
                ++version_;
            }
            return removed;
        }
        void set_override(AnimationClip* orig, AnimationClip* repl) {
            erase_if([orig](const Value& p) { return p.first == orig; });
            if (repl) push_back({orig, repl});
        }

        bool operator==(const OverrideList& o) const { return vec_ == o.vec_; }
        bool operator!=(const OverrideList& o) const { return vec_ != o.vec_; }

    private:
        Vec vec_;
        uint64_t version_ = 1;
    };

    RuntimeAnimatorController* base_controller = nullptr;
    OverrideList overrides;
    uint64_t override_version() const noexcept { return overrides.version(); }

    // The state machines this controller plays: its own, or its base controller's (override controllers). Null when
    // there are none.
    const anim::ControllerData* effective_data() const;
    // The clip a state's blend tree leaf plays: m_AnimationClips[clip_index] of the controller that owns the state
    // machine, through every override on the way. Null when absent or destroyed.
    AnimationClip* resolve_clip(uint32_t clip_index) const;
    // Every clip the controller can play, overrides applied (AnimatorController.animationClips).
    std::vector<AnimationClip*> all_clips() const;
};

class Animator final : public Behaviour {
public:
    Animator() : Behaviour(ClassID::Animator, DeferRegister{}) { register_object(); }
    ~Animator() override;
    void on_retire() override;
    RuntimeAnimatorController* controller = nullptr;
    // Controller template ID to per-Animator ScriptableObject ID. A rebind can drop the playing state
    // without disconnecting scripts that already hold a behaviour.
    std::vector<std::pair<int32_t, int32_t>> behaviour_instances;
    void clear_behaviour_instances();
    // Keyed by instance id, like PlayableDirector::playable_asset_id: an avatar retired or freed by the graveyard
    // reads as null instead of dangling.
    int32_t avatar_id = 0;
    std::shared_ptr<anim::HumanRig> human;
    Object* avatar() const;
    void set_avatar(Object* o);
    int32_t culling_mode = 0;   // AnimatorCullingMode: 0 AlwaysAnimate, 1 CullUpdateTransforms, 2 CullCompletely
    int32_t update_mode = 0;    // AnimatorUpdateMode: 0 Normal, 1 Fixed (AnimatePhysics), 2 UnscaledTime
    int32_t recorder_mode = 0;  // AnimatorRecorderMode: 0 Offline, 1 Playback, 2 Record
    float speed = 1.0f;
    float playback_time = -1.0f;        // Animator.playbackTime (-1 when no recorder buffer is active)
    float recorder_start_time = -1.0f;  // Animator.recorderStartTime (-1 when no recorded data exists)
    float recorder_stop_time = -1.0f;   // Animator.recorderStopTime (-1 when no recorded data exists)
    bool apply_root_motion = false;
    bool keep_state_on_disable = false;
    bool write_defaults_on_disable = false;
    bool fire_events = true;
    bool log_warnings = true;

    // The playing state: parameters, layer states, bindings to the scene (animation/animator.cpp). Made on first
    // use and dropped when the controller changes or is destroyed.
    std::shared_ptr<anim::AnimatorRuntime> runtime;
    // Structural bind cache preserved across pooled SetActive(false)/SetActive(true) cycles, validated against
    // root->subtree_structure_version, controller binding_plan, and global epochs.
    std::shared_ptr<anim::AnimatorBindCache> bind_cache;
    // What a PlayableDirector's AnimationTracks drive on this Animator (animation/animator_timeline.cpp), while one does.
    std::shared_ptr<anim::TimelineRuntime> timeline;

    // Makes the runtime for the controller if it has none (the layers' default states, the default parameters).
    void ensure_initialized();
    // Slot inside animation/animator.cpp's active-animator index (-1 when absent).
    int32_t active_slot = -1;
    // Runtime controllers register in AddComponent order. Scene controllers enter the update list
    // when their GameObject activates, after the whole subtree has received its activation numbers.
    uint32_t update_seq = next_activation_seq();
    uint64_t update_order() const { return (uint64_t(update_seq) << 32) | creation; }
    // Whether this Animator is currently counted toward the active-animator index's AnimatePhysics count.
    bool active_is_fixed = false;
    // Animation pass counter stamped if Timeline's apply_timelines() activates this Animator mid-pass, so
    // controller evaluation defers to the next frame (matching Unity's PreLateUpdate animation pass).
    uint64_t deferred_controller_pass = 0;
};

RADICAL_OBJECT_CAST_CLASS_ID(AnimationClip, ClassID::AnimationClip);
template <>
struct ObjectCastTraits<RuntimeAnimatorController> {
    static bool matches(const Object* o) {
        return o->class_id == ClassID::AnimatorController || o->class_id == ClassID::AnimatorOverrideController;
    }
    static RuntimeAnimatorController* cast(Object* o) {
        return matches(o) ? static_cast<RuntimeAnimatorController*>(o) : nullptr;
    }
    static const RuntimeAnimatorController* cast(const Object* o) {
        return matches(o) ? static_cast<const RuntimeAnimatorController*>(o) : nullptr;
    }
};
RADICAL_OBJECT_CAST_CLASS_ID(Animator, ClassID::Animator);

}  // namespace radical
