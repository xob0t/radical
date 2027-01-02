// AudioSource, AudioSettings and Radical.Audio icalls: thin adapters over the mixer (runtime/audio).
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "audio/audio.h"
#include "audio/clip.h"
#include "bindings/direct.h"
#include "core/animation_curve.h"
#include "core/log.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical {

namespace {

using audio::AudioSourceComponent;

AudioSourceComponent* source_of(intptr_t self) { return object_cast<AudioSourceComponent>(self); }

Component* make_audio_source() {
    auto* s = new AudioSourceComponent();
    audio::note_awake(s);  // AddComponent: plays on awake once active, unless playOnAwake is turned off first
    return s;
}

Component* clone_audio_source(const Component* src_c) {
    auto* dst = new AudioSourceComponent();
    if (auto* src = fast_object_cast<AudioSourceComponent>(src_c)) {
        dst->enabled = src->enabled;
        dst->source.volume = src->source.volume;
        dst->source.pitch = src->source.pitch;
        dst->source.pan = src->source.pan;
        dst->source.mute = src->source.mute;
        dst->bypass_effects = src->bypass_effects;
        dst->bypass_listener_effects = src->bypass_listener_effects;
        dst->bypass_reverb_zones = src->bypass_reverb_zones;
        dst->source.loop = src->source.loop;
        dst->source.ignore_listener_pause = src->source.ignore_listener_pause;
        dst->source.priority = src->source.priority;
        dst->source.bus_id = src->source.bus_id;
        dst->source.bus_input_scale = src->source.bus_input_scale;
        dst->source.start_frame = src->source.start_frame;
        dst->clip = src->clip;
        dst->clip_resolved = (src->clip == nullptr);
        dst->spatial = src->spatial;
        dst->spatial.velocity_mode = 0;  // Unity clones reset this runtime-only setting to Auto.
        dst->play_on_awake = src->play_on_awake;
        dst->output_group_id = src->output_group_id;  // routed at its first Play (audio::route_source)
    }
    audio::note_awake(dst);  // Instantiate
    return dst;
}

Component* clone_source_filter(const Component* c) {
    const auto* src = static_cast<const audio::SourceFilter*>(c);
    auto* dst = new audio::SourceFilter(src->class_id);
    dst->enabled = src->enabled;
    dst->cutoff = src->cutoff;
    dst->resonance = src->resonance;
    dst->distortion = src->distortion;
    return dst;
}

const bool g_registered = [] {
    player::register_component_maker("UnityEngine.AudioSource", make_audio_source, clone_audio_source);
    player::register_component_maker("UnityEngine.AudioListener",
        []() -> Component* { return new Behaviour(ClassID::AudioListener); });
    player::register_component_maker("UnityEngine.AudioReverbZone",
        []() -> Component* { return new audio::AudioReverbZone(); },
        [](const Component* c) -> Component* {
            auto* dst = new audio::AudioReverbZone();
            dst->enabled = static_cast<const audio::AudioReverbZone*>(c)->enabled;
            dst->settings = static_cast<const audio::AudioReverbZone*>(c)->settings;
            return dst;
        });
    auto added = [](Component* c) { audio::refresh_filters(c->game_object); };
    player::register_component_maker("UnityEngine.AudioLowPassFilter",
        []() -> Component* { return new audio::SourceFilter(ClassID::AudioLowPassFilter); }, clone_source_filter, added);
    player::register_component_maker("UnityEngine.AudioHighPassFilter",
        []() -> Component* { return new audio::SourceFilter(ClassID::AudioHighPassFilter); }, clone_source_filter, added);
    player::register_component_maker("UnityEngine.AudioDistortionFilter",
        []() -> Component* { return new audio::SourceFilter(ClassID::AudioDistortionFilter); }, clone_source_filter, added);
    return true;
}();

// Play events go to the log: the first 32, or all with RADICAL_AUDIO_LOG=1.
void note_play(const char* what, AudioSourceComponent* s, const AudioClip* clip, double arg) {
    static const bool all = [] {
        const char* v = std::getenv("RADICAL_AUDIO_LOG");
        return v && *v == '1';
    }();
    static LogOnceLimit limit;
    if (!all) {
        const uint32_t n = log_once_take(limit, 32);
        if (n >= 32) return;
        if (n == 31) RLOG("audio", "(further play events not logged; RADICAL_AUDIO_LOG=1 logs all)");
    }
    audio::Mixer* m = audio::mixer();
    RLOG("audio", "%s '%s' on source %d (%g, loop %d, volume %.3g, pan %.3g) at dspTime %.6f", what,
         clip ? clip->name.c_str() : "(no clip)", s->instance_id, arg, int(s->source.loop), double(s->source.volume),
         double(s->source.pan), m ? m->dsp_time() : 0.0);
}

}  // namespace

RADICAL_ICALL("UnityEngine.AudioSource::get_bypassEffects_Injected(System.IntPtr)", bool, source_get_bypass,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s && s->bypass_effects;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_bypassEffects_Injected(System.IntPtr,System.Boolean)", void, source_set_bypass,
              (intptr_t self, bool bypass)) {
    auto* s = source_of(self);
    if (!s || s->bypass_effects == bypass) return;
    s->bypass_effects = bypass;
    audio::refresh_filters(s->game_object);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_bypassListenerEffects_Injected(System.IntPtr)", bool,
              get_listener_bypass, (intptr_t self)) {
    auto* s = source_of(self);
    return s && s->bypass_listener_effects;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_bypassListenerEffects_Injected(System.IntPtr,System.Boolean)", void,
              set_listener_bypass, (intptr_t self, bool value)) {
    auto* s = source_of(self);
    if (!s) return;
    s->bypass_listener_effects = value;
}

RADICAL_DIRECT_PROP("UnityEngine.AudioSource", bypassListenerEffects, bool, "System.Boolean", get_listener_bypass,
                    set_listener_bypass)

RADICAL_ICALL("UnityEngine.AudioSource::get_bypassReverbZones_Injected(System.IntPtr)", bool,
              get_zone_bypass, (intptr_t self)) {
    auto* s = source_of(self);
    return s && s->bypass_reverb_zones;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_bypassReverbZones_Injected(System.IntPtr,System.Boolean)", void,
              set_zone_bypass, (intptr_t self, bool value)) {
    auto* s = source_of(self);
    if (!s) return;
    if (s->bypass_reverb_zones == value) return;
    s->bypass_reverb_zones = value;
    audio::route_source(s);
}

RADICAL_DIRECT_PROP("UnityEngine.AudioSource", bypassReverbZones, bool, "System.Boolean", get_zone_bypass,
                    set_zone_bypass)

RADICAL_ICALL("UnityEngine.AudioSource::get_reverbZoneMix_Injected(System.IntPtr)", float,
              get_zone_mix, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.zone_mix : 0;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_reverbZoneMix_Injected(System.IntPtr,System.Single)", void,
              set_zone_mix, (intptr_t self, float value)) {
    auto* s = source_of(self);
    if (!s) return;
    s->spatial.zone_mix = std::isfinite(value) ? std::clamp(value, 0.f, 1.1f) : 0;
    s->spatial.zone_curve.reset();
    audio::route_source(s);
}

RADICAL_DIRECT_PROP("UnityEngine.AudioSource", reverbZoneMix, float, "System.Single", get_zone_mix, set_zone_mix)

RADICAL_ICALL("UnityEngine.AudioReverbZone::get_minDistance_Injected(System.IntPtr)", float,
              get_zone_min, (intptr_t self)) {
    auto* s = object_cast<audio::AudioReverbZone>(self);
    return s ? s->settings.min_distance : 0;
}

RADICAL_ICALL("UnityEngine.AudioReverbZone::set_minDistance_Injected(System.IntPtr,System.Single)", void,
              set_zone_min, (intptr_t self, float value)) {
    auto* s = object_cast<audio::AudioReverbZone>(self);
    if (!s) return;
    s->settings.min_distance = std::max(0.f, value);
    s->settings.max_distance = std::max(s->settings.min_distance, s->settings.max_distance);
}

RADICAL_DIRECT_PROP("UnityEngine.AudioReverbZone", minDistance, float, "System.Single", get_zone_min, set_zone_min)

RADICAL_ICALL("UnityEngine.AudioReverbZone::get_maxDistance_Injected(System.IntPtr)", float,
              get_zone_max, (intptr_t self)) {
    auto* s = object_cast<audio::AudioReverbZone>(self);
    return s ? s->settings.max_distance : 0;
}

RADICAL_ICALL("UnityEngine.AudioReverbZone::set_maxDistance_Injected(System.IntPtr,System.Single)", void,
              set_zone_max, (intptr_t self, float value)) {
    auto* s = object_cast<audio::AudioReverbZone>(self);
    if (!s) return;
    s->settings.max_distance = std::max(s->settings.min_distance, value);
}

RADICAL_DIRECT_PROP("UnityEngine.AudioReverbZone", maxDistance, float, "System.Single", get_zone_max, set_zone_max)

RADICAL_ICALL("UnityEngine.AudioDistortionFilter::get_distortionLevel_Injected(System.IntPtr)", float, distortion_get,
              (intptr_t self)) {
    auto* f = object_cast<audio::SourceFilter>(self);
    return f ? f->distortion : 0;
}

RADICAL_ICALL("UnityEngine.AudioDistortionFilter::set_distortionLevel_Injected(System.IntPtr,System.Single)", void,
              distortion_set, (intptr_t self, float level)) {
    if (auto* f = object_cast<audio::SourceFilter>(self)) f->set_distortion(level);
}

RADICAL_ICALL("UnityEngine.AudioLowPassFilter::get_cutoffFrequency_Injected(System.IntPtr)", float, low_get_cutoff,
              (intptr_t self)) {
    auto* f = object_cast<audio::SourceFilter>(self);
    return f ? f->cutoff : 0;
}

RADICAL_ICALL("UnityEngine.AudioLowPassFilter::set_cutoffFrequency_Injected(System.IntPtr,System.Single)", void,
              low_set_cutoff, (intptr_t self, float hz)) {
    if (auto* f = object_cast<audio::SourceFilter>(self)) f->set_cutoff(hz);
}

RADICAL_ICALL("UnityEngine.AudioHighPassFilter::get_cutoffFrequency_Injected(System.IntPtr)", float, high_get_cutoff,
              (intptr_t self)) {
    return low_get_cutoff(self);
}

RADICAL_ICALL("UnityEngine.AudioHighPassFilter::set_cutoffFrequency_Injected(System.IntPtr,System.Single)", void,
              high_set_cutoff, (intptr_t self, float hz)) {
    low_set_cutoff(self, hz);
}

// Unity ignores Play / PlayDelayed / PlayScheduled / PlayOneShot on a disabled AudioSource or an
// inactive GameObject. Standalone synthetic unit-test sources without a GameObject remain playable when enabled.
bool source_can_play(const AudioSourceComponent* s) {
    if (!s || !s->enabled) return false;
    if (s->game_object && !s->game_object->active_in_hierarchy()) return false;
    return true;
}

// Play() and the obsolete Play(ulong delay): delay in samples at 44.1 kHz.
RADICAL_ICALL("UnityEngine.AudioSource::PlayHelper_Injected(System.IntPtr,System.UInt64)", void, audio_source_play_helper,
              (intptr_t self, uint64_t delay)) {
    audio::MainCall timed(true);
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!source_can_play(s) || !m) return;
    note_play("Play", s, s->clip, double(delay));
    s->awake_touched = true;
    audio::route_source(s);
    audio::source_clip(s);  // the clip's data, read at its first Play (audio::set_source_clip)
    if (delay == 0) m->play(s->source);
    else m->play(s->source, audio::Mixer::When::AfterSeconds, double(delay) / 44100.0);
}

// PlayScheduled(time) passes the DSP time (>= 0); PlayDelayed(d) passes -d.
RADICAL_ICALL("UnityEngine.AudioSource::Play_Injected(System.IntPtr,System.Double)", void, audio_source_play,
              (intptr_t self, double delay)) {
    audio::MainCall timed(true);
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!source_can_play(s) || !m) return;
    note_play(delay > 0 ? "PlayScheduled" : delay < 0 ? "PlayDelayed" : "Play", s, s->clip, delay);
    s->awake_touched = true;
    audio::route_source(s);
    audio::source_clip(s);
    if (delay > 0) m->play(s->source, audio::Mixer::When::AtDsp, delay);
    else if (delay < 0) m->play(s->source, audio::Mixer::When::AfterSeconds, -delay);
    else m->play(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::PlayOneShotHelper_Injected(System.IntPtr,System.IntPtr,System.Single)", void,
              audio_source_play_one_shot, (intptr_t self, intptr_t clip, float volume_scale)) {
    audio::MainCall timed(true);
    auto* s = source_of(self);
    auto* c = object_cast<AudioClip>(clip);
    audio::Mixer* m = audio::mixer();
    if (!source_can_play(s) || !c || !m) return;
    volume_scale = std::isfinite(volume_scale) ? std::max(0.0f, volume_scale) : 0.0f;
    note_play("PlayOneShot", s, c, volume_scale);
    audio::route_source(s);
    m->play_one_shot(s->source, audio::clip_audio(c), volume_scale);
}

RADICAL_ICALL("UnityEngine.AudioSource::Stop_Injected(System.IntPtr,System.Boolean)", void, audio_source_stop,
              (intptr_t self, bool stop_one_shots)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    s->awake_touched = true;
    m->stop(s->source, stop_one_shots);
}

RADICAL_ICALL("UnityEngine.AudioSource::Pause_Injected(System.IntPtr)", void, audio_source_pause, (intptr_t self)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    m->pause(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::UnPause_Injected(System.IntPtr)", void, audio_source_unpause, (intptr_t self)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    m->unpause(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_isPlaying_Injected(System.IntPtr)", bool, audio_source_is_playing,
              (intptr_t self)) {
    auto* s = source_of(self);
    if (!s || !audio::started()) return false;
    audio::Mixer* m = audio::mixer();
    return m && m->is_playing(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_loop_Injected(System.IntPtr,System.Boolean)", void, audio_source_set_loop,
              (intptr_t self, bool loop)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    m->set_loop(s->source, loop);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_loop_Injected(System.IntPtr)", bool, audio_source_get_loop, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.loop : false;
}

RADICAL_ICALL("UnityEngine.AudioSource::get_mute_Injected(System.IntPtr)", bool, audio_source_get_mute, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.mute : false;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_mute_Injected(System.IntPtr,System.Boolean)", void, audio_source_set_mute,
              (intptr_t self, bool mute)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s) return;
    s->source.mute = mute;
    if (!mute && s->source.volume > 0.0f && s->spatial_deferred) audio::sync_source_spatial(s);
    if (audio::Mixer* m = audio::mixer()) m->update_params(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_volume_Injected(System.IntPtr)", float, audio_source_get_volume,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.volume : 1.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::get_ignoreListenerPause_Injected(System.IntPtr)", bool,
              audio_source_get_ignore_listener_pause, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.ignore_listener_pause : false;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_ignoreListenerPause_Injected(System.IntPtr,System.Boolean)", void,
              audio_source_set_ignore_listener_pause, (intptr_t self, bool ignore)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s) return;
    s->source.ignore_listener_pause = ignore;
    if (audio::Mixer* m = audio::mixer()) m->update_params(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_priority_Injected(System.IntPtr)", int32_t, audio_source_get_priority,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.priority : 0;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_priority_Injected(System.IntPtr,System.Int32)", void,
              audio_source_set_priority, (intptr_t self, int32_t priority)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s) return;
    s->source.priority = std::clamp<int32_t>(priority, 0, 256);
    if (audio::Mixer* m = audio::mixer()) m->update_params(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_volume_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_volume, (intptr_t self, float volume)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    s->source.volume = std::isnan(volume) ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
    if (!s->source.mute && s->source.volume > 0.0f && s->spatial_deferred) audio::sync_source_spatial(s);
    m->update_params(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_panStereo_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_pan_stereo, (intptr_t self, float pan)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    s->source.pan = std::isnan(pan) ? 0.0f : std::clamp(pan, -1.0f, 1.0f);
    m->update_params(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_panStereo_Injected(System.IntPtr)", float, audio_source_get_pan_stereo,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.pan : 0.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_spread_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_spread, (intptr_t self, float v)) {
    if (auto* s = source_of(self)) {
        s->spatial.spread = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 360.0f);
        s->spatial.spread_curve.reset();
    }
}

RADICAL_ICALL("UnityEngine.AudioSource::get_spread_Injected(System.IntPtr)", float, audio_source_get_spread,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.spread : 0.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::GetPitch_Injected(System.IntPtr)", float, audio_source_get_pitch,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->source.pitch : 1.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::SetPitch_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_pitch, (intptr_t self, float pitch)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s || !std::isfinite(pitch)) return;
    s->source.pitch = std::clamp(pitch, -3.0f, 3.0f);
    if (s->source.pitch < 0.0f) {
        RWARN_ONCE("audio", "AudioSource.pitch < 0 (reverse playback) is not supported; treating as silent pause (logged once)");
    }
    if (audio::Mixer* m = audio::mixer()) m->update_params(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::SetScheduledStartTime_Injected(System.IntPtr,System.Double)", void,
              audio_source_set_scheduled_start_time, (intptr_t self, double time)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m || !std::isfinite(time)) return;
    m->set_scheduled_start(s->source, time);
}

RADICAL_ICALL("UnityEngine.AudioSource::SetScheduledEndTime_Injected(System.IntPtr,System.Double)", void,
              audio_source_set_scheduled_end_time, (intptr_t self, double time)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m || !std::isfinite(time)) return;
    m->set_scheduled_end(s->source, time);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_time_Injected(System.IntPtr)", float, audio_source_get_time,
              (intptr_t self)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return 0.0f;
    const std::shared_ptr<const audio::ClipAudio>& clip = audio::source_clip(s);
    if (!clip || clip->rate() <= 0) return 0.0f;
    int64_t frame = m->position(s->source);
    if (frame <= 0) return 0.0f;
    // Mixer::set_position leaves seeks on deferred clips unclamped until open; bound known-length clips
    // to [0, length - 1] to match ready clips while leaving unknown-length streams (length == 0) intact.
    const int64_t len = clip->length();
    if (len > 0 && frame >= len) frame = len - 1;
    return float(double(frame) / double(clip->rate()));
}

// AudioSource.time: seconds into the clip.
RADICAL_ICALL("UnityEngine.AudioSource::set_time_Injected(System.IntPtr,System.Single)", void, audio_source_set_time,
              (intptr_t self, float seconds)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m || !std::isfinite(seconds) || seconds < 0.0f) return;
    const std::shared_ptr<const audio::ClipAudio>& clip = audio::source_clip(s);
    if (!clip) return;
    int64_t frame = 0;
    if (audio::seconds_to_sample(seconds, clip->rate(), frame)) m->set_position(s->source, frame);
}

// AudioSource.timeSamples: the position in the clip's sample frames, as time is in seconds. Rubinite's FMOD
// replacement starts every voice at a sample offset with it (a region's start, a loop's resume point).
RADICAL_ICALL("UnityEngine.AudioSource::set_timeSamples_Injected(System.IntPtr,System.Int32)", void,
              audio_source_set_time_samples, (intptr_t self, int32_t samples)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m || samples < 0) return;
    if (!audio::source_clip(s)) return;
    m->set_position(s->source, int64_t(samples));
}

RADICAL_ICALL("UnityEngine.AudioSource::get_timeSamples_Injected(System.IntPtr)", int32_t,
              audio_source_get_time_samples, (intptr_t self)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m || !audio::source_clip(s)) return 0;
    const int64_t frame = m->position(s->source);
    return frame < 0 ? 0 : frame > INT32_MAX ? INT32_MAX : int32_t(frame);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_spatialBlend_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_spatial_blend, (intptr_t self, float v)) {
    if (auto* s = source_of(self)) {
        s->spatial.blend = std::isnan(v) ? 0.0f : std::clamp(v, 0.0f, 1.0f);
        s->spatial.blend_curve.reset();
    }
}

RADICAL_ICALL("UnityEngine.AudioSource::get_spatialBlend_Injected(System.IntPtr)", float, audio_source_get_spatial_blend,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.blend : 0.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_dopplerLevel_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_doppler_level, (intptr_t self, float v)) {
    if (auto* s = source_of(self)) s->spatial.doppler_level = std::isnan(v) ? 1.0f : std::clamp(v, 0.0f, 5.0f);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_dopplerLevel_Injected(System.IntPtr)", float, audio_source_get_doppler_level,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.doppler_level : 1.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::get_rolloffMode_Injected(System.IntPtr)", int32_t,
              audio_source_get_rolloff, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.rolloff : 0;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_rolloffMode_Injected(System.IntPtr,UnityEngine.AudioRolloffMode)", void,
              audio_source_set_rolloff, (intptr_t self, int32_t v)) {
    if (auto* s = source_of(self)) s->spatial.rolloff = v;
}

RADICAL_ICALL("UnityEngine.AudioSource::get_velocityUpdateMode_Injected(System.IntPtr)", int32_t,
              audio_source_get_velocity_mode, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.velocity_mode : 0;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_velocityUpdateMode_Injected(System.IntPtr,UnityEngine.AudioVelocityUpdateMode)", void,
              audio_source_set_velocity_mode, (intptr_t self, int32_t v)) {
    if (auto* s = source_of(self)) s->spatial.velocity_mode = v;
}

RADICAL_ICALL("UnityEngine.AudioSource::get_minDistance_Injected(System.IntPtr)", float,
              audio_source_get_min_distance, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.min_distance : 1.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_minDistance_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_min_distance, (intptr_t self, float v)) {
    if (auto* s = source_of(self); s && std::isfinite(v))
        s->spatial.min_distance = std::clamp(v, 0.0f, s->spatial.max_distance);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_maxDistance_Injected(System.IntPtr)", float,
              audio_source_get_max_distance, (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->spatial.max_distance : 500.0f;
}

RADICAL_ICALL("UnityEngine.AudioSource::set_maxDistance_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_max_distance, (intptr_t self, float v)) {
    if (auto* s = source_of(self); s && std::isfinite(v))
        s->spatial.max_distance = std::max(v, s->spatial.min_distance);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_playOnAwake_Injected(System.IntPtr,System.Boolean)", void,
              audio_source_set_play_on_awake, (intptr_t self, bool v)) {
    if (auto* s = source_of(self)) s->play_on_awake = v;  // read when the source wakes (audio::note_awake)
}

RADICAL_ICALL("UnityEngine.AudioSource::get_playOnAwake_Injected(System.IntPtr)", bool, audio_source_get_play_on_awake,
              (intptr_t self)) {
    auto* s = source_of(self);
    return s ? s->play_on_awake : true;
}

// AudioSource.clip and .resource (an AudioClip, or null; AudioRandomContainer is not modelled).
RADICAL_ICALL("UnityEngine.AudioSource::get_resource_Injected(System.IntPtr)", intptr_t,
              audio_source_get_resource, (intptr_t self)) {
    auto* s = source_of(self);
    return managed::return_object(s ? s->clip : nullptr);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_resource_Injected(System.IntPtr,System.IntPtr)", void,
              audio_source_set_resource, (intptr_t self, intptr_t resource)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s) return;
    auto* clip = object_cast<AudioClip>(resource);
    if (resource && !clip) {
        RWARN_ONCE("audio", "AudioSource.resource: not an AudioClip; treated as null (logged once)");
    }
    audio::set_source_clip(s, clip);
}

// AudioSourceCurveType: 0 CustomRolloff, 1 SpatialBlend, 2 ReverbZoneMix, 3 Spread.
RADICAL_ICALL("UnityEngine.AudioSource::GetCustomCurveHelper_Injected(System.IntPtr,UnityEngine.AudioSourceCurveType)",
              intptr_t, audio_source_get_custom_curve, (intptr_t self, int32_t type)) {
    auto* s = source_of(self);
    auto copy_curve = [](const std::shared_ptr<const NativeAnimationCurve>& c) -> intptr_t {
        if (!c) return 0;
        return create_animation_curve(c->keys.empty() ? nullptr : c->keys.data(), c->keys.size(), c->pre_wrap_mode,
                                      c->post_wrap_mode, c->rotation_order);
    };
    auto constant_curve = [](float value) -> intptr_t {
        NativeKeyframe k{};
        k.time = 0.0f;
        k.value = value;
        return create_animation_curve(&k, 1);
    };
    if (!s) return create_animation_curve();
    switch (type) {
        case 0: {  // CustomRolloff
            if (intptr_t h = copy_curve(s->spatial.rolloff_curve)) return h;
            NativeKeyframe keys[2]{};
            keys[0].time = 0.0f;
            keys[0].value = 1.0f;
            keys[1].time = 1.0f;
            keys[1].value = 0.0f;
            return create_animation_curve(keys, 2);
        }
        case 1:  // SpatialBlend
            if (intptr_t h = copy_curve(s->spatial.blend_curve)) return h;
            return constant_curve(s->spatial.blend);
        case 2:  // ReverbZoneMix
            if (intptr_t h = copy_curve(s->spatial.zone_curve)) return h;
            return constant_curve(s->spatial.zone_mix);
        case 3:  // Spread (stored in turns: 0..1 for 0..360 deg)
            if (intptr_t h = copy_curve(s->spatial.spread_curve)) return h;
            return constant_curve(s->spatial.spread / 360.0f);
        default: return create_animation_curve();
    }
}

// Unity 6.3 routes AudioSource.clip, .resource and .generator through one internal generatorObject property; the
// clip is the only generator modelled here, as with .resource.
RADICAL_ICALL("UnityEngine.AudioSource::set_generatorObject_Injected(System.IntPtr,System.IntPtr)", void,
              audio_source_set_generator_object, (intptr_t self, intptr_t generator)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s) return;
    auto* clip = object_cast<AudioClip>(generator);
    if (generator && !clip) {
        RWARN_ONCE("audio", "AudioSource.generator: not an AudioClip; treated as null (logged once)");
    }
    audio::set_source_clip(s, clip);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_generatorObject_Injected(System.IntPtr)", intptr_t,
              audio_source_get_generator_object, (intptr_t self)) {
    auto* s = source_of(self);
    return managed::return_object(s ? s->clip : nullptr);
}

// Unity 2020 passes managed wrappers to instance calls and to the static pitch and playback helpers.
// A direct object result is the managed wrapper itself (the injected generator getter returns a handle).
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", bypassEffects, bool, "System.Boolean", source_get_bypass,
                    source_set_bypass)
RADICAL_DIRECT_PROP("UnityEngine.AudioDistortionFilter", distortionLevel, float, "System.Single", distortion_get,
                    distortion_set)
RADICAL_DIRECT_PROP("UnityEngine.AudioLowPassFilter", cutoffFrequency, float, "System.Single", low_get_cutoff,
                    low_set_cutoff)
RADICAL_DIRECT_PROP("UnityEngine.AudioHighPassFilter", cutoffFrequency, float, "System.Single", high_get_cutoff,
                    high_set_cutoff)

RADICAL_ICALL("UnityEngine.AudioSource::get_clip()", Il2CppObject*, audio_source_get_clip_direct, (Il2CppObject* self)) {
    auto* s = source_of(managed::cached_ptr(self));
    return managed::wrapper_of(s ? s->clip : nullptr);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.AudioSource::set_clip(UnityEngine.AudioClip)", audio_source_set_clip_direct,
                       audio_source_set_resource)

RADICAL_DIRECT_PROP("UnityEngine.AudioSource", priority, int32_t, "System.Int32", audio_source_get_priority,
                    audio_source_set_priority)

RADICAL_DIRECT_PROP("UnityEngine.AudioSource", volume, float, "System.Single", audio_source_get_volume,
                    audio_source_set_volume)
RADICAL_DIRECT_CALL0("UnityEngine.AudioSource::GetPitch(UnityEngine.AudioSource)", float, audio_source_get_pitch_direct,
                     audio_source_get_pitch)
RADICAL_DIRECT_VOID1("UnityEngine.AudioSource::SetPitch(UnityEngine.AudioSource,System.Single)",
                     audio_source_set_pitch_direct, audio_source_set_pitch, float)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", loop, bool, "System.Boolean", audio_source_get_loop,
                    audio_source_set_loop)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", mute, bool, "System.Boolean", audio_source_get_mute,
                    audio_source_set_mute)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", playOnAwake, bool, "System.Boolean", audio_source_get_play_on_awake,
                    audio_source_set_play_on_awake)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", panStereo, float, "System.Single", audio_source_get_pan_stereo,
                    audio_source_set_pan_stereo)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", spread, float, "System.Single", audio_source_get_spread,
                    audio_source_set_spread)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", spatialBlend, float, "System.Single", audio_source_get_spatial_blend,
                    audio_source_set_spatial_blend)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", dopplerLevel, float, "System.Single", audio_source_get_doppler_level,
                    audio_source_set_doppler_level)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", rolloffMode, int32_t, "UnityEngine.AudioRolloffMode",
                    audio_source_get_rolloff, audio_source_set_rolloff)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", velocityUpdateMode, int32_t, "UnityEngine.AudioVelocityUpdateMode",
                    audio_source_get_velocity_mode, audio_source_set_velocity_mode)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", minDistance, float, "System.Single", audio_source_get_min_distance,
                    audio_source_set_min_distance)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", maxDistance, float, "System.Single", audio_source_get_max_distance,
                    audio_source_set_max_distance)
RADICAL_DIRECT_VOID1("UnityEngine.AudioSource::PlayHelper(UnityEngine.AudioSource,System.UInt64)",
                     audio_source_play_helper_direct, audio_source_play_helper, uint64_t)
RADICAL_DIRECT_VOID1("UnityEngine.AudioSource::Play(System.Double)", audio_source_play_direct, audio_source_play, double)
RADICAL_DIRECT_VOID1("UnityEngine.AudioSource::Stop(System.Boolean)", audio_source_stop_direct, audio_source_stop, bool)
RADICAL_DIRECT_VOID0("UnityEngine.AudioSource::Pause()", audio_source_pause_direct, audio_source_pause)
RADICAL_DIRECT_VOID0("UnityEngine.AudioSource::UnPause()", audio_source_unpause_direct, audio_source_unpause)
RADICAL_DIRECT_GET("UnityEngine.AudioSource::get_isPlaying()", bool, audio_source_is_playing_direct,
                   audio_source_is_playing)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", timeSamples, int32_t, "System.Int32", audio_source_get_time_samples,
                    audio_source_set_time_samples)
RADICAL_DIRECT_PROP("UnityEngine.AudioSource", time, float, "System.Single", audio_source_get_time,
                    audio_source_set_time)
RADICAL_DIRECT_VOID1("UnityEngine.AudioSource::SetScheduledStartTime(System.Double)",
                     audio_source_set_scheduled_start_time_direct, audio_source_set_scheduled_start_time, double)
RADICAL_DIRECT_VOID1("UnityEngine.AudioSource::SetScheduledEndTime(System.Double)",
                     audio_source_set_scheduled_end_time_direct, audio_source_set_scheduled_end_time, double)
RADICAL_DIRECT_VOID_OBJ1(
    "UnityEngine.AudioSource::PlayOneShotHelper(UnityEngine.AudioSource,UnityEngine.AudioClip,System.Single)",
    audio_source_play_one_shot_direct, audio_source_play_one_shot, float)

// The mixer's sample clock.
RADICAL_ICALL("UnityEngine.AudioSettings::get_dspTime()", double, audio_settings_get_dsp_time, ()) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    return m ? m->dsp_time() : 0.0;
}

RADICAL_ICALL("UnityEngine.AudioSettings::GetSampleRate()", int32_t, audio_settings_get_sample_rate, ()) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    return m ? m->rate() : 48000;
}

RADICAL_ICALL("UnityEngine.AudioSettings::GetSpeakerMode()", int32_t, audio_settings_get_speaker_mode, ()) {
    return 2;  // AudioSpeakerMode.Stereo
}

namespace {
void clear_float_array(Il2CppArray* samples) {
    if (!samples) return;
    const uint32_t n = il2cpp::il2cpp_array_length(samples);
    if (n == 0) return;
    if (void* data = managed::array_data(samples)) std::memset(data, 0, size_t(n) * sizeof(float));
}
}  // namespace

RADICAL_ICALL(
    "UnityEngine.AudioSource::GetSpectrumDataHelper(UnityEngine.AudioSource,System.Single[],System.Int32,UnityEngine.FFTWindow)",
    void, audio_source_get_spectrum_data,
    (Il2CppObject* /*source*/, Il2CppArray* samples, int32_t /*channel*/, int32_t /*window*/)) {
    clear_float_array(samples);
}

RADICAL_ICALL("UnityEngine.AudioListener::GetSpectrumDataHelper(System.Single[],System.Int32,UnityEngine.FFTWindow)",
              void, audio_listener_get_spectrum_data,
              (Il2CppArray* samples, int32_t /*channel*/, int32_t /*window*/)) {
    clear_float_array(samples);
}

// AudioListener.volume / AudioListener.pause: master mixer gain and global pause.
RADICAL_ICALL("UnityEngine.AudioListener::get_volume()", float, audio_listener_get_volume, ()) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    return m ? m->listener_volume() : 1.0f;
}

RADICAL_ICALL("UnityEngine.AudioListener::set_volume(System.Single)", void, audio_listener_set_volume,
              (float volume)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) m->set_listener_volume(volume);
}

RADICAL_ICALL("UnityEngine.AudioListener::get_pause()", bool, audio_listener_get_pause, ()) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    return m ? m->listener_paused() : false;
}

RADICAL_ICALL("UnityEngine.AudioListener::set_pause(System.Boolean)", void, audio_listener_set_pause,
              (bool paused)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) m->set_listener_pause(paused);
}

// --- AudioClip metadata properties -----------------------------------------------------------------

RADICAL_ICALL("UnityEngine.AudioClip::get_samples_Injected(System.IntPtr)", int32_t, audio_clip_get_samples,
              (intptr_t self)) {
    auto* c = object_cast<AudioClip>(self);
    if (!c) return 0;
    const int64_t n = c->samples();
    if (n <= 0) return 0;
    return n > INT32_MAX ? INT32_MAX : int32_t(n);
}

RADICAL_ICALL("UnityEngine.AudioClip::get_channels_Injected(System.IntPtr)", int32_t, audio_clip_get_channels,
              (intptr_t self)) {
    auto* c = object_cast<AudioClip>(self);
    return c ? c->channels : 0;
}

RADICAL_ICALL("UnityEngine.AudioClip::get_frequency_Injected(System.IntPtr)", int32_t, audio_clip_get_frequency,
              (intptr_t self)) {
    auto* c = object_cast<AudioClip>(self);
    return c ? c->frequency : 0;
}

RADICAL_DIRECT_GET("UnityEngine.AudioClip::get_samples()", int32_t, audio_clip_get_samples_direct,
                   audio_clip_get_samples)
RADICAL_DIRECT_GET("UnityEngine.AudioClip::get_channels()", int32_t, audio_clip_get_channels_direct,
                   audio_clip_get_channels)
RADICAL_DIRECT_GET("UnityEngine.AudioClip::get_frequency()", int32_t, audio_clip_get_frequency_direct,
                   audio_clip_get_frequency)

RADICAL_ICALL("UnityEngine.AudioClip::LoadAudioData_Injected(System.IntPtr)", bool, audio_clip_load_data,
              (intptr_t self)) {
    audio::MainCall timed;
    return audio::load_clip_data(object_cast<AudioClip>(self));
}

RADICAL_DIRECT_CALL0("UnityEngine.AudioClip::LoadAudioData()", bool, audio_clip_load_data_direct, audio_clip_load_data)

RADICAL_ICALL("UnityEngine.AudioClip::UnloadAudioData_Injected(System.IntPtr)", bool, audio_clip_unload_data,
              (intptr_t self)) {
    audio::MainCall timed;
    return audio::unload_clip_data(object_cast<AudioClip>(self));
}

RADICAL_DIRECT_CALL0("UnityEngine.AudioClip::UnloadAudioData()", bool, audio_clip_unload_data_direct,
                     audio_clip_unload_data)

RADICAL_ICALL("UnityEngine.AudioClip::get_loadState_Injected(System.IntPtr)", int32_t, audio_clip_get_load_state,
              (intptr_t self)) {
    audio::MainCall timed;
    return int32_t(audio::clip_load_state(object_cast<AudioClip>(self)));
}

RADICAL_DIRECT_GET("UnityEngine.AudioClip::get_loadState()", int32_t, audio_clip_get_load_state_direct,
                   audio_clip_get_load_state)

// static extern UnityEngine.AudioClip Radical.Audio.CreateFsb5Clip(string bankPath, int subsoundIndex, bool stream)
//
// Generic engine hook: creates a UnityEngine.AudioClip backed by one subsound of an FSB5 or RIFF
// FEV/SND .bank file. Sandboxes `bankPath` to StreamingAssets / data directories, caches only the
// bank's FSB5 header table once per canonical path, and returns null on bad path, parse error, or
// out-of-range subsound index.
RADICAL_ICALL("Radical.Audio::CreateFsb5Clip(System.String,System.Int32,System.Boolean)", Il2CppObject*,
              radical_audio_create_fsb5_clip, (Il2CppString* bank_path, int32_t subsound_index, bool stream)) {
    audio::MainCall timed;
    if (!bank_path) return nullptr;
    AudioClip* clip = audio::create_fsb5_clip(managed::to_utf8(bank_path), subsound_index, stream);
    if (!clip) return nullptr;
    Il2CppObject* wrapper = assets::managed(clip);
    if (!wrapper) {
        audio::release_fsb5_clip(clip);
        return nullptr;
    }
    return wrapper;
}

// static extern void Radical.Audio.ReleaseFsb5Clip(UnityEngine.AudioClip clip)
// Releases a runtime AudioClip created by CreateFsb5Clip(), detaching its managed wrapper and
// dropping its ClipAudio reference.
RADICAL_ICALL("Radical.Audio::ReleaseFsb5Clip(UnityEngine.AudioClip)", void, radical_audio_release_fsb5_clip,
              (Il2CppObject* clip_obj)) {
    audio::MainCall timed;
    if (!clip_obj) return;
    intptr_t ptr = managed::cached_ptr(clip_obj);
    auto* clip = object_cast<AudioClip>(ptr);
    if (clip) audio::release_fsb5_clip(clip);
}

// static extern void Radical.Audio.ClearFsb5BankCache()
// Clears cached FSB5 bank header tables and file handles.
RADICAL_ICALL("Radical.Audio::ClearFsb5BankCache()", void, radical_audio_clear_fsb5_bank_cache, ()) {
    audio::MainCall timed;
    audio::clear_fsb5_bank_cache();
}

// static extern void Radical.Audio.SetFsb5Key(string key)
// Sets or clears (when null/empty) the optional FSB5 XOR+bit-reverse decryption key. Never logs the key.
RADICAL_ICALL("Radical.Audio::SetFsb5Key(System.String)", void, radical_audio_set_fsb5_key, (Il2CppString* key)) {
    audio::MainCall timed;
    if (!key) {
        audio::set_fsb5_key({});
        return;
    }
    audio::set_fsb5_key(managed::to_utf8(key));
}

// Generic audio bus routing & dynamics icalls (busId 1..kMaxBuses-1; 0 = direct to master).
RADICAL_ICALL("Radical.Audio::SetBus(System.Int32,System.Int32,System.Single,System.Single)", void,
              radical_audio_set_bus, (int32_t bus_id, int32_t parent_bus_id, float gain, float post_gain)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) m->set_bus(bus_id, parent_bus_id, gain, post_gain);
}

RADICAL_ICALL("Radical.Audio::ClearBusEffects(System.Int32,System.Boolean)", void, radical_audio_clear_bus_effects,
              (int32_t bus_id, bool reset_state)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) m->clear_bus_effects(bus_id, reset_state);
}

RADICAL_ICALL(
    "Radical.Audio::AddBusCompressor(System.Int32,System.Single,System.Single,System.Single,System.Single,"
    "System.Single,System.Boolean,System.Boolean,System.Int32)",
    void, radical_audio_add_bus_compressor,
    (int32_t bus_id, float threshold_db, float ratio, float attack_ms, float release_ms, float makeup_db, bool linked,
     bool use_sidechain, int32_t sidechain_bus_id)) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    if (!m) return;
    audio::Mixer::BusEffect fx;
    fx.kind = audio::Mixer::BusEffect::Kind::Compressor;
    fx.threshold_db = threshold_db;
    fx.ratio = ratio;
    fx.attack_ms = attack_ms;
    fx.release_ms = release_ms;
    fx.makeup_db = makeup_db;
    fx.linked = linked;
    fx.use_sidechain = use_sidechain;
    fx.sidechain_bus = sidechain_bus_id;
    m->add_bus_effect(bus_id, fx);
}

RADICAL_ICALL("Radical.Audio::AddBusDistortion(System.Int32,System.Single)", void,
              radical_audio_add_bus_distortion, (int32_t bus_id, float level)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) {
        audio::Mixer::BusEffect fx;
        fx.kind = audio::Mixer::BusEffect::Kind::Distortion;
        fx.distortion = level;
        m->add_bus_effect(bus_id, fx);
    }
}

RADICAL_ICALL("Radical.Audio::AddBusLimiter(System.Int32,System.Single,System.Single,System.Single,System.Boolean)",
              void, radical_audio_add_bus_limiter,
              (int32_t bus_id, float release_ms, float ceiling_db, float maximizer_gain_db, bool linked)) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    if (!m) return;
    audio::Mixer::BusEffect fx;
    fx.kind = audio::Mixer::BusEffect::Kind::Limiter;
    fx.release_ms = release_ms;
    fx.ceiling_db = ceiling_db;
    fx.makeup_db = maximizer_gain_db;
    fx.linked = linked;
    m->add_bus_effect(bus_id, fx);
}

// FMOD's (and Unity's AudioMixer) SFX Reverb on a bus (audio/reverb.h): the thirteen parameters in FMOD's order.
RADICAL_ICALL(
    "Radical.Audio::AddBusReverb(System.Int32,System.Single,System.Single,System.Single,System.Single,System.Single,"
    "System.Single,System.Single,System.Single,System.Single,System.Single,System.Single,System.Single,System.Single)",
    void, radical_audio_add_bus_reverb,
    (int32_t bus_id, float decay_ms, float early_delay_ms, float late_delay_ms, float hf_reference_hz,
     float hf_decay_ratio, float diffusion, float density, float low_shelf_hz, float low_shelf_gain_db,
     float high_cut_hz, float early_late_mix, float wet_db, float dry_db)) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    if (!m) return;
    audio::Mixer::BusEffect fx;
    fx.kind = audio::Mixer::BusEffect::Kind::Reverb;
    audio::ReverbParams& p = fx.reverb;
    p.decay_ms = decay_ms;
    p.early_delay_ms = early_delay_ms;
    p.late_delay_ms = late_delay_ms;
    p.hf_reference_hz = hf_reference_hz;
    p.hf_decay_ratio = hf_decay_ratio;
    p.diffusion = diffusion;
    p.density = density;
    p.low_shelf_hz = low_shelf_hz;
    p.low_shelf_gain_db = low_shelf_gain_db;
    p.high_cut_hz = high_cut_hz;
    p.early_late_mix = early_late_mix;
    p.wet_db = wet_db;
    p.dry_db = dry_db;
    RLOG("audio", "bus %d reverb: decay %.0f ms, delays %.0f/%.0f ms, HF %.0f Hz x%.0f%%, diffusion %.0f%%, density %.0f%%, "
         "low shelf %.0f Hz %+.1f dB, high cut %.0f Hz, early/late %.0f%%, wet %+.1f dB, dry %+.1f dB",
         int(bus_id), double(decay_ms), double(early_delay_ms), double(late_delay_ms), double(hf_reference_hz),
         double(hf_decay_ratio), double(diffusion), double(density), double(low_shelf_hz), double(low_shelf_gain_db),
         double(high_cut_hz), double(early_late_mix), double(wet_db), double(dry_db));
    m->add_bus_effect(bus_id, fx);
}

// False when a new send is refused (no slot left on the bus, or it would close a cycle): the caller may try again.
RADICAL_ICALL("Radical.Audio::SetBusSend(System.Int32,System.Int32,System.Single)", bool, radical_audio_set_bus_send,
              (int32_t bus_id, int32_t target_bus_id, float gain)) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    return m != nullptr && m->set_bus_send(bus_id, target_bus_id, gain);
}

RADICAL_ICALL("Radical.Audio::SetSourceBus(UnityEngine.AudioSource,System.Int32,System.Single)", void,
              radical_audio_set_source_bus, (Il2CppObject* source_obj, int32_t bus_id, float input_scale)) {
    audio::MainCall timed;
    if (!source_obj) return;
    auto* s = source_of(managed::cached_ptr(source_obj));
    if (s) {
        if (audio::Mixer* m = audio::mixer()) m->set_source_bus(s->source, bus_id, input_scale);
    }
}

RADICAL_ICALL("Radical.Audio::SetSourceFilters(UnityEngine.AudioSource,System.Single,System.Single,System.Single,System.Single)",
              void, radical_audio_set_source_filters,
              (Il2CppObject* source_obj, float low_hz, float low_q, float high_hz, float high_q)) {
    audio::MainCall timed;
    if (source_obj)
        audio::set_source_filters(source_of(managed::cached_ptr(source_obj)), low_hz, low_q, high_hz, high_q);
}

// Pooled sources can share one GameObject. Unity's component filters cannot give
// each playing source its own pair of crossovers and three independent gains.
RADICAL_ICALL("Radical.Audio::SetSourceThreeBandEq(UnityEngine.AudioSource,System.Single,System.Single,System.Single,System.Single,System.Single,System.Int32)",
              void, radical_audio_set_source_three_band_eq,
              (Il2CppObject* source_obj, float low_db, float mid_db, float high_db, float low_hz, float high_hz, int32_t slope)) {
    audio::MainCall timed;
    if (source_obj)
        audio::set_source_three_band_eq(source_of(managed::cached_ptr(source_obj)),
            audio::ThreeBandEqParams::from_db(low_db, mid_db, high_db, low_hz, high_hz, slope));
}

RADICAL_ICALL("Radical.Audio::SetBusTap(System.Int32,System.Boolean)", void, radical_audio_set_bus_tap,
              (int32_t bus_id, bool enabled)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) m->set_bus_tap(bus_id, enabled);
}

RADICAL_ICALL("Radical.Audio::SetBusInputTap(System.Int32,System.Boolean)", void, radical_audio_set_bus_input_tap,
              (int32_t bus_id, bool enabled)) {
    audio::MainCall timed;
    if (audio::Mixer* m = audio::mixer()) m->set_bus_tap(bus_id, enabled, true);
}

static int32_t bus_spectrum(int32_t bus_id, Il2CppArray* out_magnitudes, int32_t window_type, bool input) {
    audio::MainCall timed;
    if (!out_magnitudes || !il2cpp::il2cpp_array_length) return 0;
    audio::Mixer* m = audio::mixer();
    if (!m) return 0;
    const uint32_t len = il2cpp::il2cpp_array_length(out_magnitudes);
    if (len == 0) return 0;
    auto* data = static_cast<float*>(managed::array_data(out_magnitudes));
    if (!data) return 0;
    const int out_len = len > uint32_t(INT32_MAX) ? INT32_MAX : int(len);
    return int32_t(m->get_bus_spectrum(bus_id, data, out_len, window_type, input));
}
RADICAL_ICALL("Radical.Audio::GetBusSpectrum(System.Int32,System.Single[],System.Int32)", int32_t,
              radical_audio_get_bus_spectrum, (int32_t bus_id, Il2CppArray* out_magnitudes, int32_t window_type)) {
    return bus_spectrum(bus_id, out_magnitudes, window_type, false);
}

RADICAL_ICALL("Radical.Audio::GetBusInputSpectrum(System.Int32,System.Single[],System.Int32)", int32_t,
              radical_audio_get_bus_input_spectrum, (int32_t bus_id, Il2CppArray* out_magnitudes, int32_t window_type)) {
    return bus_spectrum(bus_id, out_magnitudes, window_type, true);
}

}  // namespace radical
