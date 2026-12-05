// AudioSource icalls (bindings/audio.cpp): timeSamples moves the source in its clip's sample frames, and the 3D
// settings and playOnAwake, which the 2D mixer doesn't use, keep what was set for their getters. Null audio output.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "audio/audio.h"
#include "audio/clip.h"
#include "audio/mixer.h"
#include "scripting/icalls.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

template <class F>
F icall(const char* name) {
    return reinterpret_cast<F>(icalls::registered_for_test(name));
}

}  // namespace

int main() {
    _putenv_s("RADICAL_AUDIO", "null");
    using SetI = void (*)(intptr_t, int32_t);
    using GetI = int32_t (*)(intptr_t);
    using SetF = void (*)(intptr_t, float);
    using GetF = float (*)(intptr_t);
    using SetB = void (*)(intptr_t, bool);
    using GetB = bool (*)(intptr_t);
    auto set_samples = icall<SetI>("UnityEngine.AudioSource::set_timeSamples_Injected(System.IntPtr,System.Int32)");
    auto get_samples = icall<GetI>("UnityEngine.AudioSource::get_timeSamples_Injected(System.IntPtr)");
    auto set_blend = icall<SetF>("UnityEngine.AudioSource::set_spatialBlend_Injected(System.IntPtr,System.Single)");
    auto get_blend = icall<GetF>("UnityEngine.AudioSource::get_spatialBlend_Injected(System.IntPtr)");
    auto set_doppler = icall<SetF>("UnityEngine.AudioSource::set_dopplerLevel_Injected(System.IntPtr,System.Single)");
    auto get_doppler = icall<GetF>("UnityEngine.AudioSource::get_dopplerLevel_Injected(System.IntPtr)");
    auto set_awake = icall<SetB>("UnityEngine.AudioSource::set_playOnAwake_Injected(System.IntPtr,System.Boolean)");
    auto get_awake = icall<GetB>("UnityEngine.AudioSource::get_playOnAwake_Injected(System.IntPtr)");
    if (!set_samples || !get_samples || !set_blend || !get_blend || !set_doppler || !get_doppler || !set_awake ||
        !get_awake) {
        expect(false, "the AudioSource icalls are registered");
        return 1;
    }

    audio::Mixer* m = audio::mixer();
    if (!m) {
        expect(false, "the null mixer starts");
        return 1;
    }
    auto* s = new audio::AudioSourceComponent();
    const auto self = reinterpret_cast<intptr_t>(s);
    // A second of a 1 kHz-rate mono clip, attached as AudioSource.clip would leave it once resolved.
    s->clip_resolved = true;
    m->set_clip(s->source, audio::ClipAudio::from_pcm16("tone", std::vector<int16_t>(1000, 0), 1, 1000));

    expect(get_samples(self) == 0, "timeSamples starts at 0");
    set_samples(self, 250);
    expect(get_samples(self) == 250, "timeSamples set before Play is where the source stands (and will start)");
    set_samples(self, 5000);
    expect(get_samples(self) == 999, "timeSamples past the clip's end stops at its last frame, as Unity clamps it");
    set_samples(self, -3);
    expect(get_samples(self) == 999, "a negative timeSamples is ignored");

    expect(get_blend(self) == 0.0f && get_doppler(self) == 1.0f && get_awake(self), "the 3D settings' defaults");
    set_blend(self, 1.0f);
    set_doppler(self, 0.0f);
    set_awake(self, false);
    expect(get_blend(self) == 1.0f && get_doppler(self) == 0.0f && !get_awake(self),
           "spatialBlend, dopplerLevel and playOnAwake read back what was set");
    set_blend(self, 7.0f);
    expect(get_blend(self) == 1.0f, "spatialBlend is clamped to 0..1");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);  // the mixer's thread is left running: no teardown order to get wrong
}
