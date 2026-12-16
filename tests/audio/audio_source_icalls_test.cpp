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
#include "player/player.h"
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

void test_source_filters(audio::Mixer& mixer) {
    using Obj = Il2CppObject*;
    using Set = void (*)(Obj, float);
    using Get = float (*)(Obj);
    auto set_low = icall<Set>("UnityEngine.AudioLowPassFilter::set_cutoffFrequency(System.Single)");
    auto set_high = icall<Set>("UnityEngine.AudioHighPassFilter::set_cutoffFrequency(System.Single)");
    auto low = icall<Get>("UnityEngine.AudioLowPassFilter::get_cutoffFrequency()");
    auto high = icall<Get>("UnityEngine.AudioHighPassFilter::get_cutoffFrequency()");
    auto bypass = icall<void (*)(Obj, bool)>("UnityEngine.AudioSource::set_bypassEffects(System.Boolean)");
    auto bypassed = icall<bool (*)(Obj)>("UnityEngine.AudioSource::get_bypassEffects()");
    if (!set_low || !set_high || !low || !high || !bypass || !bypassed) {
        expect(false, "Unity 2020 source filter icalls registered");
        return;
    }
    GameObject go;
    audio::AudioSourceComponent source;
    audio::SourceFilter lp(ClassID::AudioLowPassFilter);
    auto* hp = new audio::SourceFilter(ClassID::AudioHighPassFilter);
    go.add_component(&source);
    go.add_component(&lp);
    go.add_component(hp);
    hp->enabled = false;
    // Before managed::init, the wrapper's m_CachedPtr is at offset zero.
    intptr_t l = intptr_t(&lp), h = intptr_t(hp), s = intptr_t(&source);
    Obj a = reinterpret_cast<Obj>(&l), b = reinterpret_cast<Obj>(&h), src = reinterpret_cast<Obj>(&s);
    set_low(a, -1);
    set_high(b, -1);
    expect(low(a) == 10 && high(b) == -1 && !bypassed(src), "only low-pass clamps the reported cutoff");

    // Unity 2020.3 AudioRenderer, separate listener, 1 kHz sine at 48 kHz. Compare steady-state RMS
    // relative to bypass. Keep the right channel silent to catch shared channel history.
    const int rate = mixer.rate();
    std::vector<int16_t> pcm(size_t(rate) * 2);
    for (int i = 0; i < rate; ++i) pcm[2 * i] = int16_t(4096 * std::sin(6283.185307179586 * i / rate));
    auto clip = audio::ClipAudio::from_pcm16("sine", pcm, 2, rate);
    mixer.set_clip(source.source, clip);
    mixer.set_loop(source.source, true);
    mixer.set_bus(2, 0, 0.5f, 1.0f);
    mixer.set_source_bus(source.source, 2);
    set_low(a, 500);
    audio::route_source(&source);
    mixer.play(source.source);
    const int frames = mixer.config().block;
    std::vector<float> output(size_t(frames) * 2);
    auto gain = [&] {
        mixer.render(output.data(), frames);
        mixer.render(output.data(), frames);
        double sum = 0;
        for (int i = 0; i < frames; ++i) {
            if (output[2 * i + 1] != 0) return -1.0;
            sum += output[2 * i] * output[2 * i];
        }
        return std::sqrt(2 * sum / frames) * 16;  // 1/8 amplitude, 1/2 bus gain
    };
    expect(std::abs(gain() - 0.0621) < 0.003, "500 Hz low-pass on a routed stereo source");
    set_low(a, 1000);
    expect(std::abs(gain() - 0.7071) < 0.01, "live low-pass cutoff at the tone frequency");
    set_high(b, 2000);
    player::set_behaviour_enabled(hp, true);
    expect(std::abs(gain() - 0.1942) < 0.005, "both filters in series");
    player::set_behaviour_enabled(&lp, false);
    expect(std::abs(gain() - 0.2747) < 0.005, "2 kHz high-pass after disabling low-pass");
    bypass(src, true);
    expect(bypassed(src) && std::abs(gain() - 1) < 0.01, "source bypass keeps the bus gain");
    set_high(b, 500);
    mixer.stop(source.source);
    mixer.play_one_shot(source.source, clip, 1);
    expect(std::abs(gain() - 1) < 0.01, "one-shot inherits bypass");
    bypass(src, false);
    expect(std::abs(gain() - 1.1094) < 0.015, "live one-shot picks up the cutoff written during bypass");
    retire_object(hp);
    flush_graveyard();
    expect(std::abs(gain() - 1) < 0.01, "removing the last enabled filter restores dry output");
    mixer.stop(source.source);

    // Two AudioSources share the same filter, but bypassing it affects only one. Their
    // synchronized sine waves would cancel if both went through the same processing.
    audio::AudioSourceComponent other;
    go.add_component(&other);
    other.bypass_effects = true;
    mixer.set_source_bus(other.source, 2);
    for (auto& x : pcm) x = -x;
    auto inverse = audio::ClipAudio::from_pcm16("inverse", pcm, 2, rate);
    set_low(a, 100);
    player::set_behaviour_enabled(&lp, true);
    audio::route_source(&other);
    mixer.play(source.source);
    mixer.play_one_shot(other.source, inverse, 1);
    expect(std::abs(gain() - 1) < 0.01, "another source on the same object can bypass independently");
    bypass(src, true);
    expect(gain() == 0, "both bypassed sources mix dry on the same bus");
    mixer.stop(source.source);
    mixer.stop(other.source);
}

}  // namespace

int main() {
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    radical::test::set_env("RADICAL_AUDIO_RATE", "48000");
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
    test_source_filters(*m);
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
