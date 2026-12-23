// Unity legacy Animation. The state clocks and wrap rules belong to Animation,
// while binding, pose evaluation and AnimationEvent delivery are shared.
#include "animation/legacy.h"

#include <cmath>

#include "animation/animator_internal.h"
#include "core/class_cache.h"
#include "scripting/managed.h"

namespace radical {

namespace {
constexpr int kLoop = 2, kPingPong = 4, kClampForever = 8;
constexpr int kStopAll = 4;

FieldInfo* tracked_pointer() {
    static auto* klass = managed::find_class("UnityEngine", "TrackedReference");
    static auto* field = klass ? il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr") : nullptr;
    return field;
}

const bool registered = (player::register_component_maker(
    "UnityEngine.Animation", []() -> Component* { return new Animation(); }), true);

float ping_pong(float t) {
    return 1 - std::abs(1 - (t - 2 * std::floor(t * 0.5f)));
}

void queue_events(const Animation* a, AnimationClip* clip, float from, float to, int wrap, bool fresh,
                  std::vector<anim::PendingEvent>& events) {
    if (from == to || clip->data->events.empty()) return;
    anim::Contribution c{clip, clip->data.get(), 1, from, to, fresh, wrap == kLoop, clip->length, 0, 0, false};
    if (wrap != kPingPong) {
        anim::collect_events(a, c, events);
        return;
    }
    // Split at each turnaround. A key on the boundary belongs to the arriving leg.
    for (int i = 0; i < 5 && from != to; ++i) {
        const float end = from < to ? std::min(to, std::floor(from) + 1) : std::max(to, std::ceil(from) - 1);
        c.prev_nt = ping_pong(from);
        c.nt = ping_pong(end);
        anim::collect_events(a, c, events);
        c.fresh = false;
        from = end;
    }
}
}  // namespace

Il2CppObject* AnimationState::wrapper() {
    if (handle) return il2cpp::il2cpp_gchandle_get_target(handle);
    auto* klass = managed::find_class("UnityEngine", "AnimationState");
    if (!klass || !tracked_pointer()) return nullptr;
    auto* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    handle = il2cpp::il2cpp_gchandle_new(obj, false);
    if (!handle) return nullptr;
    auto* ptr = this;
    il2cpp::il2cpp_field_set_value(obj, tracked_pointer(), &ptr);
    return obj;
}

void AnimationState::release_wrapper() {
    if (!handle) return;
    auto* obj = il2cpp::il2cpp_gchandle_get_target(handle);
    intptr_t zero = 0;
    if (obj) il2cpp::il2cpp_field_set_value(obj, tracked_pointer(), &zero);
    il2cpp::il2cpp_gchandle_free(handle);
    handle = nullptr;
}

void Animation::on_retire() {
    for (auto& s : states) s->release_wrapper();
    pose.reset();
    Component::on_retire();
}

void Animation::add_clip(AnimationClip* clip) {
    if (!clip || state(clip->name)) return;
    auto s = std::make_unique<AnimationState>();
    s->name = clip->name.str();
    s->clip_id = clip->instance_id;
    s->wrap_mode = clip->wrap_mode;
    states.push_back(std::move(s));
}

AnimationState* Animation::state(const std::string& name) const {
    for (const auto& s : states)
        if (s->name == name && s->clip()) return s.get();
    return nullptr;
}

AnimationState* Animation::default_state() const {
    for (const auto& s : states)
        if (s->clip_id == default_clip_id && s->clip()) return s.get();
    return nullptr;
}

bool Animation::play(AnimationState* target, int32_t mode) {
    if (!target) return false;
    started = true;
    for (auto& s : states)
        if (s.get() != target && (mode == kStopAll || s->layer == target->layer)) s->stop();
    if (!target->enabled) target->entering = target->fresh = true;
    target->enabled = true;
    target->weight = 1;
    return true;
}

void Animation::evaluate(float dt, bool sample_only) {
    if (!game_object || (pose && pose->rt.evaluating)) return;
    std::vector<AnimationState*> active;
    for (const auto& s : states)
        if (s->enabled) active.push_back(s.get());
    if (active.empty()) return;
    std::stable_sort(active.begin(), active.end(), [](auto* a, auto* b) {
        return a->layer == b->layer ? a->blend_mode < b->blend_mode : a->layer < b->layer;
    });

    if (!pose) pose = std::make_shared<anim::TimelineRuntime>();
    auto& layers = pose->layers;
    layers.clear();
    std::vector<anim::PendingEvent> events;
    int last_layer = 0;
    for (auto* s : active) {
        auto* clip = s->clip();
        if (!clip || !clip->data) { s->stop(); continue; }
        const float length = clip->length;
        const int wrap = s->wrap_mode ? s->wrap_mode : wrap_mode;
        const float from = length > 0 ? float(s->time / length) : 0;
        if (!sample_only) {
            // Play in Update first samples the entry time. Start keys fire on the first advancing step.
            if (!s->entering) s->time += double(dt) * s->speed;
            s->entering = false;
        }
        float t = length > 0 ? float(s->time / length) : 0;
        if (!std::isfinite(t) || !std::isfinite(from)) { s->stop(); continue; }
        if (!sample_only && from != t) {
            queue_events(this, clip, from, t, wrap, s->fresh, events);
            s->fresh = false;
        }
        if (wrap == kLoop) t -= std::floor(t);
        else if (wrap == kPingPong) t = ping_pong(t);
        else {
            // Once retains the exact endpoint for that sample. A step across it
            // still queues all remaining events, including one on the final key.
            if (!sample_only && wrap != kClampForever && (t > 1 || t < 0 || length <= 0)) {
                const bool past = (from >= 1 && t > 1) || (from <= 0 && t < 0);
                s->stop();
                if (past) continue;
            }
            t = std::clamp(t, 0.0f, 1.0f);
        }
        if (!(s->weight > 0)) continue;
        const bool additive = s->blend_mode == 1;
        if (layers.empty() || s->layer != last_layer || additive) layers.emplace_back();
        last_layer = s->layer;
        anim::TimelineSample sample{s->clip_id, t * length, s->weight};
        sample.additive = additive;
        layers.back().push_back(sample);
    }
    const int32_t id = instance_id;
    if (!layers.empty()) anim::apply_layered_pose(this, pose);
    if (!events.empty()) anim::dispatch_events(events, id);
}

void anim::update_legacy(float delta_time) {
    if (objects_of_class_raw(ClassID::Animation).empty()) return;
    static ClassCache<Animation> cache(ClassID::Animation);
    auto snap = cache.get();
    for (Animation* a : *snap) {
        if (!a || a->is_destroyed() || a->destroying || a->persistent_asset) continue;
        auto* go = a->game_object;
        if (!go || go->destroying || go->persistent_asset) continue;
        if (!a->enabled || !go->active_in_hierarchy()) {
            if (a->started) {
                for (auto& s : a->states) s->stop();
                a->started = false;
            }
            continue;
        }
        if (!a->started) {
            a->started = true;
            if (a->play_automatically) a->play(a->default_state(), 0);
        }
        a->evaluate(delta_time);
    }
}
}  // namespace radical
