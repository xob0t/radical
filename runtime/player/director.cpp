// A PlayableDirector's Timeline: its tracks read from the TimelineAsset, the activation and animation tracks'
// evaluation, the directors' update pass, and the director_* API. Moved verbatim out of player.cpp.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "animation/timeline.h"
#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "bindings/managed_list.h"
#include "bindings/playables.h"
#include "core/animation_curve.h"
#include "core/class_cache.h"
#include "core/log.h"
#include "player/active.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::player {

namespace {

template <class T>
bool read_field_val(Il2CppObject* obj, const char* name, T* out) {
    if (!obj) return false;
    FieldInfo* f = find_field_hier(il2cpp::il2cpp_object_get_class(obj), name);
    if (!f) return false;
    std::memcpy(out, reinterpret_cast<const uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(f), sizeof(T));
    return true;
}

void send_director_event(PlayableDirector* pd, const char* method_name, const char* field_name) {
    if (!pd) return;
    Il2CppObject* w = managed::wrapper_of(pd);
    if (!w) return;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(w);
    std::string what = std::string("PlayableDirector.") + method_name;
    std::string saved = icalls::current_phase();
    icalls::set_phase(what);
    if (il2cpp::il2cpp_array_data_ptr) {
        // dn2cpp backend: SendOnPlayableDirector* may not be rooted in older builds; invoke the delegate field directly.
        Il2CppObject* del = nullptr;
        if (read_field_val(w, field_name, &del) && del) managed::invoke_dn2cpp_delegate(del, what.c_str(), w);
    } else if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, method_name, 0)) {
        managed::invoke(m, w, nullptr, what.c_str());
    }
    icalls::set_phase(saved);
}

bool track_is(Il2CppObject* track_obj, const char* name) {
    const char* tname = track_obj ? il2cpp::il2cpp_class_get_name(il2cpp::il2cpp_object_get_class(track_obj)) : nullptr;
    return tname && std::strcmp(tname, name) == 0;
}

bool track_is_or_derives(Il2CppObject* track_obj, const char* name) {
    for (Il2CppClass* k = track_obj ? il2cpp::il2cpp_object_get_class(track_obj) : nullptr; k;
         k = il2cpp::il2cpp_class_get_parent(k)) {
        const char* tname = il2cpp::il2cpp_class_get_name(k);
        if (tname && std::strcmp(tname, name) == 0) return true;
    }
    return false;
}

// What a track is bound to in the director's scene bindings (null when unbound or destroyed).
Object* track_binding(const PlayableDirector* pd, Il2CppObject* track_obj) {
    Object* track_native = object_from_ptr(managed::cached_ptr(track_obj));
    if (!track_native) return nullptr;
    for (const auto& b : pd->scene_bindings) {
        if (b.key_id != track_native->instance_id) continue;
        // Bindings hold instance ids: a destroyed (or replaced) value no longer resolves.
        Object* value = b.value_id ? find_object(b.value_id) : nullptr;
        return value && !value->destroying ? value : nullptr;
    }
    return nullptr;
}

int32_t native_id(Il2CppObject* obj) {
    Object* o = obj ? object_from_ptr(managed::cached_ptr(obj)) : nullptr;
    return o ? o->instance_id : 0;
}

// Deterministic IEEE round-to-nearest-even matching C# Mathf.Round(float) -> (float)Math.Round((double)f),
// independent of the host FPU rounding mode.
float round_to_nearest_even(float x) {
    if (!std::isfinite(x) || std::fabs(x) >= 8388608.0f) return x;
    const double d = double(x);
    const double lo = std::floor(d);
    const double frac = d - lo;
    double r = lo;
    if (frac > 0.5) r = lo + 1.0;
    else if (frac == 0.5 && std::fmod(lo, 2.0) != 0.0) r = lo + 1.0;
    return std::copysign(float(r), x);
}

bool animation_clip_empty(const AnimationClip* clip) {
    if (!clip) return true;
    const auto& d = clip->ensure_bindings();
    return !d || (d->bindings.empty() && d->events.empty());
}

double track_curves_length(Il2CppObject* track_obj) {
    Il2CppObject* curves = nullptr;
    read_field_val(track_obj, "m_Curves", &curves);
    auto* clip = fast_object_cast<AnimationClip>(object_from_ptr(managed::cached_ptr(curves)));
    return timeline_animation_clip_length(clip);
}

// An AnimationTrack's clips (AnimationPlayableAssets) or, with none, its recorded infinite clip: one layer.
// Where an AnimationTrack's root transform offsets come from (anim::TrackOffsetSource): its top-level track's offset
// mode and transform, read from Timeline 1.8's serialized fields (rotations as m_EulerAngles).
anim::TrackOffsetSource read_offset_source(Il2CppObject* top_track, const Animator* animator) {
    anim::TrackOffsetSource src;
    read_field_val(top_track, "m_TrackOffset", &src.track_offset);
    read_field_val(top_track, "m_Position", &src.position);
    read_field_val(top_track, "m_EulerAngles", &src.euler);
    src.has_controller = animator && animator->controller;
    return src;
}

// One AnimationTrack's clips (the track itself or one of its override tracks), with the root offsets from `offsets`
// (the top-level track's source) over each clip's own. Sets `can_compile` per Unity's AnimationTrack.CanCompileClips():
// m_Clips.Count > 0 || (m_InfiniteClip != null && !m_InfiniteClip.empty).
std::vector<PlayableDirector::AnimationClipState> parse_animation_layer(Il2CppObject* track_obj, double& max_end,
                                                                        const anim::TrackOffsetSource& offsets,
                                                                        bool& can_compile) {
    can_compile = false;
    std::vector<PlayableDirector::AnimationClipState> out;
    auto compose = [&](PlayableDirector::AnimationClipState& c, const Vector3& clip_pos, const Vector3& clip_euler) {
        c.root_offset = anim::timeline_root_offset(offsets, clip_pos, clip_euler, c.offset_pos, c.offset_rot);
    };
    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    size_t clip_count = 0;
    Il2CppObject* const* clip_slots = bindings::read_ref_list(clips_list, clip_count);
    for (size_t ci = 0; ci < clip_count; ci++) {
        Il2CppObject* clip_obj = clip_slots[ci];
        if (!clip_obj) continue;
        PlayableDirector::AnimationClipState c;
        double dur = 0.0, ease_in = 0.0, ease_out = 0.0, blend_in = 0.0, blend_out = 0.0;
        read_field_val(clip_obj, "m_Start", &c.start);
        read_field_val(clip_obj, "m_Duration", &dur);
        read_field_val(clip_obj, "m_ClipIn", &c.clip_in);
        read_field_val(clip_obj, "m_TimeScale", &c.time_scale);
        read_field_val(clip_obj, "m_PreExtrapolationMode", &c.pre_mode);
        read_field_val(clip_obj, "m_PostExtrapolationMode", &c.post_mode);
        read_field_val(clip_obj, "m_PreExtrapolationTime", &c.pre_time);
        read_field_val(clip_obj, "m_PostExtrapolationTime", &c.post_time);
        read_field_val(clip_obj, "m_EaseInDuration", &ease_in);
        read_field_val(clip_obj, "m_EaseOutDuration", &ease_out);
        read_field_val(clip_obj, "m_BlendInDuration", &blend_in);
        read_field_val(clip_obj, "m_BlendOutDuration", &blend_out);
        // TimelineClip.mixInDuration: the blend with the clip before when there is one, else the ease.
        c.mix_in = blend_in > 0.0 ? blend_in : ease_in;
        c.mix_out = blend_out > 0.0 ? blend_out : ease_out;
        // TimelineClip.mixInCurve / mixOutCurve: the authored curve when it has two keys or more.
        auto authored = [&](const char* field) -> std::shared_ptr<NativeAnimationCurve> {
            Il2CppObject* curve = nullptr;
            intptr_t ptr = 0;
            if (!read_field_val(clip_obj, field, &curve) || !curve || !read_field_val(curve, "m_Ptr", &ptr) || !ptr)
                return nullptr;
            std::shared_ptr<NativeAnimationCurve> native = acquire_animation_curve(ptr);
            if (!native) return nullptr;
            std::lock_guard<NativeAnimationCurve::Mutex> lock(native->mutex);
            return native->keys.size() >= 2 ? native : nullptr;
        };
        c.mix_in_curve = authored("m_MixInCurve");
        c.mix_out_curve = authored("m_MixOutCurve");
        c.end = c.start + dur;
        if (c.end > max_end) max_end = c.end;
        Il2CppObject* asset = nullptr;
        read_field_val(clip_obj, "m_Asset", &asset);
        if (!asset || !track_is(asset, "AnimationPlayableAsset")) continue;
        Il2CppObject* anim_clip = nullptr;
        read_field_val(asset, "m_Clip", &anim_clip);
        read_field_val(asset, "m_Loop", &c.loop);
        {
            Vector3 pos{0, 0, 0}, euler{0, 0, 0};
            uint8_t remove_start = 1;
            read_field_val(asset, "m_Position", &pos);
            read_field_val(asset, "m_EulerAngles", &euler);
            read_field_val(asset, "m_RemoveStartOffset", &remove_start);
            c.clip_offset_pos = pos;
            c.clip_offset_euler = euler;
            compose(c, pos, euler);
            c.remove_start = remove_start != 0;
        }
        c.clip_id = native_id(anim_clip);
        if (c.clip_id && dur > 0.0) out.push_back(c);
    }
    if (clip_count == 0) {
        // !inClipMode: AnimationTrack.GetSequenceTime() uses TimeUtility.GetAnimationClipLength(m_InfiniteClip)
        // with start = 0 (m_InfiniteClipTimeOffset is editor-only and ignored by Unity's runtime).
        Il2CppObject* infinite = nullptr;
        read_field_val(track_obj, "m_InfiniteClip", &infinite);
        auto* clip = fast_object_cast<AnimationClip>(object_from_ptr(managed::cached_ptr(infinite)));
        if (clip && !animation_clip_empty(clip)) {
            can_compile = true;
            const double len = timeline_animation_clip_length(clip);
            if (len > max_end) max_end = len;
            // Unity's InfiniteRuntimeClip: the recorded clip plays at timeline time over the whole timeline,
            // held at its ends by the clip's own sampling (including 0-length single-keyframe pose clips).
            PlayableDirector::AnimationClipState c;
            c.start = 0.0;
            c.end = len;
            c.infinite = true;
            c.pre_time = c.post_time = std::numeric_limits<double>::infinity();
            c.clip_id = clip->instance_id;
            c.loop = 2;
            {  // this track's recorded clip offsets, without removing its start (AnimationTrack's infinite playable)
                Vector3 pos{0, 0, 0}, euler{0, 0, 0};
                read_field_val(track_obj, "m_InfiniteClipOffsetPosition", &pos);
                read_field_val(track_obj, "m_InfiniteClipOffsetEulerAngles", &euler);
                c.clip_offset_pos = pos;
                c.clip_offset_euler = euler;
                compose(c, pos, euler);
            }
            out.push_back(c);
        }
    } else {
        // inClipMode: AnimationTrack.GetSequenceTime() delegates to TrackAsset.GetSequenceTime(), which also
        // includes TrackAsset.m_Curves (via TimeUtility.GetAnimationClipLength).
        can_compile = true;
        const double curves_end = track_curves_length(track_obj);
        if (curves_end > max_end) max_end = curves_end;
    }
    // Unity's TrackAsset.CalculateExtrapolationTimes(): recompute pre/post extrapolation times from clip gaps
    // when building the track playable (script-created TimelineAssets serialize 0 for both).
    anim::calculate_extrapolation_times(out);
    std::stable_sort(out.begin(), out.end(), [](const PlayableDirector::AnimationClipState& a,
                                                const PlayableDirector::AnimationClipState& b) {
        return a.reach() < b.reach();
    });
    return out;
}

Animator* resolve_animation_track_animator(Object* bound) {
    if (!bound || bound->destroying) return nullptr;
    if (auto* a = fast_object_cast<Animator>(bound)) return a;
    if (auto* go = fast_object_cast<GameObject>(bound)) {
        for (Component* c : go->components)
            if (c && c->class_id == ClassID::Animator && !c->destroying) return static_cast<Animator*>(c);
    }
    return nullptr;
}

GameObject* resolve_activation_track_target(Object* bound) {
    if (!bound || bound->destroying) return nullptr;
    GameObject* target = nullptr;
    if (bound->class_id == ClassID::GameObject) target = static_cast<GameObject*>(bound);
    else if (auto* c = fast_object_cast<Component>(bound)) target = c->game_object;
    return target && !target->destroyed && !target->destroying ? target : nullptr;
}

audio::AudioSourceComponent* resolve_audio_track_source(Object* bound) {
    if (!bound || bound->destroying) return nullptr;
    if (auto* s = fast_object_cast<audio::AudioSourceComponent>(bound)) return s;
    if (auto* go = fast_object_cast<GameObject>(bound)) {
        for (Component* c : go->components)
            if (c && c->class_id == ClassID::AudioSource && !c->destroying)
                return static_cast<audio::AudioSourceComponent*>(c);
    }
    return nullptr;
}

std::shared_ptr<audio::Source> make_director_audio_voice() {
    return std::shared_ptr<audio::Source>(new audio::Source(), [](audio::Source* s) {
        if (!s) return;
        if (s->active && audio::started()) {
            if (audio::Mixer* m = audio::mixer()) m->stop(*s);
        }
        delete s;
    });
}

void sanitize_audio_bus(int& bus_id, float& input_scale) {
    if (bus_id < 0 || bus_id >= audio::Mixer::kMaxBuses) bus_id = 0;
    if (!std::isfinite(input_scale) || input_scale < 0.0f) input_scale = 0.0f;
}

void stop_audio_tracks(PlayableDirector* pd) {
    if (!pd) return;
    audio::Mixer* m = audio::started() ? audio::mixer() : nullptr;
    for (auto& tr : pd->audio_tracks) {
        for (auto& c : tr.clips) {
            if (c.voice && c.voice->active && m) m->stop(*c.voice);
            c.playing = false;
        }
    }
}

void pause_audio_tracks(PlayableDirector* pd) {
    if (!pd) return;
    if (audio::started()) {
        if (audio::Mixer* m = audio::mixer()) {
            for (auto& tr : pd->audio_tracks) {
                for (auto& c : tr.clips) {
                    if (!c.playing || !c.voice || !c.voice->active) continue;
                    m->pause(*c.voice);
                }
            }
        }
    }
    bindings::playables_stop_graph_audio(director_graph(pd));
}

void resume_audio_tracks(PlayableDirector* pd) {
    if (!pd || !audio::started()) return;
    audio::Mixer* m = audio::mixer();
    if (!m) return;
    const bool audible = !pd->root_paused && std::fabs(pd->root_speed) > 1e-6;
    const double cur_time = pd->time;
    const bool seek_needed = pd->audio_seek_dirty || pd->time_dirty;
    for (auto& tr : pd->audio_tracks) {
        for (auto& c : tr.clips) {
            if (!c.playing || !c.voice || !c.voice->active) continue;
            const bool in_range = audible && cur_time >= c.start && cur_time < c.end;
            auto* clip = in_range ? fast_object_cast<AudioClip>(find_object(c.clip_id)) : nullptr;
            auto clip_data = (clip && !clip->destroying) ? audio::clip_audio(clip) : nullptr;
            if (!clip_data) {
                m->stop(*c.voice);
                c.playing = false;
                continue;
            }
            const double scale = c.time_scale > 0.0 ? c.time_scale : 1.0;
            double local = (cur_time - c.start) * scale + c.clip_in;
            if (local < 0.0) local = 0.0;
            const double clip_len = clip->length > 0.0f ? double(clip->length) : 0.0;
            if (!c.loop && clip_len > 0.0 && local >= clip_len) {
                m->stop(*c.voice);
                c.playing = false;
                continue;
            }
            if (c.loop && clip_len > 0.0) local = std::fmod(local, clip_len);
            if (seek_needed) {
                const int rate =
                    clip_data->rate() > 0 ? clip_data->rate() : (clip->frequency > 0 ? clip->frequency : m->rate());
                int64_t sample_frame = 0;
                audio::seconds_to_sample(float(local), rate, sample_frame);
                m->set_position(*c.voice, sample_frame);
            }
            m->unpause(*c.voice);
        }
    }
    if (!pd->time_dirty) pd->audio_seek_dirty = false;
}

float audio_clip_mix_weight(const PlayableDirector::AudioClipState& c, double t) {
    float w = 1.0f;
    const double rel_in = t - c.start;
    if (c.mix_in > 0.0 && rel_in < c.mix_in) {
        const float u = std::clamp(float(rel_in / c.mix_in), 0.0f, 1.0f);
        if (c.mix_in_curve) w *= std::clamp(c.mix_in_curve->evaluate(u), 0.0f, 1.0f);
        else w *= u;
    }
    const double rel_out = c.end - t;
    if (c.mix_out > 0.0 && rel_out < c.mix_out) {
        const float u = std::clamp(float(rel_out / c.mix_out), 0.0f, 1.0f);
        if (c.mix_out_curve) w *= std::clamp(c.mix_out_curve->evaluate(1.0f - u), 0.0f, 1.0f);
        else w *= u;
    }
    return std::clamp(w, 0.0f, 1.0f);
}

void parse_audio_track(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end) {
    PlayableDirector::AudioTrackState st;
    st.track_id = native_id(track_obj);
    if (auto* src = resolve_audio_track_source(track_binding(pd, track_obj))) st.audio_source_id = src->instance_id;
    Il2CppObject* track_props = nullptr;
    if (read_field_val(track_obj, "m_TrackProperties", &track_props) && track_props) {
        read_field_val(track_props, "volume", &st.volume);
        read_field_val(track_props, "stereoPan", &st.stereo_pan);
        read_field_val(track_props, "spatialBlend", &st.spatial_blend);
    }
    const double curves_end = track_curves_length(track_obj);
    if (curves_end > max_end) max_end = curves_end;

    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    size_t clip_count = 0;
    Il2CppObject* const* clip_slots = bindings::read_ref_list(clips_list, clip_count);
    for (size_t ci = 0; ci < clip_count; ci++) {
        Il2CppObject* clip_obj = clip_slots[ci];
        if (!clip_obj) continue;
        PlayableDirector::AudioClipState c;
        double dur = 0.0, ease_in = 0.0, ease_out = 0.0, blend_in = 0.0, blend_out = 0.0;
        read_field_val(clip_obj, "m_Start", &c.start);
        read_field_val(clip_obj, "m_Duration", &dur);
        read_field_val(clip_obj, "m_ClipIn", &c.clip_in);
        read_field_val(clip_obj, "m_TimeScale", &c.time_scale);
        read_field_val(clip_obj, "m_EaseInDuration", &ease_in);
        read_field_val(clip_obj, "m_EaseOutDuration", &ease_out);
        read_field_val(clip_obj, "m_BlendInDuration", &blend_in);
        read_field_val(clip_obj, "m_BlendOutDuration", &blend_out);
        c.mix_in = blend_in > 0.0 ? blend_in : ease_in;
        c.mix_out = blend_out > 0.0 ? blend_out : ease_out;
        auto authored = [&](const char* field) -> std::shared_ptr<NativeAnimationCurve> {
            Il2CppObject* curve = nullptr;
            intptr_t ptr = 0;
            if (!read_field_val(clip_obj, field, &curve) || !curve || !read_field_val(curve, "m_Ptr", &ptr) || !ptr)
                return nullptr;
            std::shared_ptr<NativeAnimationCurve> native = acquire_animation_curve(ptr);
            if (!native) return nullptr;
            std::lock_guard<NativeAnimationCurve::Mutex> lock(native->mutex);
            return native->keys.size() >= 2 ? native : nullptr;
        };
        c.mix_in_curve = authored("m_MixInCurve");
        c.mix_out_curve = authored("m_MixOutCurve");
        c.end = c.start + dur;
        if (c.end > max_end) max_end = c.end;

        Il2CppObject* asset = nullptr;
        read_field_val(clip_obj, "m_Asset", &asset);
        if (!asset || !track_is(asset, "AudioPlayableAsset")) continue;
        Il2CppObject* audio_clip = nullptr;
        read_field_val(asset, "m_Clip", &audio_clip);
        uint8_t loop = 0;
        read_field_val(asset, "m_Loop", &loop);
        c.loop = loop != 0;
        Il2CppObject* clip_props = nullptr;
        if (read_field_val(asset, "m_ClipProperties", &clip_props) && clip_props)
            read_field_val(clip_props, "volume", &c.clip_volume);
        c.clip_id = native_id(audio_clip);
        if (c.clip_id && dur > 0.0) st.clips.push_back(std::move(c));
    }
    if (!st.clips.empty()) pd->audio_tracks.push_back(std::move(st));
}

void evaluate_audio_tracks(PlayableDirector* pd, double prev_time, double cur_time) {
    if (!pd) return;
    const bool seek_dirty = pd->audio_seek_dirty;
    pd->audio_seek_dirty = false;
    if (pd->audio_tracks.empty()) return;
    const bool audible_step = pd->play_state == 1 && !pd->root_paused && std::fabs(pd->root_speed) > 1e-6;
    const bool wrapped = (pd->root_speed > 0.0 && prev_time >= 0.0 && cur_time < prev_time) ||
                         (pd->root_speed < 0.0 && prev_time >= 0.0 && cur_time > prev_time);
    const bool jumped = seek_dirty || wrapped || prev_time < 0.0 || std::fabs(cur_time - prev_time) > 0.25;
    for (auto& tr : pd->audio_tracks) {
        auto* target =
            tr.audio_source_id ? fast_object_cast<audio::AudioSourceComponent>(find_object(tr.audio_source_id)) : nullptr;
        if (target && target->destroying) target = nullptr;
        const bool target_muted =
            target && (target->source.mute || !target->enabled ||
                       (target->game_object && !target->game_object->active_in_hierarchy()));
        const float track_vol = std::clamp(tr.volume, 0.0f, 1.0f);
        const float target_vol = target ? std::clamp(target->source.volume, 0.0f, 1.0f) : 1.0f;
        const float target_pan = target ? target->source.pan : 0.0f;
        const float target_pitch = target ? target->source.pitch : 1.0f;
        for (auto& c : tr.clips) {
            const bool in_range = audible_step && cur_time >= c.start && cur_time < c.end;
            if (!in_range) {
                if (c.playing || (c.voice && c.voice->active)) {
                    if (c.voice && c.voice->active && audio::started()) {
                        if (audio::Mixer* m = audio::mixer()) m->stop(*c.voice);
                    }
                    c.playing = false;
                }
                continue;
            }
            auto* clip = fast_object_cast<AudioClip>(find_object(c.clip_id));
            auto clip_data = (clip && !clip->destroying) ? audio::clip_audio(clip) : nullptr;
            if (!clip_data) {
                if (c.voice && c.voice->active && audio::started()) {
                    if (audio::Mixer* m = audio::mixer()) m->stop(*c.voice);
                }
                c.playing = false;
                continue;
            }
            audio::Mixer* m = audio::mixer();
            if (!m) {
                c.playing = false;
                continue;
            }
            const double scale = c.time_scale > 0.0 ? c.time_scale : 1.0;
            double local = (cur_time - c.start) * scale + c.clip_in;
            if (local < 0.0) local = 0.0;
            const double clip_len = clip->length > 0.0f ? double(clip->length) : 0.0;
            if (!c.loop && clip_len > 0.0 && local >= clip_len) {
                if (c.playing && c.voice && c.voice->active) m->stop(*c.voice);
                c.playing = false;
                continue;
            }
            if (c.loop && clip_len > 0.0) local = std::fmod(local, clip_len);

            if (!c.voice) c.voice = make_director_audio_voice();
            const int prev_bus_id = c.voice->bus_id;
            const float prev_bus_input_scale = c.voice->bus_input_scale;
            int new_bus_id = 0;
            float new_bus_input_scale = 1.0f;

            const float mix_w = audio_clip_mix_weight(c, cur_time);
            c.voice->volume = std::clamp(track_vol * std::clamp(c.clip_volume, 0.0f, 1.0f) * mix_w * target_vol, 0.0f, 1.0f);
            c.voice->pan = std::clamp(tr.stereo_pan + target_pan, -1.0f, 1.0f);
            c.voice->pitch = float(scale * pd->root_speed) * target_pitch;
            c.voice->mute = target_muted;
            c.voice->loop = c.loop;
            if (target) {
                audio::route_source(target);
                new_bus_id = target->source.bus_id;
                new_bus_input_scale = target->source.bus_input_scale;
                c.voice->priority = target->source.priority;
                c.voice->ignore_listener_pause = target->source.ignore_listener_pause;
                const float blend = std::clamp(std::max(tr.spatial_blend, target->spatial.blend), 0.0f, 1.0f);
                c.voice->attenuation = blend > 0.0f ? target->source.attenuation : 1.0f;
                c.voice->spatial_pan = blend > 0.0f ? target->source.spatial_pan : audio::SpatialPan{};
                c.voice->spatial_pan.blend = blend;
            } else {
                c.voice->attenuation = 1.0f;
                c.voice->spatial_pan = audio::SpatialPan{};
            }
            sanitize_audio_bus(new_bus_id, new_bus_input_scale);

            const int rate = clip_data->rate() > 0 ? clip_data->rate() : (clip->frequency > 0 ? clip->frequency : m->rate());
            int64_t sample_frame = 0;
            audio::seconds_to_sample(float(local), rate, sample_frame);
            if (!c.playing || !c.voice->active) {
                m->set_clip(*c.voice, clip_data);
                m->set_loop(*c.voice, c.loop);
                m->set_source_bus(*c.voice, new_bus_id, new_bus_input_scale);
                c.voice->start_frame = sample_frame;
                m->update_params(*c.voice);
                m->play(*c.voice);
                c.playing = true;
            } else {
                if (prev_bus_id != new_bus_id || prev_bus_input_scale != new_bus_input_scale) {
                    m->set_source_bus(*c.voice, new_bus_id, new_bus_input_scale);
                }
                if (c.voice->paused) m->unpause(*c.voice);
                m->set_loop(*c.voice, c.loop);
                m->update_params(*c.voice);
                if (jumped) m->set_position(*c.voice, sample_frame);
            }
        }
    }
}

void parse_animation_track_layers(Il2CppObject* track_obj, const Animator* animator, double& max_end, bool parent_muted,
                                  PlayableDirector::AnimationTrackState& st) {
    st.layers.clear();
    st.parsed_has_controller = animator && animator->controller;
    st.parent_muted = parent_muted;
    const anim::TrackOffsetSource offsets = read_offset_source(track_obj, animator);
    st.has_offset_source = true;
    st.track_offset = offsets.track_offset;
    st.track_offset_pos = offsets.position;
    st.track_offset_euler = offsets.euler;
    if (!parent_muted) {
        bool parent_compiles = false;
        auto layer = parse_animation_layer(track_obj, max_end, offsets, parent_compiles);
        if (parent_compiles) st.layers.push_back(std::move(layer));
    }
    Il2CppObject* children_list = nullptr;
    read_field_val(track_obj, "m_Children", &children_list);
    size_t child_count = 0;
    Il2CppObject* const* child_slots = bindings::read_ref_list(children_list, child_count);
    for (size_t i = 0; i < child_count; i++) {
        Il2CppObject* child = child_slots[i];
        if (!child) continue;
        uint8_t muted = 0;
        read_field_val(child, "m_Muted", &muted);
        if (muted || !track_is(child, "AnimationTrack")) continue;
        bool child_compiles = false;
        auto layer = parse_animation_layer(child, max_end, offsets, child_compiles);  // the parent's mode and transform
        if (child_compiles) st.layers.push_back(std::move(layer));
    }
}

void refresh_animation_track_offsets(PlayableDirector::AnimationTrackState& tr, const Animator* animator) {
    const bool has_ctrl = animator && animator->controller;
    tr.parsed_has_controller = has_ctrl;
    if (tr.has_offset_source) {
        anim::TrackOffsetSource src;
        src.track_offset = tr.track_offset;
        src.has_controller = has_ctrl;
        src.position = tr.track_offset_pos;
        src.euler = tr.track_offset_euler;
        for (auto& layer : tr.layers) {
            for (auto& c : layer) {
                c.root_offset =
                    anim::timeline_root_offset(src, c.clip_offset_pos, c.clip_offset_euler, c.offset_pos, c.offset_rot);
            }
        }
        return;
    }
    if (Object* track_native = tr.track_id ? find_object(tr.track_id) : nullptr) {
        if (Il2CppObject* track_obj = managed::bound_wrapper(track_native)) {
            double ignored_max_end = 0.0;
            parse_animation_track_layers(track_obj, animator, ignored_max_end, tr.parent_muted, tr);
        }
    }
}

bool animator_still_bound_on_director(const PlayableDirector* pd, int32_t animator_id) {
    if (!animator_id) return false;
    for (const auto& tr : pd->animation_tracks)
        if (tr.animator_id == animator_id) return true;
    return false;
}

std::vector<std::vector<anim::TimelineSample>> collect_animator_layers(const PlayableDirector* pd, int32_t animator_id,
                                                                       double t, bool at_end) {
    std::vector<std::vector<anim::TimelineSample>> out;
    for (const auto& tr : pd->animation_tracks) {
        if (tr.animator_id != animator_id) continue;
        for (size_t li = 0; li < tr.layers.size(); li++) {
            const auto& layer = tr.layers[li];
            std::vector<anim::TimelineSample> samples;
            for (size_t ci = 0; ci < layer.size(); ci++) {
                const auto& c = layer[ci];
                if (c.reach() > t) break;  // sorted by reach(): no later clip contributes yet
                double local = 0.0;
                float w = 1.0f;
                if (!anim::timeline_clip_at(c, t, at_end, local, w) || w <= 0.0f) continue;
                auto* clip = fast_object_cast<AnimationClip>(find_object(c.clip_id));
                if (!clip || animation_clip_empty(clip)) continue;
                const double len = clip->length;
                if (len <= 0.0) {
                    local = 0.0;
                } else {
                    // AnimationPlayableAsset.loop: the clip's own Loop Time unless the asset says otherwise.
                    const bool loops = c.loop == 1 || (c.loop == 0 && clip->loop_time);
                    if (loops) {
                        local = std::fmod(local, len);
                        if (local < 0) local += len;
                    } else {
                        local = std::clamp(local, 0.0, len);
                    }
                }
                anim::TimelineSample smp{c.clip_id, float(local), w};
                smp.root_offset = c.root_offset;
                smp.remove_start = c.remove_start;
                smp.offset_pos = c.offset_pos;
                smp.offset_rot = c.offset_rot;
                smp.track_id = tr.track_id;
                smp.layer_index = int32_t(li);
                smp.clip_index = int32_t(ci);
                samples.push_back(smp);
            }
            out.push_back(std::move(samples));
        }
    }
    return out;
}

// An AnimationTrack (bound or currently unbound): its layer (unless muted), then its unmuted override tracks'
// (in Unity Timeline, mutedInHierarchy only propagates from GroupTracks, so unmuted override tracks still compile
// and contribute duration under a muted parent AnimationTrack, inheriting its binding/offsets). Kept even when
// unbound (animator_id == 0) whenever at least one layer compiles so mid-playback SetGenericBinding() can rebind
// it in place without reparsing sibling tracks.
void parse_animation_track(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end, bool parent_muted) {
    PlayableDirector::AnimationTrackState st;
    st.track_id = native_id(track_obj);
    Animator* animator = resolve_animation_track_animator(track_binding(pd, track_obj));
    st.animator_id = animator ? animator->instance_id : 0;
    parse_animation_track_layers(track_obj, animator, max_end, parent_muted, st);
    if (!st.layers.empty()) pd->animation_tracks.push_back(std::move(st));
}

// The pose of each Animator the director's AnimationTracks drive at time t: every track bound to it, in track
// order, each over the ones before it where it animates something (a track in a gap gives nothing). `sync`
// (PlayableDirector.Evaluate): applied now, so the script that called it sees the result.
void evaluate_animation_tracks(PlayableDirector* pd, double t, bool sync) {
    if (t < 0.0) return;  // Unity leaves AnimationTrack poses untouched at negative timeline times
    const int32_t pd_id = pd->instance_id;
    const bool at_end = pd->duration > 0.0 && t >= pd->duration;
    std::vector<int32_t> animator_ids;
    for (const auto& tr : pd->animation_tracks) {
        if (!tr.animator_id) continue;
        if (std::find(animator_ids.begin(), animator_ids.end(), tr.animator_id) == animator_ids.end())
            animator_ids.push_back(tr.animator_id);
    }
    std::vector<std::pair<int32_t, std::vector<std::vector<anim::TimelineSample>>>> poses;
    poses.reserve(animator_ids.size());
    for (int32_t aid : animator_ids) poses.push_back({aid, collect_animator_layers(pd, aid, t, at_end)});

    const uint64_t play_epoch_before = pd->play_epoch;
    const uint64_t binding_epoch_before = pd->binding_epoch;
    const uint32_t graph_ver_before = pd->graph_version;
    const bool graph_active_before = pd->graph_active;
    for (auto& [animator_id, layers] : poses) {
        pd = live_director(pd_id);
        if (!pd || pd->destroying) return;
        if (pd->play_epoch != play_epoch_before || !pd->tracks_parsed ||
            (graph_active_before && (!pd->graph_active || pd->graph_version != graph_ver_before)))
            return;
        if (pd->binding_epoch != binding_epoch_before) {
            // A callback during an earlier Animator's pose write mutated bindings: skip unbound
            // Animators (never stranding them) and rebuild layers for any surviving target.
            if (!animator_still_bound_on_director(pd, animator_id)) continue;
            layers = collect_animator_layers(pd, animator_id, t, at_end);
        }
        auto* a = fast_object_cast<Animator>(find_object(animator_id));
        if (!a || a->destroying) continue;
        anim::set_timeline_pose(a, pd_id, std::move(layers));
        if (sync) anim::apply_timeline_now(a);
        // Applying (and replacing another director's pose) writes to the scene, which may run scripts.
        if (!live_director(pd_id)) return;
    }
}

// The director let go of what its AnimationTracks drove (stopped, re-parsed or rebound): those Animators keep their
// last pose, and one with a controller hands back to it (anim::release_timeline).
void release_animation_tracks(PlayableDirector* pd) {
    const int32_t pd_id = pd->instance_id;
    std::vector<int32_t> animators;
    for (const auto& tr : pd->animation_tracks)
        if (tr.animator_id) animators.push_back(tr.animator_id);
    for (int32_t aid : animators) {
        anim::release_timeline(fast_object_cast<Animator>(find_object(aid)), pd_id);
        if (!live_director(pd_id)) return;
    }
}

anim::TimelinePruneSpec build_prune_spec(const PlayableDirector* pd, int32_t animator_id) {
    anim::TimelinePruneSpec spec;
    for (const auto& tr : pd->animation_tracks) {
        if (tr.animator_id != animator_id) continue;
        if (tr.track_id) spec.surviving_track_ids.push_back(tr.track_id);
        for (size_t li = 0; li < tr.layers.size(); li++) {
            const auto& layer = tr.layers[li];
            for (size_t ci = 0; ci < layer.size(); ci++) {
                const auto& c = layer[ci];
                if (!c.clip_id) continue;
                spec.surviving_clips.push_back({tr.track_id, int32_t(li), int32_t(ci), c.clip_id, c.root_offset,
                                                c.remove_start, c.offset_pos, c.offset_rot});
            }
        }
    }
    return spec;
}

void apply_surgical_track_binding(PlayableDirector* pd, int32_t key_id, Object* value) {
    if (!pd || !pd->tracks_parsed || !key_id) return;
    const int32_t pd_id = pd->instance_id;
    std::vector<int32_t> release_candidates;
    std::vector<int32_t> prune_candidates;
    auto note_prune = [&](int32_t aid) {
        if (aid && std::find(prune_candidates.begin(), prune_candidates.end(), aid) == prune_candidates.end())
            prune_candidates.push_back(aid);
    };
    for (auto& tr : pd->animation_tracks) {
        if (tr.track_id != key_id) continue;
        Animator* new_anim = resolve_animation_track_animator(value);
        const int32_t old_id = tr.animator_id;
        const int32_t new_id = new_anim ? new_anim->instance_id : 0;
        const bool has_ctrl = new_anim && new_anim->controller;
        if (old_id == new_id) {
            if (new_anim && has_ctrl != tr.parsed_has_controller) {
                refresh_animation_track_offsets(tr, new_anim);
                pd->binding_epoch++;
                note_prune(new_id);
            }
            continue;
        }
        tr.animator_id = new_id;
        pd->binding_epoch++;
        if (new_anim) {
            if (has_ctrl != tr.parsed_has_controller) refresh_animation_track_offsets(tr, new_anim);
            // If new_anim is mid-apply_layered_pose with a pending prune, refresh its spec so reattaching
            // a track un-retires its slots before DeferredPruneGuard compacts them.
            if (anim::timeline_director(new_anim) == pd_id) note_prune(new_id);
        }
        if (old_id) release_candidates.push_back(old_id);
    }
    for (int32_t old_id : release_candidates) {
        auto* old_anim = fast_object_cast<Animator>(find_object(old_id));
        if (!old_anim || old_anim->destroying) continue;
        if (!animator_still_bound_on_director(pd, old_id)) {
            anim::release_timeline(old_anim, pd_id);
            if (live_director(pd_id) != pd) return;
        } else {
            note_prune(old_id);
        }
    }
    for (int32_t aid : prune_candidates) {
        auto* a = fast_object_cast<Animator>(find_object(aid));
        if (!a || a->destroying || !animator_still_bound_on_director(pd, aid)) continue;
        anim::prune_timeline_clips(a, pd_id, build_prune_spec(pd, aid));
    }
    for (auto& tr : pd->activation_tracks) {
        if (tr.track_id != key_id) continue;
        GameObject* new_target = resolve_activation_track_target(value);
        const int32_t new_id = new_target ? new_target->instance_id : 0;
        if (tr.target_id == new_id) continue;
        tr.target_id = new_id;
        tr.captured_initial = false;
        tr.initial_active = false;
    }
    for (auto& tr : pd->audio_tracks) {
        if (tr.track_id != key_id) continue;
        audio::AudioSourceComponent* new_src = resolve_audio_track_source(value);
        tr.audio_source_id = new_src ? new_src->instance_id : 0;
    }
}

void parse_track_recursive(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end) {
    if (!track_obj) return;
    uint8_t muted = 0;
    read_field_val(track_obj, "m_Muted", &muted);
    // Unity's TrackAsset.mutedInHierarchy propagates mute from any ancestor GroupTrack, excluding the entire
    // muted group subtree from both TimelineAsset.CalculateItemsDuration() and playable compilation.
    if (muted && track_is_or_derives(track_obj, "GroupTrack")) return;
    Il2CppClass* tk = il2cpp::il2cpp_object_get_class(track_obj);
    const char* tname = il2cpp::il2cpp_class_get_name(tk);
    if (tname && std::strcmp(tname, "AnimationTrack") == 0) {
        parse_animation_track(pd, track_obj, max_end, muted != 0);
        return;
    }
    if (tname && std::strcmp(tname, "AudioTrack") == 0) {
        if (!muted) parse_audio_track(pd, track_obj, max_end);
        return;
    }
    bool is_activation = tname && std::strcmp(tname, "ActivationTrack") == 0;
    // Any ActivationTrack, bound or not, changes when wrap mode None stops (director_advance).
    if (is_activation && !muted) pd->has_activation_track = true;

    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    size_t clip_count = 0;
    Il2CppObject* const* clip_slots = bindings::read_ref_list(clips_list, clip_count);

    PlayableDirector::ActivationTrackState act_state;
    if (is_activation && !muted) {
        act_state.track_id = native_id(track_obj);
        if (GameObject* target = resolve_activation_track_target(track_binding(pd, track_obj)))
            act_state.target_id = target->instance_id;
        int32_t post = 2;
        read_field_val(track_obj, "m_PostPlaybackState", &post);
        act_state.post_playback_state = post;
    }

    if (!muted) {
        const double curves_end = track_curves_length(track_obj);
        if (curves_end > max_end) max_end = curves_end;
    }

    for (size_t ci = 0; ci < clip_count; ci++) {
        Il2CppObject* clip_obj = clip_slots[ci];
        if (!clip_obj) continue;
        double start = 0.0, dur = 0.0;
        read_field_val(clip_obj, "m_Start", &start);
        read_field_val(clip_obj, "m_Duration", &dur);
        double end = start + dur;
        if (!muted && end > max_end) max_end = end;
        if (is_activation && !muted) act_state.clips.push_back({start, end});
    }

    if (is_activation && !muted) pd->activation_tracks.push_back(std::move(act_state));

    Il2CppObject* children_list = nullptr;
    read_field_val(track_obj, "m_Children", &children_list);
    size_t child_count = 0;
    Il2CppObject* const* child_slots = bindings::read_ref_list(children_list, child_count);
    for (size_t i = 0; i < child_count; i++)
        if (child_slots[i]) parse_track_recursive(pd, child_slots[i], max_end);
}

void ensure_director_parsed(PlayableDirector* pd) {
    if (!pd || pd->tracks_parsed) return;
    pd->tracks_parsed = true;
    pd->bindings_stale_on_stop = false;
    // A new asset or new bindings: the old tracks let go of their Animators first.
    const int32_t pd_id = pd->instance_id;
    stop_audio_tracks(pd);
    release_animation_tracks(pd);
    if (live_director(pd_id) != pd) return;
    pd->activation_tracks.clear();
    pd->has_activation_track = false;
    pd->animation_tracks.clear();
    pd->audio_tracks.clear();
    pd->duration = 0.0;
    Object* playable_asset = pd->playable_asset();
    if (!playable_asset) return;
    Il2CppObject* asset = managed::wrapper_of(playable_asset);
    if (!asset) return;

    double max_end = 0.0;
    Il2CppObject* tracks_list = nullptr;
    read_field_val(asset, "m_Tracks", &tracks_list);
    size_t track_count = 0;
    Il2CppObject* const* track_slots = bindings::read_ref_list(tracks_list, track_count);
    for (size_t i = 0; i < track_count; i++)
        if (track_slots[i]) parse_track_recursive(pd, track_slots[i], max_end);

    int32_t dur_mode = 0;
    double fixed_dur = 0.0;
    read_field_val(asset, "m_DurationMode", &dur_mode);
    read_field_val(asset, "m_FixedDuration", &fixed_dur);
    pd->duration = timeline_asset_duration(dur_mode, fixed_dur, max_end);
    size_t bound_act = 0, bound_anim = 0;
    for (const auto& t : pd->activation_tracks)
        if (t.target_id) bound_act++;
    for (const auto& t : pd->animation_tracks)
        if (t.animator_id) bound_anim++;
    RLOG("director", "PlayableDirector on '%s': asset '%s', duration %.3fs, %zu activation tracks, %zu animation tracks",
         pd->game_object ? pd->game_object->name.c_str() : "?", playable_asset->name.c_str(), pd->duration, bound_act,
         bound_anim);
}

void evaluate_director_interval(PlayableDirector* pd, double prev_time, double cur_time, bool sync = false) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    for (size_t i = 0; i < pd->activation_tracks.size(); i++) {
        auto& tr = pd->activation_tracks[i];
        if (!tr.target_id) continue;
        GameObject* target = live_game_object(tr.target_id);
        if (!target || target->destroying) continue;
        if (!tr.captured_initial) {
            tr.initial_active = target->active_self();
            tr.captured_initial = true;
        }
        // A clip is on for start <= t < end. A timeline whose duration is based on its clips ends one tick before
        // its last clip does (timeline_asset_duration), so at its end, where Hold stays and where None evaluates
        // once more before it stops, that clip is still on; with LeaveAsIs its object stays active after the stop.
        bool active = false;
        for (const auto& clip : tr.clips) {
            if (cur_time >= clip.start && cur_time < clip.end) {
                active = true;
                break;
            }
        }
        set_active(target, active);
        pd = live_director(pd_id);
        if (!pd || pd->destroying) return;
    }
    evaluate_animation_tracks(pd, cur_time, sync);
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    evaluate_audio_tracks(pd, prev_time, cur_time);
}

namespace {
int64_t g_director_pass = 0;  // update_directors passes so far (the current one, while it runs)
uint32_t g_graph_version = 0;

struct PendingPostPlayback {
    int32_t director_id = 0;
    uint64_t post_playback_epoch = 0;
    uint64_t seq = 0;
    bool from_destroy = false;
    PlayableDirector::ActivationTrackState track;
};
std::vector<PendingPostPlayback> g_pending_post_playback;
uint64_t g_post_playback_seq = 0;

void apply_one_post_playback(const PendingPostPlayback& item, bool allow_destroying) {
    if (!item.from_destroy) {
        PlayableDirector* pd = live_director(item.director_id);
        if (!pd || pd->destroyed || (!allow_destroying && pd->destroying)) return;
        if (pd->play_state != 0 || pd->post_playback_epoch != item.post_playback_epoch) return;
    }
    const auto& tr = item.track;
    GameObject* target = live_game_object(tr.target_id);
    if (!target || target->destroying || g_unloading_scenes.count(target->scene_handle)) return;
    if (tr.post_playback_state == 0) set_active(target, true);
    else if (tr.post_playback_state == 1) set_active(target, false);
    else if (tr.post_playback_state == 2 && tr.captured_initial) set_active(target, tr.initial_active);
}

void flush_director_post_playback_for(int32_t director_id, bool allow_destroying = false) {
    const uint64_t cutoff = g_post_playback_seq;
    while (true) {
        auto it = std::find_if(g_pending_post_playback.begin(), g_pending_post_playback.end(),
                               [director_id, cutoff](const PendingPostPlayback& item) {
                                   return item.director_id == director_id && item.seq <= cutoff;
                               });
        if (it == g_pending_post_playback.end()) break;
        PendingPostPlayback item = std::move(*it);
        g_pending_post_playback.erase(it);
        apply_one_post_playback(item, allow_destroying);
    }
}

struct AutoStopEntry {
    int32_t director_id = 0;
    uint64_t play_epoch = 0;
};

struct DirectorIdCache {
    ClassCache<PlayableDirector> cache{ClassID::PlayableDirector};
    std::shared_ptr<const std::vector<int32_t>> ids;
    uint64_t id_epoch = ~uint64_t(0);
    uint32_t graph_version = 0;

    std::shared_ptr<const std::vector<int32_t>> snapshot() {
        // Unity updates graphs in registration order, which can differ from the serialized
        // director order when a subtree starts playing (timeline-end-eval-negative).
        if (graph_version != g_graph_version) {
            cache = ClassCache<PlayableDirector>(ClassID::PlayableDirector);
            graph_version = g_graph_version;
        }
        bool rebuilt = false;
        const auto& dirs = cache.view(
            [](const PlayableDirector* a, const PlayableDirector* b) {
                if (a->graph_version != b->graph_version)
                    return a->graph_version && (!b->graph_version || a->graph_version < b->graph_version);
                return a->creation < b->creation;
            }, &rebuilt);
        if (dirs.empty()) {
            if (rebuilt) ids.reset();
            return nullptr;
        }
        const uint64_t cur_id_epoch = instance_id_change_epoch();
        if (rebuilt || !ids || cur_id_epoch != id_epoch) {
            auto v = std::make_shared<std::vector<int32_t>>();
            v->reserve(dirs.size());
            for (PlayableDirector* pd : dirs) v->push_back(pd->instance_id);
            ids = std::move(v);
            id_epoch = cur_id_epoch;
        }
        return ids;
    }
};

}  // namespace

}  // namespace

void flush_director_post_playback() {
    const uint64_t cutoff = g_post_playback_seq;
    while (true) {
        auto it = std::find_if(g_pending_post_playback.begin(), g_pending_post_playback.end(),
                               [cutoff](const PendingPostPlayback& item) { return item.seq <= cutoff; });
        if (it == g_pending_post_playback.end()) break;
        PendingPostPlayback item = std::move(*it);
        g_pending_post_playback.erase(it);
        apply_one_post_playback(item, false);
    }
}

void director_advance_impl(PlayableDirector* pd, double dt, std::vector<AutoStopEntry>* defer_stop);

void update_directors(const std::string& where) {
    ++g_director_pass;
    flush_director_post_playback();
    static DirectorIdCache director_cache;
    const auto dir_ids = director_cache.snapshot();
    if (!dir_ids) return;
    std::vector<AutoStopEntry> auto_stop;
    for (int32_t id : *dir_ids) {
        PlayableDirector* pd = live_director(id);
        if (!pd || pd->persistent_asset || pd->destroying || !pd->game_object ||
            pd->game_object->persistent_asset || pd->game_object->destroying)
            continue;
        if (!pd->enabled || !active_in_hierarchy(pd->game_object)) continue;
        if (!pd->started_initial) {
            pd->started_initial = true;
            if (pd->initial_state == 1) {
                director_play(pd);
                // As if played when it was activated, just before this pass: it holds on this pass only.
                if (PlayableDirector* p = live_director(id)) p->hold_pass = g_director_pass;
            }
        }
        pd = live_director(id);
        // DirectorUpdateMode.Manual: only the game's Evaluate() moves it; the pass leaves its pose alone.
        if (!pd || pd->destroying || pd->play_state != 1 || pd->update_mode == 3) continue;
        if ((pd->eval_pending || (pd->time_dirty && pd->hold_pass == g_director_pass)) &&
            pd->hold_pass <= g_director_pass) {
            // Its first pass since Play(): evaluate at its start (or sought) time with dt = 0, consuming both
            // eval_pending and time_dirty so a seek before the first pass is not held twice.
            pd->eval_pending = false;
            pd->time_dirty = false;
            const uint64_t epoch_before = pd->play_epoch;
            icalls::set_phase(where + " PlayableDirector");
            evaluate_director_interval(pd, -1.0, pd->time);
            pd = live_director(id);
            if (!pd || pd->destroying || pd->play_state != 1 || pd->play_epoch != epoch_before) continue;
            if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
                const bool has_act = pd->has_activation_track || !pd->activation_tracks.empty();
                if (has_act) auto_stop.push_back({pd->instance_id, pd->play_epoch});
                else pd->end_evaluated = true;
            }
        }
        // The first pass after Play() holds its start time, as Unity's (a 16.5 s Timeline played on frame N at 50 fps
        // stops on frame N + 826, not N + 825; director_play).
        if (pd->hold_pass >= g_director_pass) continue;
        double dt = 0.0;
        if (pd->update_mode == 0 || pd->update_mode == 1) dt = double(state.delta_time);
        else if (pd->update_mode == 2) dt = double(state.unscaled_delta_time);
        icalls::set_phase(where + " PlayableDirector");
        director_advance_impl(pd, dt, &auto_stop);
    }
    // Unity finishes evaluating all directors in Update.DirectorUpdate before sending stopped events for None
    // directors that completed in this pass (tests/conformance timeline-end-eval-far-past).
    for (const AutoStopEntry& entry : auto_stop) {
        PlayableDirector* pd = live_director(entry.director_id);
        if (pd && !pd->destroying && pd->play_state == 1 && pd->play_epoch == entry.play_epoch) {
            icalls::set_phase(where + " PlayableDirector");
            director_stop(pd);
        }
    }
}

double timeline_animation_clip_length(const AnimationClip* clip) {
    if (animation_clip_empty(clip)) return 0.0;
    double length = double(clip->length);
    if (clip->sample_rate > 0.0f) {
        const double frames = double(round_to_nearest_even(clip->length * clip->sample_rate));
        length = frames / double(clip->sample_rate);
    }
    return length;
}

double timeline_asset_duration(int32_t duration_mode, double fixed_duration, double clips_end) {
    if (duration_mode == 1) return fixed_duration > 0.0 ? fixed_duration : clips_end;  // FixedLength
    // BasedOnClips: Unity's TimelineAsset.duration is the clips' end one DiscreteTime tick (1e-12 s) before it, so
    // that the last clip is still evaluated at the end, in Timeline's own arithmetic: the end rounded to ticks
    // (DiscreteTime.DoubleToDiscreteTime, time / 1e-12 + 0.5 truncated), one tick off, times 1e-12 (ToDouble).
    // A 59/60 s clip (float) ends at 0.983333349227, not 0.9833333492269 (tests/conformance timeline-chain-odd).
    if (clips_end <= 0.0) return 0.0;
    const double ticks = clips_end / 1e-12 + 0.5;
    if (!(ticks < 9.2233720368547758e18)) return clips_end;
    return double(int64_t(ticks) - 1) * 1e-12;
}

namespace {

// A new graph for the director (Play() with none, RebuildGraph): a new version, so handles to the old one go invalid,
// and a root playable that plays at speed 1.
void new_graph(PlayableDirector* pd) {
    if (++g_graph_version == 0) ++g_graph_version;  // zero means no graph yet
    pd->graph_version = g_graph_version;
    pd->root_speed = 1.0;
    pd->root_previous_time = pd->time;
    pd->root_paused = false;
    pd->root_done = false;
    pd->root_done_cleared = false;
    pd->graph_active = true;
}

// The outgoing graph's end (Stop, RebuildGraph or the director's destruction). First, the pose the last evaluation
// set and the animation update hasn't applied yet reaches the Animators: Unity's graph writes its animation output in
// the evaluation itself, so wrap mode None's last evaluation at the end shows the end pose before the director stops,
// whatever the frame rate. Then, as Unity's ActivationMixerPlayable.OnPlayableDestroy does, each ActivationTrack's
// post-playback state (Active, Inactive, Revert; LeaveAsIs does nothing), then its AnimationTracks let go of their
// Animators (anim::release_timeline). Targets being destroyed or in a scene being unloaded are left alone. False when
// the director went away during the callbacks.
bool release_graph(PlayableDirector* pd, bool defer_activation = false, bool from_destroy = false) {
    const int32_t pd_id = pd->instance_id;
    stop_audio_tracks(pd);
    if (pd->graph_version != 0) bindings::playables_release_graph({intptr_t(pd->instance_id), pd->graph_version});
    {
        std::vector<int32_t> animators;
        for (const auto& tr : pd->animation_tracks)
            if (tr.animator_id) animators.push_back(tr.animator_id);
        for (int32_t aid : animators) {
            auto* a = fast_object_cast<Animator>(find_object(aid));
            if (a && anim::timeline_director(a) == pd_id && a->game_object &&
                !g_unloading_scenes.count(a->game_object->scene_handle))
                anim::apply_timeline_now(a);
            if (live_director(pd_id) != pd) return false;
        }
    }
    // A snapshot: SetActive callbacks may rebuild or clear the tracks (playableAsset = null, Evaluate).
    std::vector<PlayableDirector::ActivationTrackState> tracks = pd->activation_tracks;
    for (auto& tr : pd->activation_tracks) tr.captured_initial = false;
    if (defer_activation) {
        for (auto& tr : tracks) {
            if (tr.target_id && tr.post_playback_state != 3) {
                g_pending_post_playback.push_back(
                    {pd_id, pd->post_playback_epoch, ++g_post_playback_seq, from_destroy, std::move(tr)});
            }
        }
    } else {
        const uint64_t epoch = pd->post_playback_epoch;
        for (const auto& tr : tracks) {
            GameObject* target = live_game_object(tr.target_id);
            if (!target || target->destroying || g_unloading_scenes.count(target->scene_handle)) continue;
            if (tr.post_playback_state == 0) set_active(target, true);
            else if (tr.post_playback_state == 1) set_active(target, false);
            else if (tr.post_playback_state == 2 && tr.captured_initial) set_active(target, tr.initial_active);
            if (live_director(pd_id) != pd || pd->post_playback_epoch != epoch) return false;
        }
    }
    release_animation_tracks(pd);
    return live_director(pd_id) == pd;
}

}  // namespace

void director_play(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    flush_director_post_playback_for(pd_id);
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    ensure_director_parsed(pd);
    // Play() makes the graph when there is none; one that exists (paused, or from RebuildGraph) is kept, with its
    // root speed. Flush any ClearGenericBinding deferred from an earlier graph before starting a fresh one.
    if (!pd->graph_active) {
        if (pd->bindings_stale_on_stop) {
            director_rebind_outputs(pd);
            pd = live_director(pd_id);
            if (!pd || pd->destroying) return;
        }
        new_graph(pd);
    } else {
        stop_audio_tracks(pd);
        bindings::playables_stop_graph_audio(director_graph(pd));
    }
    pd->play_state = 1;
    pd->started_initial = true;
    pd->resume_on_enable = false;
    // The next directors' pass holds its start time, as Unity's first update of a played graph: the pass of this frame
    // when it is played before it (Awake, Start, Update), the next frame's when it is played during it (another
    // director's stopped event: tests/conformance timeline-chain) or after it.
    pd->hold_pass = g_director_pass + 1;
    pd->time = pd->initial_time;
    pd->root_previous_time = pd->initial_time;
    pd->root_done = false;
    pd->root_done_cleared = false;
    pd->time_dirty = false;
    pd->audio_seek_dirty = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    for (auto& tr : pd->activation_tracks) tr.captured_initial = false;
    send_director_event(pd, "SendOnPlayableDirectorPlay", "played");
    pd = live_director(pd_id);
    if (!pd || pd->destroying || pd->play_state != 1) return;
    // Unity applies the played graph in that first pass (update_directors), after the scripts' Update and the Start of
    // scripts enabled with it, not inside Play(): what an activation track turns on wakes there. A Manual director has
    // no update pass and is applied at once.
    if (pd->update_mode == 3) evaluate_director_interval(pd, -1.0, pd->time);
    else pd->eval_pending = true;
}

void director_stop(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    const bool was_active = pd->graph_active || pd->play_state != 0;
    pd->play_state = 0;
    pd->graph_active = false;
    pd->resume_on_enable = false;
    pd->time = 0.0;
    pd->root_previous_time = 0.0;
    pd->root_done = false;
    pd->root_done_cleared = false;
    pd->time_dirty = false;
    pd->audio_seek_dirty = false;
    pd->eval_pending = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
    if (!was_active) {
        if (pd->bindings_stale_on_stop) director_rebind_outputs(pd);
        return;
    }
    pd->post_playback_epoch++;
    if (!release_graph(pd, /*defer_activation=*/true)) return;
    pd = live_director(pd_id);
    if (pd && !pd->destroying && pd->bindings_stale_on_stop) {
        director_rebind_outputs(pd);
        pd = live_director(pd_id);
    }
    if (pd && !pd->destroying) send_director_event(pd, "SendOnPlayableDirectorStop", "stopped");
}

void director_pause(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->play_state == 0) return;
    pd->play_state = 0;
    pd->resume_on_enable = false;
    pd->eval_done = false;
    pd->play_epoch++;
    pause_audio_tracks(pd);
    send_director_event(pd, "SendOnPlayableDirectorPause", "paused");
}

// Resume continues a paused graph. A stopped director has none and Resume doesn't make one (Play does), so the old
// graph's handles stay invalid.
void director_resume(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->play_state == 1 || !pd->graph_active) return;
    ensure_director_parsed(pd);
    pd->play_state = 1;
    pd->resume_on_enable = false;
    pd->eval_done = false;
    pd->play_epoch++;
    resume_audio_tracks(pd);
    send_director_event(pd, "SendOnPlayableDirectorPlay", "played");
}

void director_set_time(PlayableDirector* pd, double value) {
    if (!pd || pd->destroying) return;
    pd->root_previous_time = pd->time;
    pd->time = value;
    pd->root_done_cleared = false;
    pd->time_dirty = true;
    pd->audio_seek_dirty = true;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
}

void director_set_root_time(PlayableDirector* pd, double value) {
    if (!pd || pd->destroying) return;
    pd->root_previous_time = pd->time;
    pd->time = value;
    pd->root_done_cleared = false;
    pd->time_dirty = false;
    pd->audio_seek_dirty = true;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
}

void director_set_wrap_mode(PlayableDirector* pd, int32_t mode) {
    if (!pd || pd->destroying || pd->wrap_mode == mode) return;
    pd->wrap_mode = mode;
    pd->play_epoch++;
    if (mode != 2) {
        pd->eval_done = false;
        pd->end_evaluated = false;
    }
}

void director_evaluate(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    // Unity's Evaluate() on a stopped director with a playableAsset creates a valid paused graph so
    // playableGraph.IsValid() is true and later Stop()/SetActive(false)/Destroy() release it cleanly.
    if (!pd->graph_active && pd->playable_asset()) {
        if (pd->bindings_stale_on_stop) {
            director_rebind_outputs(pd);
            pd = live_director(pd_id);
            if (!pd || pd->destroying) return;
        }
        new_graph(pd);
    }
    pd->time_dirty = false;
    pd->eval_pending = false;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    const uint64_t epoch_before = pd->play_epoch;
    evaluate_director_interval(pd, -1.0, pd->time, true);
    pd = live_director(pd_id);
    if (!pd || pd->destroying || pd->play_epoch != epoch_before) return;
    if (pd->play_state == 0) {
        // The synchronous pose is already written to the scene; release AnimationTrack locks while paused/stopped
        // so bound external Animators with controllers resume on PreLateUpdate rather than staying frozen.
        release_animation_tracks(pd);
        pd = live_director(pd_id);
        if (!pd || pd->destroying) return;
    }
    if (pd->play_state == 1 && pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
        if (pd->has_activation_track || !pd->activation_tracks.empty()) {
            pd->eval_done = true;
            pd->end_evaluated = false;
        } else {
            pd->eval_done = false;
            pd->end_evaluated = true;
        }
    } else {
        pd->eval_done = false;
        pd->end_evaluated = false;
    }
}

void director_advance_impl(PlayableDirector* pd, double dt, std::vector<AutoStopEntry>* defer_stop) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    const bool has_act = pd->has_activation_track || !pd->activation_tracks.empty();
    auto stop_or_defer = [&](PlayableDirector* p) {
        if (defer_stop) defer_stop->push_back({p->instance_id, p->play_epoch});
        else director_stop(p);
    };

    // PlayableDirector.time = v without an intervening Evaluate(): the next update evaluates at pd->time with dt = 0
    // (unclamped/unwrapped), consuming time_dirty (tests/conformance timeline-end-eval-mid-seek, -no-eval).
    if (pd->time_dirty) {
        pd->time_dirty = false;
        pd->eval_done = false;
        pd->end_evaluated = false;
        const uint64_t epoch_before = pd->play_epoch;
        evaluate_director_interval(pd, -1.0, pd->time);
        pd = live_director(pd_id);
        if (!pd || pd->destroying || pd->play_state != 1 || pd->play_epoch != epoch_before) return;
        if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
            if (has_act) stop_or_defer(pd);
            else pd->end_evaluated = true;
        }
        return;
    }

    const double delta = dt * (pd->root_paused ? 0.0 : pd->root_speed);

    // DirectorWrapMode.None without an ActivationTrack: a timeline that already evaluated at >= duration on its
    // previous update (or via Evaluate()) stops on this update unless moving backward (tests/conformance
    // timeline-chain, timeline-end-eval-none-no-act).
    if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->end_evaluated && pd->time >= pd->duration && delta >= 0.0) {
        if (pd->play_state == 1) stop_or_defer(pd);
        return;
    }

    const double prev = pd->time;
    pd->root_previous_time = prev;
    pd->root_done_cleared = false;
    pd->time += delta;
    const double dur = pd->duration;
    if (dur > 0.0 && pd->wrap_mode == 1) {  // Loop, both ways
        pd->eval_done = false;
        pd->end_evaluated = false;
        if (pd->time >= dur || (delta < 0.0 && pd->time < 0.0)) {
            pd->time = std::fmod(pd->time, dur);
            if (pd->time < 0.0) pd->time += dur;
            pd->audio_seek_dirty = true;
        }
        evaluate_director_interval(pd, prev, pd->time);
        return;
    }
    if (delta < 0.0 && pd->time < 0.0) pd->time = 0.0;  // Hold and None: a negative speed stops at the start
    // Hold on a 0-duration timeline (e.g. sole 0-length m_InfiniteClip) clamps time to 0 (timeline-zero-length-clip-infinite-sole).
    if (dur <= 0.0 && pd->wrap_mode == 0 && pd->time > 0.0) pd->time = 0.0;
    if (dur > 0.0 && pd->time >= dur) {
        pd->time = dur;  // Hold stays there; None evaluates at dur (below) and stops now (with ActivationTrack) or next update
        if (pd->wrap_mode != 2) {
            pd->eval_done = false;
            pd->end_evaluated = false;
        }
        const uint64_t epoch_before = pd->play_epoch;
        evaluate_director_interval(pd, prev, pd->time);
        pd = live_director(pd_id);
        if (!pd || pd->destroying || pd->play_state != 1 || pd->play_epoch != epoch_before) return;
        if (pd->wrap_mode == 2) {
            // Unity stops a None timeline with an ActivationTrack (any: bound or not, muted ones aside) on the update
            // it reaches its end, sending stopped before LateUpdate (tests/conformance timeline-chain-activation,
            // timeline-end-eval-none).
            if (has_act) stop_or_defer(pd);
            else {
                pd->eval_done = false;
                pd->end_evaluated = true;
            }
        }
        return;
    }
    pd->eval_done = false;
    pd->end_evaluated = false;
    evaluate_director_interval(pd, prev, pd->time);
}

void director_advance(PlayableDirector* pd, double dt) {
    if (!pd || pd->destroying) return;
    pd->play_epoch++;
    director_advance_impl(pd, dt, nullptr);
}

double director_duration(PlayableDirector* pd) {
    if (!pd) return 0.0;
    ensure_director_parsed(pd);
    return pd->duration;
}

// RebuildGraph destroys the graph there is (its post-playback runs) and makes a new one, also before the first Play;
// playback stays as it was (a stopped director stays stopped, with a valid graph).
void director_rebuild_graph(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    flush_director_post_playback_for(pd_id);
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    if (pd->graph_active && !release_graph(pd)) return;
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    pd->tracks_parsed = false;
    pd->bindings_stale_on_stop = false;
    new_graph(pd);
}

void director_set_generic_binding(PlayableDirector* pd, Object* key, Object* value) {
    if (!pd || !key) return;
    const int32_t key_id = key->instance_id;
    const int32_t value_id = value ? value->instance_id : 0;
    bool updated = false;
    for (auto& b : pd->scene_bindings) {
        if (b.key_id == key_id) {
            b.value_id = value_id;
            updated = true;
            break;
        }
    }
    if (!updated) pd->scene_bindings.push_back({key_id, value_id});
    if (pd->tracks_parsed) apply_surgical_track_binding(pd, key_id, value);
}

void director_clear_generic_binding(PlayableDirector* pd, Object* key) {
    if (!pd || !key) return;
    const int32_t key_id = key->instance_id;
    auto& bs = pd->scene_bindings;
    bs.erase(std::remove_if(bs.begin(), bs.end(), [&](const auto& b) { return b.key_id == key_id; }), bs.end());
    if (!pd->tracks_parsed) return;
    if (pd->graph_active) {
        // Unity's ClearGenericBinding removes the scene binding entry without detaching a live
        // running PlayableGraph output until Stop / RebuildGraph / RebindPlayableGraphOutputs
        // (tests/conformance timeline-rebind-handoff-surgical).
        pd->bindings_stale_on_stop = true;
        return;
    }
    apply_surgical_track_binding(pd, key_id, nullptr);
}

void director_rebind_outputs(PlayableDirector* pd) {
    if (!pd || !pd->tracks_parsed) return;
    pd->bindings_stale_on_stop = false;
    const int32_t pd_id = pd->instance_id;
    std::vector<int32_t> keys;
    keys.reserve(pd->animation_tracks.size() + pd->activation_tracks.size() + pd->audio_tracks.size());
    for (const auto& tr : pd->animation_tracks)
        if (tr.track_id) keys.push_back(tr.track_id);
    for (const auto& tr : pd->activation_tracks)
        if (tr.track_id) keys.push_back(tr.track_id);
    for (const auto& tr : pd->audio_tracks)
        if (tr.track_id) keys.push_back(tr.track_id);
    for (int32_t key_id : keys) {
        Object* val = nullptr;
        for (const auto& b : pd->scene_bindings) {
            if (b.key_id != key_id) continue;
            Object* o = b.value_id ? find_object(b.value_id) : nullptr;
            if (o && !o->destroying) val = o;
            break;
        }
        apply_surgical_track_binding(pd, key_id, val);
        if (live_director(pd_id) != pd) return;
    }
}

void director_destroyed(PlayableDirector* pd) {
    if (!pd || pd->destroyed) return;
    const int32_t pd_id = pd->instance_id;
    flush_director_post_playback_for(pd_id, /*allow_destroying=*/true);
    pd = live_director(pd_id);
    if (!pd || pd->destroyed) return;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    if (!pd->graph_active) return;
    pd->graph_active = false;
    pd->play_state = 0;
    pd->resume_on_enable = false;
    pd->time = 0.0;
    pd->root_previous_time = 0.0;
    pd->root_done = false;
    pd->root_done_cleared = false;
    pd->time_dirty = false;
    pd->audio_seek_dirty = false;
    pd->eval_pending = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    if (!release_graph(pd, /*defer_activation=*/true, /*from_destroy=*/true)) return;
    pd = live_director(pd_id);
    if (pd && !pd->destroyed) send_director_event(pd, "SendOnPlayableDirectorStop", "stopped");
}

void director_deactivate(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->destroyed) return;
    const int32_t pd_id = pd->instance_id;
    const bool was_active = pd->play_state != 0 || pd->graph_active;
    pd->play_state = 0;
    pd->graph_active = false;
    pd->started_initial = false;
    pd->resume_on_enable = false;
    pd->time_dirty = false;
    pd->audio_seek_dirty = false;
    pd->eval_pending = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    if (was_active) {
        pd->play_epoch++;
        pd->post_playback_epoch++;
        if (!release_graph(pd, /*defer_activation=*/true)) return;
        pd = live_director(pd_id);
    }
    if (pd && !pd->destroying && pd->bindings_stale_on_stop) director_rebind_outputs(pd);
}

void director_set_enabled(PlayableDirector* pd, bool enabled) {
    if (!pd || pd->destroying || pd->destroyed) return;
    if (!enabled) {
        if (pd->play_state == 1) {
            // Unity's director.enabled = false pauses the graph without destroying it or running ActivationTrack
            // post-playback, while releasing AnimationTrack ownership so bound Animators resume their controller.
            pd->resume_on_enable = true;
            pd->play_state = 0;
            pd->eval_done = false;
            pd->play_epoch++;
            pause_audio_tracks(pd);
            release_animation_tracks(pd);
        }
        return;
    }
    if (!pd->game_object || !active_in_hierarchy(pd->game_object)) return;
    if (pd->resume_on_enable && pd->graph_active) {
        pd->resume_on_enable = false;
        director_resume(pd);
    } else if (!pd->started_initial && pd->initial_state == 1 && pd->play_state == 0) {
        pd->started_initial = true;
        director_play(pd);
    }
}

PlayableGraphHandle director_graph(const PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->destroyed || !pd->graph_active) return {};
    return {intptr_t(pd->instance_id), pd->graph_version};
}

PlayableDirector* director_of_graph(const PlayableGraphHandle& g) {
    if (!g.handle) return nullptr;
    PlayableDirector* pd = live_director(int32_t(g.handle));
    if (!pd || pd->destroying || !pd->graph_active || pd->graph_version != g.version) return nullptr;
    return pd;
}

}  // namespace radical::player
