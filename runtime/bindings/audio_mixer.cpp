// AudioMixer, AudioMixerGroup, AudioMixerSnapshot and AudioSource.outputAudioMixerGroup icalls: thin adapters over
// runtime/audio/audio_mixer.h.
#include <cmath>
#include <string>
#include <vector>

#include "audio/audio.h"
#include "audio/audio_mixer.h"
#include "bindings/direct.h"
#include "core/log.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical {

namespace {

using audio::AudioMixer;
using audio::AudioMixerGroup;
using audio::AudioMixerSnapshot;
using managed::ManagedSpanWrapper;

AudioMixer* mixer_of(intptr_t self) {
    auto* m = object_cast<AudioMixer>(self);
    return m && !m->destroyed ? m : nullptr;
}

// Unity 2020 passes managed strings directly. Borrow their UTF-16 storage for the injected binding.
ManagedSpanWrapper string_span(Il2CppString* s) {
    if (!s) return {};
    return {il2cpp::il2cpp_string_chars(s), il2cpp::il2cpp_string_length(s)};
}

Il2CppObject* group_wrapper(const AudioMixer& m, int index) {
    if (index < 0 || size_t(index) >= m.groups.size()) return nullptr;
    Object* o = m.groups[size_t(index)].object_id ? find_object(m.groups[size_t(index)].object_id) : nullptr;
    return o && !o->destroyed ? managed::wrapper_of(o) : nullptr;
}

AudioMixer* group_mixer(intptr_t self) {
    auto* g = object_cast<AudioMixerGroup>(self);
    return g ? g->mixer() : nullptr;
}

Object* source_output_group(intptr_t self) {
    auto* s = object_cast<audio::AudioSourceComponent>(self);
    return s && s->output_group_id ? find_object(s->output_group_id) : nullptr;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::FindSnapshot_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, audio_mixer_find_snapshot, (intptr_t self, ManagedSpanWrapper* name)) {
    AudioMixer* m = mixer_of(self);
    if (!m) return 0;
    const int i = m->find_snapshot(managed::to_utf8(name));
    if (i < 0 || !m->snapshots[size_t(i)].object_id) return 0;
    return managed::return_object(find_object(m->snapshots[size_t(i)].object_id));
}

// AudioMixerSnapshot.TransitionTo(time) and AudioMixer.TransitionToSnapshot.
RADICAL_ICALL("UnityEngine.Audio.AudioMixer::TransitionToSnapshotInternal_Injected(System.IntPtr,System.IntPtr,System.Single)",
              void, audio_mixer_transition_to_snapshot, (intptr_t self, intptr_t snapshot, float seconds)) {
    audio::MainCall timed;
    AudioMixer* m = mixer_of(self);
    auto* s = object_cast<AudioMixerSnapshot>(snapshot);
    if (!m || !s) return;
    const int i = s->mixer() == m ? s->index() : -1;
    if (i < 0) return;
    m->transition({{i, 1.0f}}, seconds);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::TransitionToSnapshots_Injected(System.IntPtr,UnityEngine.Audio.AudioMixerSnapshot[],"
              "UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)",
              void, audio_mixer_transition_to_snapshots,
              (intptr_t self, Il2CppArray* snapshots, ManagedSpanWrapper* weights, float seconds)) {
    audio::MainCall timed;
    AudioMixer* m = mixer_of(self);
    if (!m || !snapshots) return;
    const size_t n = il2cpp::il2cpp_array_length(snapshots);
    auto** items = static_cast<Il2CppObject**>(managed::array_data(snapshots));
    const float* w = weights && weights->begin ? static_cast<const float*>(weights->begin) : nullptr;
    const size_t wn = weights && weights->length > 0 ? size_t(weights->length) : 0;
    std::vector<std::pair<int, float>> blend;
    for (size_t k = 0; k < n; k++) {
        auto* s = items[k] ? object_cast<AudioMixerSnapshot>(managed::cached_ptr(items[k])) : nullptr;
        if (!s || s->mixer() != m) continue;
        const int i = s->index();
        if (i >= 0) blend.push_back({i, k < wn && w ? w[k] : 0.0f});
    }
    m->transition(blend, seconds);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::SetFloat_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)",
              bool, audio_mixer_set_float, (intptr_t self, ManagedSpanWrapper* name, float value)) {
    audio::MainCall timed;
    AudioMixer* m = mixer_of(self);
    return m && m->set_float(managed::to_utf8(name), value);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::ClearFloat_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, audio_mixer_clear_float, (intptr_t self, ManagedSpanWrapper* name)) {
    audio::MainCall timed;
    AudioMixer* m = mixer_of(self);
    return m && m->clear_float(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::GetFloat_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single&)",
              bool, audio_mixer_get_float, (intptr_t self, ManagedSpanWrapper* name, float* value)) {
    AudioMixer* m = mixer_of(self);
    float v = 0;
    const bool ok = m && m->get_float(managed::to_utf8(name), v);
    if (value) *value = ok ? v : 0.0f;
    return ok;
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::FindMatchingGroups_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              Il2CppArray*, audio_mixer_find_matching_groups, (intptr_t self, ManagedSpanWrapper* sub_path)) {
    static Il2CppClass* k = managed::find_class("UnityEngine.Audio", "AudioMixerGroup");
    if (!k) return nullptr;
    AudioMixer* m = mixer_of(self);
    std::vector<Il2CppObject*> found;
    if (m)
        for (int i : m->find_matching_groups(managed::to_utf8(sub_path)))
            if (Il2CppObject* w = group_wrapper(*m, i)) found.push_back(w);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, found.size());
    if (!arr) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < found.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], found[i]);
    return arr;
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::TransitionToSnapshots(UnityEngine.Audio.AudioMixerSnapshot[],System.Single[],System.Single)",
              void, audio_mixer_transition_to_snapshots_direct,
              (Il2CppObject* self, Il2CppArray* snapshots, Il2CppArray* weights, float seconds)) {
    ManagedSpanWrapper w =
        weights ? ManagedSpanWrapper{managed::array_data(weights), int32_t(il2cpp::il2cpp_array_length(weights))}
                : ManagedSpanWrapper{nullptr, 0};
    audio_mixer_transition_to_snapshots(managed::cached_ptr(self), snapshots, &w, seconds);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::FindMatchingGroups(System.String)", Il2CppArray*,
              audio_mixer_find_matching_groups_direct, (Il2CppObject* self, Il2CppString* sub_path)) {
    auto path = string_span(sub_path);
    return audio_mixer_find_matching_groups(managed::cached_ptr(self), &path);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::SetFloat(System.String,System.Single)", bool, audio_mixer_set_float_direct,
              (Il2CppObject* self, Il2CppString* name, float value)) {
    auto param = string_span(name);
    return audio_mixer_set_float(managed::cached_ptr(self), &param, value);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::GetFloat(System.String,System.Single&)", bool, audio_mixer_get_float_direct,
              (Il2CppObject* self, Il2CppString* name, float* value)) {
    auto param = string_span(name);
    return audio_mixer_get_float(managed::cached_ptr(self), &param, value);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::ClearFloat(System.String)", bool, audio_mixer_clear_float_direct,
              (Il2CppObject* self, Il2CppString* name)) {
    auto param = string_span(name);
    return audio_mixer_clear_float(managed::cached_ptr(self), &param);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::get_outputAudioMixerGroup_Injected(System.IntPtr)", intptr_t,
              audio_mixer_get_output_group, (intptr_t self)) {
    AudioMixer* m = mixer_of(self);
    return managed::return_object(m && m->output_group_id ? find_object(m->output_group_id) : nullptr);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::set_outputAudioMixerGroup_Injected(System.IntPtr,System.IntPtr)", void,
              audio_mixer_set_output_group, (intptr_t self, intptr_t group)) {
    audio::MainCall timed;
    AudioMixer* m = mixer_of(self);
    if (!m) return;
    auto* g = object_cast<AudioMixerGroup>(group);
    // A mixer can't play into one of its own groups.
    if (g && g->mixer() == m) return;
    m->set_output_group(g ? g->instance_id : 0);
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::get_updateMode_Injected(System.IntPtr)", int32_t, audio_mixer_get_update_mode,
              (intptr_t self)) {
    AudioMixer* m = mixer_of(self);
    return m ? m->update_mode : 0;
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::set_updateMode_Injected(System.IntPtr,UnityEngine.Audio.AudioMixerUpdateMode)",
              void, audio_mixer_set_update_mode, (intptr_t self, int32_t mode)) {
    if (AudioMixer* m = mixer_of(self)) m->update_mode = mode == 1 ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixer::GetAbsoluteAudibilityFromGroup_Injected(System.IntPtr,System.IntPtr)", float,
              audio_mixer_get_absolute_audibility, (intptr_t self, intptr_t group)) {
    AudioMixer* m = mixer_of(self);
    auto* g = object_cast<AudioMixerGroup>(group);
    if (!m || !g || g->mixer() != m) return 0.0f;
    return m->audibility(g->index());
}

RADICAL_ICALL("UnityEngine.Audio.AudioMixerGroup::get_audioMixer_Injected(System.IntPtr)", intptr_t,
              audio_mixer_group_get_mixer, (intptr_t self)) {
    return managed::return_object(group_mixer(self));
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.Audio.AudioMixerGroup::get_audioMixer()", audio_mixer_group_get_mixer_direct,
                       group_mixer)

RADICAL_ICALL("UnityEngine.Audio.AudioMixerSnapshot::get_audioMixer_Injected(System.IntPtr)", intptr_t,
              audio_mixer_snapshot_get_mixer, (intptr_t self)) {
    auto* s = object_cast<AudioMixerSnapshot>(self);
    return managed::return_object(s ? s->mixer() : nullptr);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_outputAudioMixerGroup_Injected(System.IntPtr)", intptr_t,
              audio_source_get_output_group, (intptr_t self)) {
    return managed::return_object(source_output_group(self));
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.AudioSource::get_outputAudioMixerGroup()", audio_source_get_output_group_direct,
                       source_output_group)

RADICAL_ICALL("UnityEngine.AudioSource::set_outputAudioMixerGroup_Injected(System.IntPtr,System.IntPtr)", void,
              audio_source_set_output_group, (intptr_t self, intptr_t group)) {
    audio::MainCall timed;
    auto* s = object_cast<audio::AudioSourceComponent>(self);
    if (!s) return;
    auto* g = object_cast<AudioMixerGroup>(group);
    const int32_t id = g ? g->instance_id : 0;
    if (id == s->output_group_id) return;
    s->output_group_id = id;
    audio::route_source(s);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.AudioSource::set_outputAudioMixerGroup(UnityEngine.Audio.AudioMixerGroup)",
                       audio_source_set_output_group_direct, audio_source_set_output_group)

}  // namespace radical
