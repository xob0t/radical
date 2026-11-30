// The audio engine as the player and the bindings see it: the output chosen by RADICAL_AUDIO,
// the mixer, AudioManager settings, the AudioSource component and each AudioClip's data.
//
//   RADICAL_AUDIO=device         the real device (the default, unless RADICAL_WINDOW is set to
//                                something other than normal: then null)
//   RADICAL_AUDIO=null           mix and discard; the DSP clock runs on the wall clock
//   RADICAL_AUDIO=wav:<path>     write the mix to a WAV file, fed by the frame loop
//   RADICAL_AUDIO=device-silent  test mode: opens the device muted and writes silence
//   RADICAL_AUDIO_CLOCK=frames|realtime   who drives the mixer (default: frames for wav,
//                                         realtime otherwise)
//   RADICAL_AUDIO_RATE=<hz>      output rate where the output doesn't impose one (null, wav)
//
// The output opens lazily, on the first audio call. If the device can't open, the engine
// falls back to null, so dspTime keeps running and the game goes on.
#pragma once

#include <memory>

#include "audio/mixer.h"
#include "core/object.h"

namespace radical {
class AudioClip;
}

namespace radical::audio {

// The AudioSource component.
class AudioSourceComponent : public Behaviour {
public:
    AudioSourceComponent();
    ~AudioSourceComponent() override;
    Source source;
    AudioClip* clip = nullptr;
    // Whether source.clip is `clip`'s data yet: set_source_clip leaves it to the source's first use.
    bool clip_resolved = true;
};

// The mixer, starting the engine on first use. Null only if audio is disabled.
Mixer* mixer();
bool started();
// The clip's playable data, loaded by its load type on first use: for a streaming clip, its FSB5 bank's
// header (a 4 KiB read at the clip's offset in its .resource file), and for the others, the bank whole.
// Main thread only; the mixer's and the streamer's threads never call it. Null if there is no data, or it
// can't be read or decoded, and that null is kept: the game's data doesn't change while it runs, so a
// clip that failed is logged once and plays nothing, rather than reading the card again at every Play.
std::shared_ptr<const ClipAudio> clip_audio(AudioClip* clip);
// Whether clip_audio has read the clip (its data, or a failure); and how many clips it has read.
bool clip_audio_read(const AudioClip* clip);
uint64_t clip_audio_reads();
// AudioSource.clip (and .resource): the clip the source plays from now on. A different clip stops what
// the source plays (its one-shots go on), and its data isn't read here: source_clip reads it, at the
// source's first Play of it (or AudioSource.time set on it).
void set_source_clip(AudioSourceComponent* s, AudioClip* clip);
// The source's clip's data, read now if set_source_clip left it (clip_audio); also made the mixer's
// source's clip. Null with no clip, or one that can't be played. Main thread.
const std::shared_ptr<const ClipAudio>& source_clip(AudioSourceComponent* s);
// Called when an AudioClip is loaded: with preloadAudioData, its data is loaded now.
void clip_loaded(AudioClip* clip);

// Frame-driven runs: mixes the frame's share of samples (unscaled delta time). Call once per
// frame from the player loop; does nothing in real-time modes.
void end_frame(double unscaled_delta_time);
// Stops the output thread and closes the WAV file. Logs the mixer's counters.
void shutdown();

}  // namespace radical::audio
