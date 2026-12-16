// Unity 2020 passes managed receivers. Unity 6 injects the native receiver
// (m_CachedPtr for Animation, TrackedReference.m_Ptr for AnimationState).
#include "animation/legacy.h"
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

void rewind_states(Animation* a, bool stop) {
    if (!a) return;
    if (stop) a->started = true;
    for (auto& s : a->states) {
        if (stop) s->stop();
        else s->rewind();
    }
}

#define ANIM_CALL(NAME, TYPE, BODY)                                                                    \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "()", TYPE, legacy_##NAME, (Il2CppObject* self)) {     \
        auto* a = animation(self); BODY                                                                 \
    }                                                                                                   \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "_Injected(System.IntPtr)", TYPE, legacy_##NAME##_inj, \
                  (intptr_t self)) { auto* a = animation(self); BODY }

ANIM_CALL(GetClipCount, int32_t, return a ? int32_t(a->states.size()) : 0;)
ANIM_CALL(GetStateCount, int32_t, return a ? int32_t(a->states.size()) : 0;)
ANIM_CALL(get_isPlaying, bool, return playing(a);)
ANIM_CALL(get_playAutomatically, bool, return a && a->play_automatically;)
ANIM_CALL(get_wrapMode, int32_t, return a ? a->wrap_mode : 0;)
ANIM_CALL(Stop, void, rewind_states(a, true);)
ANIM_CALL(Rewind, void, rewind_states(a, false);)
ANIM_CALL(Sample, void, if (a) a->evaluate(0, true);)
#undef ANIM_CALL

#define ANIM_ARG(NAME, TYPE, SIG, ARG, BODY)                                                             \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "(" SIG ")", TYPE, legacy_##NAME,                        \
                  (Il2CppObject* self, ARG v)) { auto* a = animation(self); BODY }                         \
    RADICAL_ICALL("UnityEngine.Animation::" #NAME "_Injected(System.IntPtr," SIG ")", TYPE,                \
                  legacy_##NAME##_inj, (intptr_t self, ARG v)) { auto* a = animation(self); BODY }

ANIM_ARG(GetStateAtIndex, Il2CppObject*, "System.Int32", int32_t,
         return a && size_t(v) < a->states.size() ? a->states[size_t(v)]->wrapper() : nullptr;)
ANIM_ARG(PlayDefaultAnimation, bool, "UnityEngine.PlayMode", int32_t, return a && a->play(a->default_state(), v);)
ANIM_ARG(set_playAutomatically, void, "System.Boolean", bool, if (a) a->play_automatically = v;)
ANIM_ARG(set_wrapMode, void, "UnityEngine.WrapMode", int32_t, if (a) a->wrap_mode = v;)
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

RADICAL_ICALL("UnityEngine.Animation::get_clip()", Il2CppObject*, legacy_clip, (Il2CppObject* self)) {
    auto* a = animation(self);
    return a ? managed::wrapper_of(find_object(a->default_clip_id)) : nullptr;
}
RADICAL_ICALL("UnityEngine.Animation::get_clip_Injected(System.IntPtr)", intptr_t, legacy_clip_inj, (intptr_t self)) {
    auto* a = animation(self);
    return a ? managed::return_object(find_object(a->default_clip_id)) : 0;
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
STATE_PROPERTY(enabled, bool, "System.Boolean", s->enabled, s->enabled = v)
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

void set_clip(Animation* a, AnimationClip* clip) {
    if (!a) return;
    a->default_clip_id = clip ? clip->instance_id : 0;
    a->add_clip(clip);
}
RADICAL_ICALL("UnityEngine.Animation::set_clip(UnityEngine.AnimationClip)", void, legacy_set_clip,
              (Il2CppObject* self, Il2CppObject* clip)) {
    set_clip(animation(self), object_cast<AnimationClip>(managed::cached_ptr(clip)));
}
RADICAL_ICALL("UnityEngine.Animation::set_clip_Injected(System.IntPtr,System.IntPtr)", void, legacy_set_clip_inj,
              (intptr_t self, intptr_t clip)) {
    set_clip(animation(self), object_cast<AnimationClip>(clip));
}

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

}  // namespace
