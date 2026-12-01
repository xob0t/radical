// AudioSource and AudioSettings icalls: thin adapters over the mixer (runtime/audio).
//
// This binary keeps only the AudioSource icalls T2D uses: Play (now, delayed in 44.1 kHz
// samples, scheduled or delayed in seconds), PlayOneShot, Stop, isPlaying, loop, volume,
// panStereo, time and clip/resource. AudioClip.length is in resources.cpp; nothing else of
// AudioClip, AudioListener or AudioSettings but dspTime is in the binary.
#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "core/log.h"
#include "player/player.h"
#include "scripting/icalls.h"

namespace radical {

namespace {

using audio::AudioSourceComponent;

AudioSourceComponent* source_of(intptr_t self) { return object_cast<AudioSourceComponent>(self); }

Component* make_audio_source() { return new AudioSourceComponent(); }
const bool g_registered = (player::register_component_maker("UnityEngine.AudioSource", make_audio_source), true);

// Play events go to the log: the first 32, or all with RADICAL_AUDIO_LOG=1.
void note_play(const char* what, AudioSourceComponent* s, const AudioClip* clip, double arg) {
    static const bool all = [] {
        const char* v = std::getenv("RADICAL_AUDIO_LOG");
        return v && *v == '1';
    }();
    static int count = 0;
    if (!all && count >= 32) return;
    if (!all && ++count == 32) RLOG("audio", "(further play events not logged; RADICAL_AUDIO_LOG=1 logs all)");
    audio::Mixer* m = audio::mixer();
    RLOG("audio", "%s '%s' on source %d (%g, loop %d, volume %.3g, pan %.3g) at dspTime %.6f", what,
         clip ? clip->name.c_str() : "(no clip)", s->instance_id, arg, int(s->source.loop), double(s->source.volume),
         double(s->source.pan), m ? m->dsp_time() : 0.0);
}

}  // namespace

// Play() and the obsolete Play(ulong delay): delay in samples at 44.1 kHz.
RADICAL_ICALL("UnityEngine.AudioSource::PlayHelper_Injected(System.IntPtr,System.UInt64)", void, audio_source_play_helper,
              (intptr_t self, uint64_t delay)) {
    audio::MainCall timed(true);
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    note_play("Play", s, s->clip, double(delay));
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
    if (!s || !m) return;
    note_play(delay > 0 ? "PlayScheduled" : delay < 0 ? "PlayDelayed" : "Play", s, s->clip, delay);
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
    if (!s || !c || !m) return;
    volume_scale = std::isfinite(volume_scale) ? std::max(0.0f, volume_scale) : 0.0f;
    note_play("PlayOneShot", s, c, volume_scale);
    m->play_one_shot(s->source, audio::clip_audio(c), volume_scale);
}

RADICAL_ICALL("UnityEngine.AudioSource::Stop_Injected(System.IntPtr,System.Boolean)", void, audio_source_stop,
              (intptr_t self, bool stop_one_shots)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    m->stop(s->source, stop_one_shots);
}

RADICAL_ICALL("UnityEngine.AudioSource::get_isPlaying_Injected(System.IntPtr)", bool, audio_source_is_playing,
              (intptr_t self)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    return s && m && m->is_playing(s->source);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_loop_Injected(System.IntPtr,System.Boolean)", void, audio_source_set_loop,
              (intptr_t self, bool loop)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    m->set_loop(s->source, loop);
}

RADICAL_ICALL("UnityEngine.AudioSource::set_volume_Injected(System.IntPtr,System.Single)", void,
              audio_source_set_volume, (intptr_t self, float volume)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    audio::Mixer* m = audio::mixer();
    if (!s || !m) return;
    s->source.volume = std::isnan(volume) ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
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

// AudioSource.clip and .resource (an AudioClip, or null; AudioRandomContainer is not modelled).
RADICAL_ICALL("UnityEngine.AudioSource::set_resource_Injected(System.IntPtr,System.IntPtr)", void,
              audio_source_set_resource, (intptr_t self, intptr_t resource)) {
    audio::MainCall timed;
    auto* s = source_of(self);
    if (!s) return;
    auto* clip = object_cast<AudioClip>(resource);
    if (resource && !clip) {
        static bool logged = false;
        if (!logged) RWARN("audio", "AudioSource.resource: not an AudioClip; treated as null (logged once)");
        logged = true;
    }
    audio::set_source_clip(s, clip);
}

// The mixer's sample clock.
RADICAL_ICALL("UnityEngine.AudioSettings::get_dspTime()", double, audio_settings_get_dsp_time, ()) {
    audio::MainCall timed;
    audio::Mixer* m = audio::mixer();
    return m ? m->dsp_time() : 0.0;
}

}  // namespace radical
