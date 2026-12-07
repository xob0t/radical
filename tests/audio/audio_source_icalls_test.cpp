// AudioSource and AudioListener icalls (bindings/audio.cpp): timeSamples, 3D getter persistence, and
// AudioListener.volume / AudioListener.pause scaling and muting the mixed output. Null frame-driven output.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "test_env.h"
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
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    using SetI = void (*)(intptr_t, int32_t);
    using GetI = int32_t (*)(intptr_t);
    using SetF = void (*)(intptr_t, float);
    using GetF = float (*)(intptr_t);
    using SetB = void (*)(intptr_t, bool);
    using GetB = bool (*)(intptr_t);
    using PlayHelper = void (*)(intptr_t, uint64_t);
    using GetStaticF = float (*)();
    using SetStaticF = void (*)(float);
    using GetStaticB = bool (*)();
    using SetStaticB = void (*)(bool);
    auto set_samples = icall<SetI>("UnityEngine.AudioSource::set_timeSamples_Injected(System.IntPtr,System.Int32)");
    auto get_samples = icall<GetI>("UnityEngine.AudioSource::get_timeSamples_Injected(System.IntPtr)");
    auto set_vol = icall<SetF>("UnityEngine.AudioSource::set_volume_Injected(System.IntPtr,System.Single)");
    auto set_loop = icall<SetB>("UnityEngine.AudioSource::set_loop_Injected(System.IntPtr,System.Boolean)");
    auto play_helper = icall<PlayHelper>("UnityEngine.AudioSource::PlayHelper_Injected(System.IntPtr,System.UInt64)");
    auto set_blend = icall<SetF>("UnityEngine.AudioSource::set_spatialBlend_Injected(System.IntPtr,System.Single)");
    auto get_blend = icall<GetF>("UnityEngine.AudioSource::get_spatialBlend_Injected(System.IntPtr)");
    auto set_doppler = icall<SetF>("UnityEngine.AudioSource::set_dopplerLevel_Injected(System.IntPtr,System.Single)");
    auto get_doppler = icall<GetF>("UnityEngine.AudioSource::get_dopplerLevel_Injected(System.IntPtr)");
    auto set_awake = icall<SetB>("UnityEngine.AudioSource::set_playOnAwake_Injected(System.IntPtr,System.Boolean)");
    auto get_awake = icall<GetB>("UnityEngine.AudioSource::get_playOnAwake_Injected(System.IntPtr)");
    auto get_ignore_pause = icall<GetB>("UnityEngine.AudioSource::get_ignoreListenerPause_Injected(System.IntPtr)");
    auto set_ignore_pause =
        icall<SetB>("UnityEngine.AudioSource::set_ignoreListenerPause_Injected(System.IntPtr,System.Boolean)");
    auto get_listener_vol = icall<GetStaticF>("UnityEngine.AudioListener::get_volume()");
    auto set_listener_vol = icall<SetStaticF>("UnityEngine.AudioListener::set_volume(System.Single)");
    auto get_listener_pause = icall<GetStaticB>("UnityEngine.AudioListener::get_pause()");
    auto set_listener_pause = icall<SetStaticB>("UnityEngine.AudioListener::set_pause(System.Boolean)");
    if (!set_samples || !get_samples || !set_vol || !set_loop || !play_helper || !set_blend || !get_blend ||
        !set_doppler || !get_doppler || !set_awake || !get_awake || !get_ignore_pause || !set_ignore_pause ||
        !get_listener_vol || !set_listener_vol || !get_listener_pause || !set_listener_pause) {
        expect(false, "the AudioSource and AudioListener icalls are registered");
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

    // AudioListener.volume & AudioListener.pause round-trip and sanitization.
    expect(get_listener_vol() == 1.0f && !get_listener_pause(), "AudioListener defaults: volume 1, pause false");
    set_listener_vol(0.5f);
    expect(std::fabs(get_listener_vol() - 0.5f) < 1e-6f, "AudioListener.volume sets 0.5");
    set_listener_vol(-2.0f);
    expect(get_listener_vol() == 0.0f, "AudioListener.volume clamps negative values to 0");
    set_listener_vol(std::numeric_limits<float>::quiet_NaN());
    expect(get_listener_vol() == 0.0f, "AudioListener.volume sanitizes NaN to 0");
    set_listener_vol(3.1622777f);
    expect(std::fabs(get_listener_vol() - 3.1622777f) < 1e-5f, "AudioListener.volume permits makeup gain > 1");
    set_listener_vol(1.0f);

    // Pin mixed output amplitude against AudioListener.volume (+10 dB makeup gain) and AudioListener.pause.
    const int rate = m->rate();
    auto* tone_src = new audio::AudioSourceComponent();
    const auto tone_self = reinterpret_cast<intptr_t>(tone_src);
    tone_src->clip_resolved = true;
    // Constant +0.5 full-scale PCM16 signal at the mixer's native rate.
    m->set_clip(tone_src->source, audio::ClipAudio::from_pcm16("dc_half", std::vector<int16_t>(size_t(rate), 16384), 1, rate));
    set_loop(tone_self, true);
    set_vol(tone_self, 0.25f);
    play_helper(tone_self, 0);

    std::vector<float> buf(size_t(m->config().block) * 2, 0.0f);
    auto tail_sample = [&]() {
        m->render(buf.data(), m->config().block);
        return buf[(size_t(m->config().block) - 1) * 2];
    };
    const float v_unity = tail_sample();
    expect(std::fabs(v_unity - 0.125f) < 0.002f, "output level at AudioListener.volume=1 matches 0.5 * 0.25 = 0.125");

    constexpr float kPlus10Db = 3.1622777f;
    set_listener_vol(kPlus10Db);
    const float v_boosted = tail_sample();
    const float expected_boosted = 0.125f * kPlus10Db;
    expect(std::fabs(v_boosted - expected_boosted) < 0.005f,
           "output level scales linearly (+10 dB) with AudioListener.volume");

    set_listener_pause(true);
    expect(get_listener_pause(), "AudioListener.pause reads back true");
    const float v_paused = tail_sample();
    expect(std::fabs(v_paused) < 1e-6f, "AudioListener.pause silences mixed output");

    // AudioSource.ignoreListenerPause keeps a source audible while AudioListener.pause is true.
    expect(!get_ignore_pause(tone_self), "ignoreListenerPause defaults to false");
    set_ignore_pause(tone_self, true);
    expect(get_ignore_pause(tone_self), "ignoreListenerPause reads back true");
    const float v_ignored = tail_sample();
    expect(std::fabs(v_ignored - expected_boosted) < 0.005f,
           "ignoreListenerPause keeps source playing while AudioListener.pause is true");
    set_ignore_pause(tone_self, false);
    expect(!get_ignore_pause(tone_self), "ignoreListenerPause reads back false");
    const float v_paused_again = tail_sample();
    expect(std::fabs(v_paused_again) < 1e-6f, "turning ignoreListenerPause off pauses source again");

    set_listener_pause(false);
    expect(!get_listener_pause(), "AudioListener.pause reads back false");
    const float v_resumed = tail_sample();
    expect(std::fabs(v_resumed - expected_boosted) < 0.005f, "output resumes at boosted level after unpause");

    // Generic Radical.Audio bus dynamics icalls resolve and clamp through a bus limiter.
    auto set_bus = icall<void (*)(int32_t, int32_t, float, float)>(
        "Radical.Audio::SetBus(System.Int32,System.Int32,System.Single,System.Single)");
    auto clear_bus_fx =
        icall<void (*)(int32_t, bool)>("Radical.Audio::ClearBusEffects(System.Int32,System.Boolean)");
    auto add_bus_comp =
        icall<void (*)(int32_t, float, float, float, float, float, bool, bool, int32_t)>(
            "Radical.Audio::AddBusCompressor(System.Int32,System.Single,System.Single,System.Single,System.Single,"
            "System.Single,System.Boolean,System.Boolean,System.Int32)");
    auto add_bus_lim = icall<void (*)(int32_t, float, float, float, bool)>(
        "Radical.Audio::AddBusLimiter(System.Int32,System.Single,System.Single,System.Single,System.Boolean)");
    auto set_src_bus = icall<void (*)(void*, int32_t, float)>(
        "Radical.Audio::SetSourceBus(UnityEngine.AudioSource,System.Int32,System.Single)");
    expect(set_bus && clear_bus_fx && add_bus_comp && add_bus_lim && set_src_bus,
           "all 5 Radical.Audio bus dynamics icalls resolve");
    clear_bus_fx(0, false);  // probe no-op
    set_listener_vol(1.0f);
    set_bus(1, 0, 1.0f, 1.0f);
    clear_bus_fx(1, true);
    add_bus_lim(1, 40.0f, -12.0f, 0.0f, true);  // ceiling -12 dBFS (~0.2512)
    m->set_source_bus(tone_src->source, 1, 4.0f);  // 0.125 * 4 = 0.5 -> clamped to ~0.2512
    const float v_limited = tail_sample();
    const float ceil_m12 = std::pow(10.0f, -12.0f / 20.0f);
    expect(std::fabs(v_limited - ceil_m12) < 0.005f,
           "bus limiter icall clamps routed voice to -12 dBFS ceiling");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}
