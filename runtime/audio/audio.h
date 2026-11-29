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
};

// The mixer, starting the engine on first use. Null only if audio is disabled.
Mixer* mixer();
bool started();
// The clip's playable data, loaded by its load type on first use. Null if it can't be decoded.
std::shared_ptr<const ClipAudio> clip_audio(AudioClip* clip);
// Called when an AudioClip is loaded: with preloadAudioData, its data is loaded now.
void clip_loaded(AudioClip* clip);

// Frame-driven runs: mixes the frame's share of samples (unscaled delta time). Call once per
// frame from the player loop; does nothing in real-time modes.
void end_frame(double unscaled_delta_time);
// Stops the output thread and closes the WAV file. Logs the mixer's counters.
void shutdown();

}  // namespace radical::audio
