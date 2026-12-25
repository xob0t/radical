// Unity 2020 passes managed receivers. Unity 6 injects the native receiver
// (m_CachedPtr for Animation, TrackedReference.m_Ptr for AnimationState).
#include "animation/legacy.h"
#include "bindings/marshal.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

Animation* animation(intptr_t ptr) { return object_cast<Animation>(ptr); }
Animation* animation(Il2CppObject* obj) { return animation(managed::cached_ptr(obj)); }

AnimationState* state(intptr_t ptr) { return reinterpret_cast<AnimationState*>(ptr); }
AnimationState* state(Il2CppObject* obj) {
    intptr_t ptr = 0;
    managed::instance_field(obj, "m_Ptr", &ptr);
    return state(ptr);
}

Il2CppObject* wrapper(AnimationState* s) { return s ? s->wrapper() : nullptr; }

bool playing(Animation* a) {
    return a && std::any_of(a->states.begin(), a->states.end(), [](const auto& s) { return s->enabled; });
}

void rewind_all(Animation* a) {
    if (!a) return;
    for (auto& s : a->states) s->rewind();
}

#define ANIM_CALL(NAME, TYPE, BODY)                                                                    \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "()", TYPE, legacy_##NAME, (Il2CppObject* self)) {     \
        auto* a = animation(self); BODY                                                                 \
    }                                                                                                   \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "_Injected(System.IntPtr)", TYPE, legacy_##NAME##_inj, \
                  (intptr_t self)) { auto* a = animation(self); BODY }

ANIM_CALL(GetClipCount, int32_t, return a ? a->clip_count() : 0;)
ANIM_CALL(GetStateCount, int32_t, return a ? int32_t(a->states.size()) : 0;)
ANIM_CALL(get_isPlaying, bool, return playing(a);)
ANIM_CALL(get_playAutomatically, bool, return a && a->play_automatically;)
ANIM_CALL(get_wrapMode, int32_t, return a ? a->wrap_mode : 0;)
ANIM_CALL(get_animatePhysics, bool, return a && a->animate_physics;)
ANIM_CALL(get_updateMode, int32_t, return a ? a->update_mode : 0;)
ANIM_CALL(get_cullingType, int32_t, return a ? a->culling_type : 0;)
ANIM_CALL(get_animateOnlyIfVisible, bool, return a && a->culling_type != 0;)
ANIM_CALL(Stop, void, if (a) a->stop_all();)
ANIM_CALL(Rewind, void, rewind_all(a);)
ANIM_CALL(Sample, void, if (a) a->evaluate(0, true);)
#undef ANIM_CALL

#define ANIM_ARG(NAME, TYPE, SIG, ARG, BODY)                                                             \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "(" SIG ")", TYPE, legacy_##NAME,                        \
                  (Il2CppObject* self, ARG v)) { auto* a = animation(self); BODY }                         \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "_Injected(System.IntPtr," SIG ")", TYPE,                \
                  legacy_##NAME##_inj, (intptr_t self, ARG v)) { auto* a = animation(self); BODY }

ANIM_ARG(GetStateAtIndex, Il2CppObject*, "System.Int32", int32_t,
         return a && v >= 0 && size_t(v) < a->states.size() ? a->states[size_t(v)]->wrapper() : nullptr;)
ANIM_ARG(PlayDefaultAnimation, bool, "UnityEngine.PlayMode", int32_t, return a && a->play(a->default_state(), v);)
ANIM_ARG(set_playAutomatically, void, "System.Boolean", bool, if (a) a->play_automatically = v;)
ANIM_ARG(set_wrapMode, void, "UnityEngine.WrapMode", int32_t, if (a) a->set_wrap_mode(v);)
ANIM_ARG(set_animatePhysics, void, "System.Boolean", bool, if (a) a->animate_physics = v;)
ANIM_ARG(set_updateMode, void, "UnityEngine.AnimationUpdateMode", int32_t, if (a) a->update_mode = v;)
ANIM_ARG(set_cullingType, void, "UnityEngine.AnimationCullingType", int32_t, if (a) a->culling_type = v;)
ANIM_ARG(set_animateOnlyIfVisible, void, "System.Boolean", bool, if (a) a->culling_type = v ? 1 : 0;)
ANIM_ARG(SyncLayer, void, "System.Int32", int32_t, if (a) a->sync_layer(v);)
#undef ANIM_ARG

#define NAMED(NAME, TYPE, BODY)                                                                              \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "(System.String)", TYPE, legacy_##NAME,                      \
                  (Il2CppObject* self, Il2CppString* name)) {                                                  \
        auto* a = animation(self); auto* s = a ? a->state(managed::to_utf8(name)) : nullptr; BODY               \
    }                                                                                                          \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", \
                  TYPE, legacy_##NAME##_inj, (intptr_t self, ManagedSpanWrapper* name)) {                      \
        auto* a = animation(self); auto* s = a ? a->state(managed::to_utf8(name)) : nullptr; BODY               \
    }

NAMED(GetState, Il2CppObject*, return wrapper(s);)
NAMED(IsPlaying, bool, return s && s->enabled;)
NAMED(StopNamed, void, if (s) s->stop();)
NAMED(RewindNamed, void, if (s) s->rewind();)
#undef NAMED

RADICAL_ICALL("UnityEngine.Animation::Play(System.String,UnityEngine.PlayMode)", bool, legacy_play,
              (Il2CppObject* self, Il2CppString* name, int32_t mode)) {
    auto* a = animation(self);
    return a && a->play(a->state(managed::to_utf8(name)), mode);
}
RADICAL_ICALL("UnityEngine.Animation::Play_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.PlayMode)",
              bool, legacy_play_injected, (intptr_t self, ManagedSpanWrapper* name, int32_t mode)) {
    auto* a = animation(self);
    return a && a->play(a->state(managed::to_utf8(name)), mode);
}

RADICAL_ICALL("UnityEngine.Animation::CrossFade(System.String,System.Single,UnityEngine.PlayMode)", void,
              legacy_cross_fade, (Il2CppObject* self, Il2CppString* name, float fade_length, int32_t mode)) {
    if (auto* a = animation(self)) a->cross_fade(a->state(managed::to_utf8(name)), fade_length, mode);
}
RADICAL_ICALL("UnityEngine.Animation::CrossFade_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,UnityEngine.PlayMode)",
              void, legacy_cross_fade_inj, (intptr_t self, ManagedSpanWrapper* name, float fade_length, int32_t mode)) {
    if (auto* a = animation(self)) a->cross_fade(a->state(managed::to_utf8(name)), fade_length, mode);
}

RADICAL_ICALL("UnityEngine.Animation::Blend(System.String,System.Single,System.Single)", void, legacy_blend,
              (Il2CppObject* self, Il2CppString* name, float target_weight, float fade_length)) {
    if (auto* a = animation(self)) a->blend(a->state(managed::to_utf8(name)), target_weight, fade_length);
}
RADICAL_ICALL("UnityEngine.Animation::Blend_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Single)",
              void, legacy_blend_inj, (intptr_t self, ManagedSpanWrapper* name, float target_weight, float fade_length)) {
    if (auto* a = animation(self)) a->blend(a->state(managed::to_utf8(name)), target_weight, fade_length);
}

RADICAL_ICALL("UnityEngine.Animation::PlayQueued(System.String,UnityEngine.QueueMode,UnityEngine.PlayMode)",
              Il2CppObject*, legacy_play_queued,
              (Il2CppObject* self, Il2CppString* name, int32_t queue_mode, int32_t play_mode)) {
    auto* a = animation(self);
    return a ? wrapper(a->play_queued(managed::to_utf8(name), queue_mode, play_mode)) : nullptr;
}
RADICAL_ICALL("UnityEngine.Animation::PlayQueued_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.QueueMode,UnityEngine.PlayMode)",
              Il2CppObject*, legacy_play_queued_inj,
              (intptr_t self, ManagedSpanWrapper* name, int32_t queue_mode, int32_t play_mode)) {
    auto* a = animation(self);
    return a ? wrapper(a->play_queued(managed::to_utf8(name), queue_mode, play_mode)) : nullptr;
}

RADICAL_ICALL("UnityEngine.Animation::CrossFadeQueued(System.String,System.Single,UnityEngine.QueueMode,UnityEngine.PlayMode)",
              Il2CppObject*, legacy_cross_fade_queued,
              (Il2CppObject* self, Il2CppString* name, float fade_length, int32_t queue_mode, int32_t play_mode)) {
    auto* a = animation(self);
    return a ? wrapper(a->cross_fade_queued(managed::to_utf8(name), fade_length, queue_mode, play_mode)) : nullptr;
}
RADICAL_ICALL("UnityEngine.Animation::CrossFadeQueued_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,UnityEngine.QueueMode,UnityEngine.PlayMode)",
              Il2CppObject*, legacy_cross_fade_queued_inj,
              (intptr_t self, ManagedSpanWrapper* name, float fade_length, int32_t queue_mode, int32_t play_mode)) {
    auto* a = animation(self);
    return a ? wrapper(a->cross_fade_queued(managed::to_utf8(name), fade_length, queue_mode, play_mode)) : nullptr;
}

RADICAL_ICALL("UnityEngine.Animation::AddClip(UnityEngine.AnimationClip,System.String,System.Int32,System.Int32,System.Boolean)",
              void, legacy_add_clip,
              (Il2CppObject* self, Il2CppObject* clip, Il2CppString* new_name, int32_t first_frame, int32_t last_frame,
               bool add_loop_frame)) {
    if (auto* a = animation(self))
        a->add_clip(object_cast<AnimationClip>(managed::cached_ptr(clip)), managed::to_utf8(new_name), first_frame,
                    last_frame, add_loop_frame);
}
RADICAL_ICALL("UnityEngine.Animation::AddClip_Injected(System.IntPtr,System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Int32,System.Boolean)",
              void, legacy_add_clip_inj,
              (intptr_t self, intptr_t clip, ManagedSpanWrapper* new_name, int32_t first_frame, int32_t last_frame,
               bool add_loop_frame)) {
    if (auto* a = animation(self))
        a->add_clip(object_cast<AnimationClip>(clip), managed::to_utf8(new_name), first_frame, last_frame,
                    add_loop_frame);
}

RADICAL_ICALL("UnityEngine.Animation::RemoveClip(UnityEngine.AnimationClip)", void, legacy_remove_clip,
              (Il2CppObject* self, Il2CppObject* clip)) {
    if (auto* a = animation(self)) a->remove_clip(object_cast<AnimationClip>(managed::cached_ptr(clip)));
}
RADICAL_ICALL("UnityEngine.Animation::RemoveClip_Injected(System.IntPtr,System.IntPtr)", void, legacy_remove_clip_inj,
              (intptr_t self, intptr_t clip)) {
    if (auto* a = animation(self)) a->remove_clip(object_cast<AnimationClip>(clip));
}

RADICAL_ICALL("UnityEngine.Animation::RemoveClipNamed(System.String)", void, legacy_remove_clip_named,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* a = animation(self)) a->remove_clip(managed::to_utf8(name));
}
RADICAL_ICALL("UnityEngine.Animation::RemoveClipNamed_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, legacy_remove_clip_named_inj, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* a = animation(self)) a->remove_clip(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Animation::get_localBounds_Injected(UnityEngine.Bounds&)", void, legacy_get_local_bounds,
              (Il2CppObject* self, bindings::Bounds* ret)) {
    auto* a = animation(self);
    if (ret) *ret = a ? bindings::Bounds{a->local_bounds_center, a->local_bounds_extents} : bindings::Bounds{};
}
RADICAL_ICALL("UnityEngine.Animation::get_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              legacy_get_local_bounds_inj, (intptr_t self, bindings::Bounds* ret)) {
    auto* a = animation(self);
    if (ret) *ret = a ? bindings::Bounds{a->local_bounds_center, a->local_bounds_extents} : bindings::Bounds{};
}
RADICAL_ICALL("UnityEngine.Animation::set_localBounds_Injected(UnityEngine.Bounds&)", void, legacy_set_local_bounds,
              (Il2CppObject* self, bindings::Bounds* value)) {
    if (auto* a = animation(self); a && value) {
        a->local_bounds_center = value->center;
        a->local_bounds_extents = value->extents;
    }
}
RADICAL_ICALL("UnityEngine.Animation::set_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              legacy_set_local_bounds_inj, (intptr_t self, bindings::Bounds* value)) {
    if (auto* a = animation(self); a && value) {
        a->local_bounds_center = value->center;
        a->local_bounds_extents = value->extents;
    }
}

RADICAL_ICALL("UnityEngine.Animation::get_clip()", Il2CppObject*, legacy_clip, (Il2CppObject* self)) {
    auto* a = animation(self);
    return a ? managed::wrapper_of(find_object(a->default_clip_id)) : nullptr;
}
RADICAL_ICALL("UnityEngine.Animation::get_clip_Injected(System.IntPtr)", intptr_t, legacy_clip_inj, (intptr_t self)) {
    auto* a = animation(self);
    return a ? managed::return_object(find_object(a->default_clip_id)) : 0;
}

void set_clip(Animation* a, AnimationClip* clip) {
    if (!a) return;
    a->default_clip_id = clip ? clip->instance_id : 0;
}
RADICAL_ICALL("UnityEngine.Animation::set_clip(UnityEngine.AnimationClip)", void, legacy_set_clip,
              (Il2CppObject* self, Il2CppObject* clip)) {
    set_clip(animation(self), object_cast<AnimationClip>(managed::cached_ptr(clip)));
}
RADICAL_ICALL("UnityEngine.Animation::set_clip_Injected(System.IntPtr,System.IntPtr)", void, legacy_set_clip_inj,
              (intptr_t self, intptr_t clip)) {
    set_clip(animation(self), object_cast<AnimationClip>(clip));
}

#define STATE_GET(NAME, TYPE, EXPR)                                                                           \
    RADICAL_ICALL("UnityEngine.AnimationState::get_" #NAME "()", TYPE, state_get_##NAME, (Il2CppObject* self)) { \
        auto* s = state(self); return s ? (EXPR) : TYPE{};                                                     \
    }                                                                                                         \
    RADICAL_ICALL("UnityEngine.AnimationState::get_" #NAME "_Injected(System.IntPtr)", TYPE,                    \
                  state_get_##NAME##_inj, (intptr_t self)) { auto* s = state(self); return s ? (EXPR) : TYPE{}; }

#define STATE_PROPERTY(NAME, TYPE, SIG, GET, SET)                                                              \
    STATE_GET(NAME, TYPE, GET)                                                                                 \
    RADICAL_ICALL("UnityEngine.AnimationState::set_" #NAME "(" SIG ")", void, state_set_##NAME,                 \
                  (Il2CppObject* self, TYPE v)) { if (auto* s = state(self)) { SET; } }                         \
    RADICAL_ICALL("UnityEngine.AnimationState::set_" #NAME "_Injected(System.IntPtr," SIG ")", void,            \
                  state_set_##NAME##_inj, (intptr_t self, TYPE v)) { if (auto* s = state(self)) { SET; } }

STATE_GET(length, float, s->length())
STATE_PROPERTY(enabled, bool, "System.Boolean", s->enabled, s->set_enabled(v))
STATE_PROPERTY(weight, float, "System.Single", s->weight, s->weight = v)
STATE_PROPERTY(layer, int32_t, "System.Int32", s->layer, s->layer = v)
STATE_PROPERTY(blendMode, int32_t, "UnityEngine.AnimationBlendMode", s->blend_mode, s->blend_mode = v)
STATE_PROPERTY(wrapMode, int32_t, "UnityEngine.WrapMode", s->wrap_mode, s->wrap_mode = v)
STATE_PROPERTY(speed, float, "System.Single", s->speed, s->speed = v)
STATE_PROPERTY(time, float, "System.Single", float(s->time), s->time = v)
STATE_PROPERTY(normalizedSpeed, float, "System.Single", s->length() ? s->speed / s->length() : 0,
               s->speed = v * s->length())
STATE_PROPERTY(normalizedTime, float, "System.Single", s->length() ? float(s->time / s->length()) : 0,
               s->time = v * s->length())
#undef STATE_PROPERTY
#undef STATE_GET

RADICAL_ICALL("UnityEngine.AnimationState::get_clip()", Il2CppObject*, state_clip, (Il2CppObject* self)) {
    auto* s = state(self);
    return s ? managed::wrapper_of(s->clip()) : nullptr;
}
RADICAL_ICALL("UnityEngine.AnimationState::get_clip_Injected(System.IntPtr)", intptr_t, state_clip_inj, (intptr_t self)) {
    auto* s = state(self);
    return s ? managed::return_object(s->clip()) : 0;
}
RADICAL_ICALL("UnityEngine.AnimationState::get_name()", Il2CppString*, state_name, (Il2CppObject* self)) {
    auto* s = state(self);
    return s ? il2cpp::il2cpp_string_new(s->name.c_str()) : nullptr;
}
RADICAL_ICALL("UnityEngine.AnimationState::get_name_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, state_name_inj, (intptr_t self, ManagedSpanWrapper* out)) {
    if (auto* s = state(self)) managed::set_out_string(out, s->name);
}
RADICAL_ICALL("UnityEngine.AnimationState::set_name(System.String)", void, state_set_name,
              (Il2CppObject* self, Il2CppString* name)) {
    if (auto* s = state(self)) s->name = managed::to_utf8(name);
}
RADICAL_ICALL("UnityEngine.AnimationState::set_name_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, state_set_name_inj, (intptr_t self, ManagedSpanWrapper* name)) {
    if (auto* s = state(self)) s->name = managed::to_utf8(name);
}

RADICAL_ICALL("UnityEngine.AnimationState::AddMixingTransform(UnityEngine.Transform,System.Boolean)", void,
              state_add_mixing, (Il2CppObject* self, Il2CppObject* mix, bool recursive)) {
    if (auto* s = state(self)) s->add_mixing_transform(object_cast<Transform>(managed::cached_ptr(mix)), recursive);
}
RADICAL_ICALL("UnityEngine.AnimationState::AddMixingTransform_Injected(System.IntPtr,System.IntPtr,System.Boolean)",
              void, state_add_mixing_inj, (intptr_t self, intptr_t mix, bool recursive)) {
    if (auto* s = state(self)) s->add_mixing_transform(object_cast<Transform>(mix), recursive);
}

RADICAL_ICALL("UnityEngine.AnimationState::RemoveMixingTransform(UnityEngine.Transform)", void,
              state_remove_mixing, (Il2CppObject* self, Il2CppObject* mix)) {
    if (auto* s = state(self)) s->remove_mixing_transform(object_cast<Transform>(managed::cached_ptr(mix)));
}
RADICAL_ICALL("UnityEngine.AnimationState::RemoveMixingTransform_Injected(System.IntPtr,System.IntPtr)", void,
              state_remove_mixing_inj, (intptr_t self, intptr_t mix)) {
    if (auto* s = state(self)) s->remove_mixing_transform(object_cast<Transform>(mix));
}

}  // namespace
