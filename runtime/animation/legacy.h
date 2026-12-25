// Unity's legacy Animation component (111). Clips are assets shared across instances.
// AnimationState is a TrackedReference, with a stable native address for each component's lifetime.
#pragma once

#include <climits>
#include <string>
#include <vector>

#include "animation/objects.h"

namespace radical {

struct AnimationState {
    struct MixingTransform {
        int32_t transform_id = 0;
        bool recursive = true;
    };

    int32_t clip_id = 0;
    std::string name;
    int32_t wrap_mode = 0, layer = 0, blend_mode = 0;
    bool enabled = false, fresh = true, entering = true;
    float speed = 1, weight = 1;
    double time = 0;

    // Global clock tracking (matches Unity's AnimationState m_LastGlobalTime).
    double last_global_time = 0;
    bool has_global_time = false;

    // CrossFade / Blend fade state.
    bool fading = false;
    float fade_target = 0;
    float fade_rate = 0;
    bool stop_when_faded_out = false;
    bool pending_fade_stop = false;

    // PlayQueued / CrossFadeQueued state.
    bool auto_cleanup = false;
    bool queued = false;
    bool cross_faded_queued = false;
    float queued_fade_length = 0;
    int32_t queued_play_mode = 0;

    std::vector<MixingTransform> mixing_transforms;

    AnimationClip* clip() const { return fast_object_cast<AnimationClip>(find_object(clip_id)); }
    float length() const {
        auto* c = clip();
        return (c && c->length > 0.0f) ? c->length : 1.0f;
    }
    void set_enabled(bool v);
    void rewind() {
        time = 0;
        fresh = true;
    }
    void stop() {
        enabled = false;
        entering = true;
        has_global_time = false;
        fading = false;
        stop_when_faded_out = false;
        pending_fade_stop = false;
        weight = 0;
        rewind();
    }
    void add_mixing_transform(Transform* mix, bool recursive);
    void remove_mixing_transform(Transform* mix);

    Il2CppObject* wrapper();
    void release_wrapper();
    ~AnimationState() { release_wrapper(); }

private:
    void* handle = nullptr;
};

class Animation final : public Behaviour {
public:
    Animation();
    ~Animation() override { begin_destroy(); }
    void on_retire() override;
    int32_t default_clip_id = 0, wrap_mode = 0;
    bool play_automatically = true;
    bool animate_physics = false;
    int32_t update_mode = 0;   // AnimationUpdateMode: 0 Normal, 1 Fixed
    int32_t culling_type = 0;  // AnimationCullingType: 0 AlwaysAnimate, 1 BasedOnRenderers, ...
    Vector3 local_bounds_center{0, 0, 0};
    Vector3 local_bounds_extents{0, 0, 0};
    bool started = false;
    std::vector<std::unique_ptr<AnimationState>> states;
    std::vector<int32_t> synced_layers;
    std::shared_ptr<anim::TimelineRuntime> pose;

    void add_clip(AnimationClip* clip);
    void add_clip(AnimationClip* clip, const std::string& new_name, int32_t first_frame = INT32_MIN,
                  int32_t last_frame = INT32_MAX, bool add_loop_frame = false);
    void remove_clip(AnimationClip* clip);
    void remove_clip(const std::string& clip_name);
    int32_t clip_count() const;
    void set_wrap_mode(int32_t mode);
    AnimationState* state(const std::string& name) const;
    AnimationState* default_state() const;
    bool play(AnimationState* state, int32_t mode);
    void cross_fade(AnimationState* state, float fade_length, int32_t mode);
    void blend(AnimationState* state, float target_weight, float fade_length);
    AnimationState* play_queued(const std::string& name, int32_t queue_mode, int32_t play_mode);
    AnimationState* cross_fade_queued(const std::string& name, float fade_length, int32_t queue_mode,
                                      int32_t play_mode);
    void sync_layer(int32_t layer);
    void stop_all();
    void evaluate(float dt, bool sample_only = false, bool use_global_clock = false, double global_now = 0.0);
};
RADICAL_OBJECT_CAST_CLASS_ID(Animation, ClassID::Animation);

namespace anim {
void update_legacy(float delta_time);
void update_legacy_fixed(float fixed_delta_time);
}
}  // namespace radical
