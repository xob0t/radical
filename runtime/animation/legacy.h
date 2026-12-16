// Unity's legacy Animation component (111). Clips are assets shared across instances.
// AnimationState is a TrackedReference, with a stable native address for each component's lifetime.
#pragma once

#include "animation/objects.h"

namespace radical {

struct AnimationState {
    int32_t clip_id = 0;
    std::string name;
    int32_t wrap_mode = 0, layer = 0, blend_mode = 0;
    bool enabled = false, fresh = true, entering = true;
    float speed = 1, weight = 1;
    double time = 0;

    AnimationClip* clip() const { return fast_object_cast<AnimationClip>(find_object(clip_id)); }
    float length() const {
        auto* c = clip();
        return c ? c->length : 0;
    }
    void rewind() { time = 0; fresh = true; }
    void stop() { enabled = false; entering = true; rewind(); }

    Il2CppObject* wrapper();
    void release_wrapper();
    ~AnimationState() { release_wrapper(); }

private:
    void* handle = nullptr;
};

class Animation final : public Behaviour {
public:
    Animation() : Behaviour(ClassID::Animation, DeferRegister{}) { register_object(); }
    ~Animation() override { begin_destroy(); }
    void on_retire() override;
    int32_t default_clip_id = 0, wrap_mode = 0;
    bool play_automatically = true;
    bool started = false;
    std::vector<std::unique_ptr<AnimationState>> states;
    std::shared_ptr<anim::TimelineRuntime> pose;

    void add_clip(AnimationClip* clip);
    AnimationState* state(const std::string& name) const;
    AnimationState* default_state() const;
    bool play(AnimationState* state, int32_t mode);
    void evaluate(float dt, bool sample_only = false);
};
RADICAL_OBJECT_CAST_CLASS_ID(Animation, ClassID::Animation);

namespace anim {
void update_legacy(float delta_time);
}
}  // namespace radical
