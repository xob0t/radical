// AudioSource and AudioListener icalls (bindings/audio.cpp): timeSamples, spatial audio, filters, and
// AudioListener.volume / AudioListener.pause scaling and muting the mixed output. Null frame-driven output.
#include <chrono>
#include <cmath>
#include <memory>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#include "test_env.h"
#include "assets/assets.h"
#include "serialize/asset_db.h"
#include "audio/audio.h"
#include "audio/clip.h"
#include "audio/mixer.h"
#include "core/animation_curve.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "test_runner.h"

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

// Opt in with the "bench" argument. Keep render outside the main-thread timer:
// a zero-duration end_frame collects commands but doesn't synthesize PCM.
void benchmark_audio(audio::Mixer& mixer) {
    using Clock = std::chrono::steady_clock;
    constexpr int active = 128;
    struct Emitter {
        GameObject go;
        Transform t;
        audio::AudioSourceComponent s;
        Emitter() {
            go.add_component(&t);
            go.add_component(&s);
        }
    };
    GameObject receiver;
    Transform listener_position;
    Behaviour listener(ClassID::AudioListener);
    receiver.add_component(&listener_position);
    receiver.add_component(&listener);
    Transform parents[8], unrelated;
    for (int i = 1; i < 8; ++i) parents[i].set_parent(&parents[i - 1], false);
    auto emitters = std::make_unique<Emitter[]>(active + 256);
    const int block = mixer.config().block;
    std::vector<float> out(block * 2);
    auto render = [&] { mixer.render(out.data(), block); };
    auto start = [&](int voices, int channels, float pitch, bool spatial) {
        auto clip = audio::ClipAudio::from_pcm16("bench", std::vector<int16_t>(channels * 48000, 64),
                                                 channels, mixer.rate());
        for (int i = 0; i < voices; ++i) {
            auto& e = emitters[i];
            e.t.set_parent(&parents[7], false);
            e.t.set_local_position({float(i % 7), 0, 5});
            e.s.spatial.blend = spatial ? 1.f : 0.f;
            e.s.spatial.doppler_level = 0;
            e.s.source.pitch = pitch;
            mixer.set_clip(e.s.source, clip);
            mixer.set_loop(e.s.source, true);
            audio::route_source(&e.s);
            mixer.play(e.s.source);
        }
        render();
        render();
    };
    auto stop = [&](int voices) {
        for (int i = 0; i < voices; ++i) audio::stop_source(&emitters[i].s);
        render();
        render();
        mixer.collect();
    };
    start(active, 1, 1, true);
    auto tick = [] {
        audio::update_frame(1.f / 60, 1.f / 60);
        audio::end_frame(0);
    };
    tick();
    for (int mode = 0; mode < 3; ++mode) {
        const int iterations = mode == 2 ? 256 : 8192;
        double us = 0;
        for (int i = 0; i < iterations; ++i) {
            if (mode == 1) unrelated.set_position({float(i), 0, 0});
            if (mode == 2) listener_position.set_position({float(i % 2), 0, 0});
            const auto begin = Clock::now();
            tick();
            us += std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
            if (mode == 2) render();
        }
        std::printf("128 playing + 256 idle, %s: %.3f us/frame\n",
                    mode == 0 ? "static" : mode == 1 ? "unrelated motion" : "moving listener", us / iterations);
    }
    stop(active);
    for (int channels : {1, 2}) {
        for (float pitch : {1.f, .91875f, 1.25f}) {
            start(16, channels, pitch, true);
            const auto begin = Clock::now();
            for (int i = 0; i < 512; ++i) render();
            double us = std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
            std::printf("16 spatial voices, ch=%d pitch=%g: %.3f us/%d frames\n", channels, pitch, us / 512, block);
            stop(16);
        }
    }
}

void test_spatial_lifetime(audio::Mixer& mixer) {
    GameObject receiver, a, b, c;
    Transform ears, parent, first, second, third;
    Behaviour listener(ClassID::AudioListener);
    receiver.add_component(&ears);
    receiver.add_component(&listener);
    audio::AudioSourceComponent stopped, live;
    auto removed = std::make_unique<audio::AudioSourceComponent>();
    a.add_component(&first);
    b.add_component(&second);
    c.add_component(&third);
    a.add_component(&stopped);
    b.add_component(removed.get());
    c.add_component(&live);
    third.set_parent(&parent, false);
    parent.set_position({0, 0, 2});
    auto clip = audio::ClipAudio::from_pcm16("lifetime", std::vector<int16_t>(4096, 1024), 1, mixer.rate());
    for (auto* s : {&stopped, removed.get(), &live}) {
        s->spatial.blend = 1;
        s->spatial.doppler_level = 0;
        mixer.set_clip(s->source, clip);
        mixer.set_loop(s->source, true);
        audio::route_source(s);
        mixer.play(s->source);
    }
    const int block = mixer.config().block;
    std::vector<float> out(block * 2);
    auto tick = [] { audio::update_frame(.02f, .02f); };
    tick();
    mixer.render(out.data(), block);
    expect(live.source.attenuation == .5f, "parent pose seeds attenuation");
    ears.set_position({0, 0, -2});
    tick();
    expect(live.source.attenuation == .25f, "listener motion reaches all active sources");
    // Stop and destroy while their latest Params commands are still queued.
    audio::stop_source(&stopped);
    removed.reset();
    parent.set_position({0, 0, 6});
    tick();
    expect(live.source.attenuation == .125f && stopped.active_list_slot == -1,
           "parent motion reaches the survivor after active-list removals");
    mixer.render(out.data(), block);
    mixer.render(out.data(), block);
    const float expected = (1024.f / 32768) * .125f * std::sqrt(.5f);
    expect(std::fabs(out[0] - expected) < 1e-7f && out[0] == out[1], "only the surviving source is audible");
    audio::stop_source(&live);
    mixer.render(out.data(), block);
    mixer.collect();
}

void test_spatial(audio::Mixer& mixer) {
    using Obj = Il2CppObject*;
    using SetF = void (*)(Obj, float);
    using GetF = float (*)(Obj);
    using SetI = void (*)(Obj, int32_t);
    using GetI = int32_t (*)(Obj);
    auto rolloff = icall<SetI>("UnityEngine.AudioSource::set_rolloffMode(UnityEngine.AudioRolloffMode)");
    auto velocity = icall<SetI>("UnityEngine.AudioSource::set_velocityUpdateMode(UnityEngine.AudioVelocityUpdateMode)");
    auto doppler = icall<SetF>("UnityEngine.AudioSource::set_dopplerLevel(System.Single)");
    auto blend = icall<SetF>("UnityEngine.AudioSource::set_spatialBlend(System.Single)");
    auto near_dist = icall<SetF>("UnityEngine.AudioSource::set_minDistance(System.Single)");
    auto far_dist = icall<SetF>("UnityEngine.AudioSource::set_maxDistance(System.Single)");
    auto get_rolloff = icall<GetI>("UnityEngine.AudioSource::get_rolloffMode()");
    auto get_velocity = icall<GetI>("UnityEngine.AudioSource::get_velocityUpdateMode()");
    auto get_doppler = icall<GetF>("UnityEngine.AudioSource::get_dopplerLevel()");
    auto get_min = icall<GetF>("UnityEngine.AudioSource::get_minDistance()");
    auto get_max = icall<GetF>("UnityEngine.AudioSource::get_maxDistance()");
    if (!rolloff || !velocity || !doppler || !blend || !near_dist || !far_dist || !get_rolloff || !get_velocity ||
        !get_doppler || !get_min || !get_max) {
        expect(false, "Unity 2020 direct spatial icalls registered");
        return;
    }
    GameObject emitter, receiver;
    Transform position, listener_position;
    Behaviour listener(ClassID::AudioListener);
    audio::AudioSourceComponent s;
    emitter.add_component(&position);
    emitter.add_component(&s);
    receiver.add_component(&listener_position);
    receiver.add_component(&listener);
    intptr_t native = intptr_t(&s);
    Obj src = reinterpret_cast<Obj>(&native);
    expect(get_rolloff(src) == 0 && get_velocity(src) == 0 && get_doppler(src) == 1 &&
           get_min(src) == 1 && get_max(src) == 500, "direct spatial defaults");
    near_dist(src, 2);
    far_dist(src, 10);
    blend(src, 1);
    doppler(src, 0);
    position.set_position({0, 0, 4});

    // Unity 2020.3.49f1 AudioRenderer, 1 kHz mono sine on the listener's forward axis.
    // The reference scales centred spatial mono by 1/sqrt(2) on each output.
    const int rate = mixer.rate(), frames = mixer.config().block;
    std::vector<int16_t> pcm(rate);
    for (int i = 0; i < rate; ++i) pcm[i] = int16_t(4096 * std::sin(6283.185307179586 * i / rate));
    auto clip = audio::ClipAudio::from_pcm16("spatial tone", pcm, 1, rate);
    mixer.set_clip(s.source, clip);
    mixer.set_loop(s.source, true);
    audio::route_source(&s);
    mixer.play(s.source);
    std::vector<float> out(frames * 2);
    auto check_gain = [&](double expected, const char* message) {
        mixer.render(out.data(), frames);  // allow the gain ramp to settle
        mixer.render(out.data(), frames);
        double power = 0;
        for (int i = 0; i < frames; ++i) power += out[2 * i] * out[2 * i];
        expect(std::abs(std::sqrt(2 * power / frames) * 8 - expected) < 0.006, message);
    };
    auto check_spatial_gain = [&](double relative, const char* message) {
        check_gain(relative * 0.70710678, message);
    };
    auto tick = [] { audio::update_frame(0.02f, 0.02f); };
    check_spatial_gain(0.5, "initial log gain at twice minDistance");
    position.set_position({0, 0, 20});
    tick();
    check_spatial_gain(0.1, "log attenuation continues past maxDistance");
    rolloff(src, 1);
    tick();
    check_spatial_gain(0, "linear mode cuts off beyond maxDistance");
    blend(src, 0.5f);
    tick();
    check_spatial_gain(0.5, "partial blend keeps the dry part at long range");
    blend(src, 1);
    position.set_position({0, 0, 4});
    tick();
    check_spatial_gain(0.75, "linear distance uses both bounds");
    rolloff(src, 2);
    tick();
    check_spatial_gain(0.648, "default custom curve uses distance divided by maxDistance");
    auto curve = std::make_shared<NativeAnimationCurve>();
    curve->keys = {{0, 0.25f}, {1, 0.25f}};
    s.spatial.rolloff_curve = curve;
    tick();
    check_spatial_gain(0.25, "authored custom curve");
    listener.enabled = false;
    tick();
    check_gain(1, "losing the listener clears attenuation");
    listener.enabled = true;
    rolloff(src, 0);
    doppler(src, 1);
    velocity(src, 2);
    far_dist(src, 4000);
    near_dist(src, 2000);
    position.set_position({0, 0, 500});
    tick();
    expect(get_rolloff(src) == 0 && get_velocity(src) == 2 && get_doppler(src) == 1 &&
           get_min(src) == 2000 && get_max(src) == 4000, "direct getters reflect writes");
    auto frequency = [&](double hz, const char* message) {
        tick();
        // Interpolate positive zero crossings to measure the rendered frequency.
        mixer.render(out.data(), frames);
        double first = 0, last = 0;
        int crossings = 0;
        for (int i = 2; i < frames * 2; i += 2) {
            if (out[i - 2] >= 0 || out[i] < 0) continue;
            last = i / 2 - out[i] / (out[i] - out[i - 2]);
            if (++crossings == 1) first = last;
        }
        expect(crossings > 1 && std::abs(rate * (crossings - 1) / (last - first) - hz) < 0.3, message);
    };
    position.set_position({0, 0, 498});
    frequency(1294.12, "approaching at 100 units/s");
    listener_position.set_position({0, 0, -2});
    frequency(705.88, "receding listener");
    blend(src, 0.5f);
    position.set_position({0, 0, 496});
    frequency(1147.05, "blend scales Doppler");
    doppler(src, 2);
    position.set_position({0, 0, 494});
    frequency(1294.12, "Doppler level multiplies shift");
    expect(s.source.pitch == 1 && s.source.volume == 1, "script pitch and volume unchanged");
    s.source.pitch = 2;
    mixer.update_params(s.source);
    position.set_position({0, 0, 489});
    frequency(3470.57, "Doppler multiplies authored pitch beyond the property limit");
    s.source.pitch = 1;
    mixer.update_params(s.source);
    blend(src, 0);
    position.set_position({0, 0, 490});
    frequency(1000, "return to 2D removes the previous shift");
    check_gain(1, "2D gain remains dry");
    velocity(src, 1);
    blend(src, 1);
    doppler(src, 1);
    tick();
    position.set_position({0, 0, 488});
    audio::update_fixed(0.02f);
    position.set_position({0, 0, 490});
    frequency(1294.12, "fixed motion survives an intervening transform write");
    audio::update_fixed(0.02f);
    frequency(705.88, "next fixed sample updates velocity");
    velocity(src, 0);
    frequency(1000, "switching velocity mode resets motion history");
    position.set_position({0, 0, 488});
    frequency(1294.12, "Auto without Rigidbody uses dynamic motion");
    position.set_position({0, 0, 486});
    listener_position.set_position({0, 0, -4});
    frequency(1000, "common translation causes no Doppler shift");
    listener_position.set_position({0, 0, -2});
    mixer.stop(s.source);
    near_dist(src, 2);
    far_dist(src, 10);
    doppler(src, 0);
    position.set_position({0, 0, 2});
    audio::route_source(&s);
    mixer.play_one_shot(s.source, clip, 0.5f);
    check_spatial_gain(0.25, "one-shot scale multiplies initial distance gain");
    position.set_position({0, 0, 6});
    tick();
    check_spatial_gain(0.125, "live one-shot follows listener-relative distance");
    mixer.pause(s.source);
    blend(src, 0);
    tick();
    mixer.unpause(s.source);
    check_gain(0.5, "paused one-shot resumes dry after switching to 2D");
    mixer.stop(s.source);

    // Doppler regressions:
    // 1. Pooled emitter calling Play() BEFORE teleporting to muzzle must not produce a teleport velocity spike
    //    on its first update_fixed() or update_frame(), and must track real velocity on the following step.
    blend(src, 1);
    doppler(src, 1);
    velocity(src, 1);  // Fixed
    near_dist(src, 2000);
    far_dist(src, 4000);
    listener_position.set_position({0, 0, 0});
    position.set_position({0, 0, 5000});  // old pool position far away
    audio::route_source(&s);
    mixer.play(s.source);
    position.set_position({0, 0, 500});   // teleport to muzzle right after Play()
    audio::update_fixed(0.02f);           // first fixed step snaps to muzzle with 0 velocity
    audio::update_frame(0.02f, 0.02f);
    expect(std::fabs(s.source.doppler - 1.0f) < 1e-4f,
           "pooled fixed emitter teleport after Play() produces no Doppler spike");
    position.set_position({0, 0, 498});   // real approach: -100 units/s
    audio::update_fixed(0.02f);
    audio::update_frame(0.02f, 0.02f);
    expect(std::fabs(s.source.doppler - (1.0f + 100.0f / 340.0f)) < 1e-3f,
           "subsequent fixed step tracks real approach velocity after initial snap");

    // 2. Extreme supersonic approach velocity clamps Doppler to 3.0 (never explodes voice pitch).
    position.set_position({0, 0, 100});   // -19900 units/s jump while already playing
    audio::update_fixed(0.02f);
    audio::update_frame(0.02f, 0.02f);
    expect(s.source.doppler <= 3.0f && std::fabs(s.source.doppler - 3.0f) < 1e-4f,
           "extreme approach velocity clamps Doppler multiplier to 3.0");
    mixer.stop(s.source);

    // 3. Slow-motion time-scaled delta_time (0.0002 s) vs real unscaled_delta_time (0.02 s):
    //    Doppler must divide by unscaled_delta_time so slow-mo never multiplies velocity by 100x.
    velocity(src, 2);  // Dynamic
    position.set_position({0, 0, 500});
    audio::route_source(&s);
    mixer.play(s.source);
    audio::update_frame(0.0002f, 0.02f);  // clears just_started at 500
    position.set_position({0, 0, 498});   // 2 units in 0.02 s unscaled = 100 units/s (would be 10,000 with scaled dt!)
    audio::update_frame(0.0002f, 0.02f);
    expect(std::fabs(s.source.doppler - (1.0f + 100.0f / 340.0f)) < 1e-3f,
           "slow-motion update_frame uses unscaled_delta_time for Doppler (no 100x velocity explosion)");
    mixer.stop(s.source);
}

void test_panning(audio::Mixer& mixer) {
    using Obj = Il2CppObject*;
    using Set = void (*)(Obj, float);
    using Get = float (*)(Obj);
    auto spread = icall<Set>("UnityEngine.AudioSource::set_spread(System.Single)");
    auto get_spread = icall<Get>("UnityEngine.AudioSource::get_spread()");
    auto pan = icall<Set>("UnityEngine.AudioSource::set_panStereo(System.Single)");
    auto get_pan = icall<Get>("UnityEngine.AudioSource::get_panStereo()");
    auto blend = icall<Set>("UnityEngine.AudioSource::set_spatialBlend(System.Single)");
    if (!spread || !get_spread || !pan || !get_pan || !blend) {
        expect(false, "Unity 2020 direct panning icalls registered");
        return;
    }
    GameObject emitter, receiver;
    Transform position, listener_position;
    Behaviour listener(ClassID::AudioListener);
    audio::AudioSourceComponent s;
    emitter.add_component(&position);
    emitter.add_component(&s);
    receiver.add_component(&listener_position);
    receiver.add_component(&listener);
    intptr_t native = intptr_t(&s);
    Obj src = reinterpret_cast<Obj>(&native);
    s.spatial.doppler_level = 0;
    s.spatial.min_distance = 2;
    s.spatial.max_distance = 10;
    blend(src, 1);

    // Unity 2020.3.49f1 AudioRenderer stereo output, 48 kHz. A different frequency per
    // input lets us recover all four gains, including stereo crossfeed, in one block.
    const int rate = mixer.rate(), frames = mixer.config().block;
    constexpr double step = 3.141592653589793 / 16;
    std::vector<int16_t> mono(rate), stereo(2 * rate);
    for (int i = 0; i < rate; ++i) {
        mono[i] = stereo[2 * i] = int16_t(4096 * std::sin(i * step));
        stereo[2 * i + 1] = int16_t(4096 * std::sin(2 * i * step));
    }
    auto single = audio::ClipAudio::from_pcm16("mono", mono, 1, rate);
    auto pair = audio::ClipAudio::from_pcm16("pair", stereo, 2, rate);
    std::vector<float> out(2 * frames);
    auto gain = [&](int channel, int harmonic) {
        double re = 0, im = 0;
        const int n = frames / 32 * 32;
        for (int i = 0; i < n; ++i) {
            re += out[2 * i + channel] * std::cos(harmonic * i * step);
            im += out[2 * i + channel] * std::sin(harmonic * i * step);
        }
        return std::hypot(re, im) * 16 / n;
    };
    auto check = [&](double ll, double lr, double rl, double rr, const char* label) {
        audio::update_frame(0.02f, 0.02f);
        mixer.render(out.data(), frames);
        mixer.render(out.data(), frames);
        expect(std::abs(gain(0, 1) - ll) < 0.001 && std::abs(gain(0, 2) - lr) < 0.001 &&
               std::abs(gain(1, 1) - rl) < 0.001 && std::abs(gain(1, 2) - rr) < 0.001, label);
    };
    position.set_position({1, 0, 1});
    mixer.set_clip(s.source, pair);
    mixer.set_loop(s.source, true);
    audio::route_source(&s);
    mixer.play(s.source);
    check(.25882, .25882, .96593, .96593, "both inputs follow a 45 degree emitter");
    listener_position.set_rotation({0, .70710678f, 0, .70710678f});
    check(.96593, .96593, .25882, .25882, "listener yaw alone reverses the balance");
    listener_position.set_rotation({0, 0, 0, 1});
    position.set_position({1, 1.41421356f, 1});
    check(.41144, .41144, .91144, .91144, "elevation reduces lateral separation");
    position.set_position({0, 0, 1});
    spread(src, 90);
    check(.96593, .25882, .25882, .96593, "front spread separates stereo inputs");
    position.set_position({0, 0, -1});
    check(.25882, .96593, .96593, .25882, "rear spread reverses stereo inputs");
    position.set_position({});
    check(.70711, .70711, .70711, .70711, "coincident listener and emitter");
    auto curve = std::make_shared<NativeAnimationCurve>();
    curve->keys = {{0, 0}, {0.2f, 0.5f}};
    s.spatial.spread_curve = curve;
    position.set_position({0, 0, 2});
    check(1, 0, 0, 1, "normalized spread curve at distance / maxDistance");
    spread(src, 0);
    pan(src, -0.5f);
    blend(src, 0.5f);
    position.set_position({2, 0, 0});
    check(.5, 0, .5, .75, "panStereo affects the dry part only");
    expect(get_pan(src) == -0.5f && get_spread(src) == 0 && !s.spatial.spread_curve,
           "direct pan and spread readback, scalar replaces curve");
    position.set_position({4, 0, 0});
    check(.375, 0, .375, .5625, "blended distance gain scales the entire matrix");
    listener.enabled = false;
    check(1, 0, 0, .5, "listener loss restores dry stereo");
    listener.enabled = true;
    blend(src, 0);
    check(1, 0, 0, .5, "2D retains the authored balance");
    mixer.stop(s.source);

    position.set_position({1, 0, 0});
    blend(src, 1);
    audio::route_source(&s);
    mixer.play_one_shot(s.source, single, 1);
    check(0, 0, 1, 0, "mono one-shot uses its own channel count");
    position.set_position({0, 0, 1});
    spread(src, 90);
    check(.61237, 0, .61237, 0, "mono averages both spread projections");
    blend(src, 0.5f);
    check(.55619, 0, .43119, 0, "mono spread treats the dry part as two half-level inputs");
    position.set_position({1, 0, 0});
    spread(src, 0);
    check(.43301, 0, .75, 0, "partial mono blend with panStereo");
    mixer.stop(s.source);

    // A left-only signal crosses over to the right from the very first block.
    // Turning through 180 degrees ramps both coefficients over the same 64 frames.
    for (int i = 0; i < rate; ++i) {
        stereo[2 * i] = 4096;
        stereo[2 * i + 1] = 0;
    }
    blend(src, 1);
    audio::route_source(&s);
    mixer.play_one_shot(s.source, audio::ClipAudio::from_pcm16("left", stereo, 2, rate), 1);
    mixer.render(out.data(), frames);
    expect(out[0] == 0 && out[1] == 0.125f, "one-shot starts with crossfeed before the first update");
    listener_position.set_rotation({0, 1, 0, 0});
    audio::update_frame(0.02f, 0.02f);
    mixer.render(out.data(), frames);
    expect(out[62] == 0.0625f && out[63] == 0.0625f && out[126] == 0.125f && out[127] == 0,
           "crossfeed ramps in step with the matching channel");
    mixer.stop(s.source);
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

// Optional release player built by ZoneProbe.cs. Reuse its serialized Room for the sample checks below.
void load_zone(audio::ZoneSettings& settings, const char* data, const char* schemas) {
    if (assets::open(data, schemas)) {
        if (auto* file = assets::db().file("level0")) {
            for (const auto& info : file->objects()) {
                serialize::ObjectHandle h{file, &info};
                if (h.class_id() != int(ClassID::AudioReverbZone)) continue;
                if (auto* zone = fast_object_cast<audio::AudioReverbZone>(assets::load(h))) {
                    settings = zone->settings;
                    zone->enabled = false;
                    expect(settings.preset == 3 && settings.room == -1000 && settings.room_hf == -454 &&
                           settings.reflections == -1646 && settings.reverb == 53 && settings.decay == .4f,
                           "serialized Room preset");
                    return;
                }
            }
        }
    }
    expect(false, "load Unity AudioReverbZone");
}

void test_zone(audio::Mixer& mixer, int argc, char** argv) {
    using Obj = Il2CppObject*;
    using Set = void (*)(Obj, bool);
    auto listener_bypass = icall<Set>("UnityEngine.AudioSource::set_bypassListenerEffects(System.Boolean)");
    auto zone_bypass = icall<Set>("UnityEngine.AudioSource::set_bypassReverbZones(System.Boolean)");
    auto mix = icall<void (*)(Obj, float)>("UnityEngine.AudioSource::set_reverbZoneMix(System.Single)");
    if (!listener_bypass || !zone_bypass || !mix) {
        expect(false, "Unity 2020 zone icalls registered");
        return;
    }
    GameObject emitter, receiver, room;
    Transform position, listener_position, zone_position;
    Behaviour listener(ClassID::AudioListener);
    audio::AudioSourceComponent s;
    audio::AudioReverbZone zone;
    emitter.add_component(&position);
    emitter.add_component(&s);
    receiver.add_component(&listener_position);
    receiver.add_component(&listener);
    room.add_component(&zone_position);
    room.add_component(&zone);
    intptr_t native = intptr_t(&s);
    Obj src = reinterpret_cast<Obj>(&native);
    // Room preset and stereo capture from ZoneProbe.cs. Use equal channels to isolate the return
    // from the mixer's separate 2D mono pan law. One impulse per group of whole mixer blocks.
    zone.settings = {2, 10, 3, -1000, -454, 0, -1646, 53, .4f, .83f, .002f, .003f, 100, 100, 5000, 250};
    if (argc == 3) {
        load_zone(zone.settings, argv[1], argv[2]);
        zone.settings.min_distance = 2;
        zone.settings.max_distance = 10;
    }
    const int frames = 40 * mixer.config().block;
    std::vector<int16_t> pcm(frames * 2, 0);
    pcm[0] = pcm[1] = 2896;  // 0.125 / sqrt(2)
    auto clip = audio::ClipAudio::from_pcm16("zone impulse", pcm, 2, mixer.rate());
    mixer.set_clip(s.source, clip);
    mixer.set_loop(s.source, true);
    audio::route_source(&s);
    mixer.play(s.source);
    auto tick = [] { audio::update_frame(.02f, .02f); };
    std::vector<float> out(frames * 2);
    auto measure = [&](float distance, int expected_delay) {
        listener_position.set_position({0, 0, distance});
        tick();
        mixer.render(out.data(), frames);
        int first = -1;
        double sum = 0;
        for (int i = 2; i < 2 * frames; ++i) {
            if (first == -1 && std::abs(out[i]) > 1e-7f) first = i / 2;
            sum += out[i] * out[i];
        }
        std::printf("zone at %.2f, dry %.7f, wet %.8f, first %d\n", distance, out[0], std::sqrt(sum), first);
        expect(first == expected_delay, "zone impulse reflection delay");
        expect(std::abs(out[0] - .0883884f) < .00002f, "zone preserves direct signal");
        return std::sqrt(sum);
    };
    const double full = measure(0, 95);
    expect(std::abs(full / .02033109 - 1) < .08, "Room wet norm within 8% of AudioRenderer");
    expect(std::abs(measure(2, 95) / full - 1) < .01, "zone fully active to minDistance");
    expect(std::abs(measure(6, 47) / full - .132) < .015, "Room midpoint matches relative impulse norm");
    expect(measure(10, -1) == 0, "no return at maxDistance");
    position.set_position({0, 0, 11});
    listener_bypass(src, true);
    s.bypass_effects = true;
    expect(std::abs(measure(0, 95) / full - 1) < .01, "listener position controls zones independently of other bypasses");
    auto curve = std::make_shared<NativeAnimationCurve>();
    curve->keys = {{0, 0}, {1, 1}};
    s.spatial.max_distance = 22;
    s.spatial.zone_curve = curve;
    expect(std::abs(measure(0, 95) / full - .5) < .002, "2D source samples the send curve at distance/maxDistance");
    mix(src, .5f);
    expect(!s.spatial.zone_curve, "scalar zone mix clears the curve");
    expect(std::abs(measure(0, 95) / full - .5) < .002, "live zone mix at half level");
    mix(src, 1.1f);
    expect(std::abs(measure(0, 95) / full - 3.1623) < .003, "mix of 1.1 boosts zone send by ten decibels");
    zone_bypass(src, true);
    expect(measure(0, -1) < 1e-7, "zone bypass on a live voice");
    zone_bypass(src, false);
    mix(src, 0);
    expect(measure(0, -1) < 1e-7, "zero zone mix");
    mixer.stop(s.source);
    mix(src, 1);
    mixer.play_one_shot(s.source, clip, 1);
    expect(std::abs(measure(0, 95) / full - 1) < .01, "one-shot sends to the active zone");
    zone.enabled = false;
    mixer.play_one_shot(s.source, clip, 1);
    expect(measure(0, -1) == 0, "disabled zone is dry");
    zone.enabled = true;
    listener.enabled = false;
    mixer.play_one_shot(s.source, clip, 1);
    expect(measure(0, -1) == 0, "missing listener is dry");
    listener.enabled = true;
    zone.settings = {};  // Generic
    mixer.play_one_shot(s.source, clip, 1);
    const double generic = measure(0, 335);
    mixer.play_one_shot(s.source, clip, 1);
    measure(15, -1);  // reset the zone before the long Cave impulse
    zone.settings = {2, 10, 9, -1000, 0, 0, -602, -302, 2.91f, 1.3f, .015f, .022f, 100, 100, 5000, 250};
    mixer.play_one_shot(s.source, clip, 1);
    const double cave = measure(0, 719);
    expect(std::abs(generic / .03755742 - 1) < .08 && std::abs(cave / .04820752 - 1) < .08,
           "Generic and Cave wet norms within 8% of AudioRenderer");
    zone.enabled = false;
    tick();
    mixer.stop(s.source);
}

void test_distortion(audio::Mixer& mixer) {
    using Obj = Il2CppObject*;
    auto level = icall<float (*)(Obj)>("UnityEngine.AudioDistortionFilter::get_distortionLevel()");
    auto set = icall<void (*)(Obj, float)>("UnityEngine.AudioDistortionFilter::set_distortionLevel(System.Single)");
    auto bypass = icall<void (*)(Obj, bool)>("UnityEngine.AudioSource::set_bypassEffects(System.Boolean)");
    if (!level || !set || !bypass) {
        expect(false, "Unity 2020 distortion icalls registered");
        return;
    }
    GameObject go;
    audio::AudioSourceComponent source;
    auto* effect = new audio::SourceFilter(ClassID::AudioDistortionFilter);
    go.add_component(&source);
    go.add_component(effect);
    intptr_t s = intptr_t(&source), f = intptr_t(effect);
    auto src = reinterpret_cast<Obj>(&s), filter = reinterpret_cast<Obj>(&f);
    expect(level(filter) == 0.5f, "distortion default");

    // Stereo steps measured by DistortionProbe.cs at 48 kHz. Asymmetric signs
    // expose shared channel state, and the quiet step distinguishes the drive cap.
    const int frames = mixer.config().block;
    std::vector<int16_t> pcm(size_t(frames) * 2);
    for (int i = 0; i < frames; ++i) {
        pcm[2 * i] = i == 0 ? 32 : 4096;
        pcm[2 * i + 1] = -pcm[2 * i] / 2;
    }
    auto clip = audio::ClipAudio::from_pcm16("steps", pcm, 2, mixer.rate());
    auto& voice = source.source;
    mixer.set_clip(voice, clip);
    mixer.set_loop(voice, true);
    audio::route_source(&source);
    mixer.play(voice);
    std::vector<float> out(size_t(frames) * 2);
    auto check = [&](float left, float right, const char* label) {
        mixer.render(out.data(), frames);
        expect(std::abs(out[2 * frames - 2] - left) < 2e-6f &&
               std::abs(out[2 * frames - 1] - right) < 2e-6f, label);
    };
    check(.3f, -.1666667f, "distortion at the default level");
    set(filter, .25f);
    check(.1923077f, -.1f, "live distortion level change");
    set(filter, -1);
    expect(level(filter) == -1, "negative level reads back unmodified");
    check(.125f, -.0625f, "negative level is dry");
    set(filter, 2);
    expect(level(filter) == 2, "overdrive level reads back unmodified");
    check(.9996501f, -.9992504f, "level above one saturates like one");
    expect(std::abs(out[0] - .9513290f) < 2e-6f, "maximum drive on a 1/1024 input");
    bypass(src, true);
    set(filter, .5f);
    check(.125f, -.0625f, "bypass suppresses live distortion");
    bypass(src, false);
    voice.volume = .5f;
    mixer.update_params(voice);
    check(.1666667f, -.0882353f, "source volume precedes distortion");
    voice.volume = 1;
    voice.pan = .5f;
    mixer.update_params(voice);
    check(.1666667f, -.1666667f, "stereo pan precedes distortion");
    voice.pan = 0;
    mixer.update_params(voice);
    mixer.set_listener_volume(.5f);
    check(.1666667f, -.0882353f, "listener gain drives the distortion curve");
    mixer.set_listener_volume(1);
    player::set_behaviour_enabled(effect, false);
    check(.125f, -.0625f, "disabled distortion is dry");
    player::set_behaviour_enabled(effect, true);
    mixer.stop(voice);
    mixer.play_one_shot(voice, clip, .5f);
    check(.1666667f, -.0882353f, "one-shot gain precedes distortion");
    mixer.play_one_shot(voice, clip, .5f);
    mixer.play_one_shot(voice, clip, .5f);
    check(.3f, -.1666667f, "simultaneous one-shots distort their sum only once");
    mixer.set_bus(3, 0, .5f, 1);
    mixer.set_source_bus(voice, 3);
    mixer.play(voice);
    check(.15f, -.0833333f, "routed bus gain follows source distortion");
    retire_object(effect);
    flush_graveyard();
    check(.0625f, -.03125f, "removing distortion leaves bus routing intact");
    mixer.stop(voice);
}

void test_priority_icalls() {
    using Obj = Il2CppObject*;
    using GetInj = int32_t (*)(intptr_t);
    using SetInj = void (*)(intptr_t, int32_t);
    using GetDir = int32_t (*)(Obj);
    using SetDir = void (*)(Obj, int32_t);
    auto get_inj = icall<GetInj>("UnityEngine.AudioSource::get_priority_Injected(System.IntPtr)");
    auto set_inj = icall<SetInj>("UnityEngine.AudioSource::set_priority_Injected(System.IntPtr,System.Int32)");
    auto get_dir = icall<GetDir>("UnityEngine.AudioSource::get_priority()");
    auto set_dir = icall<SetDir>("UnityEngine.AudioSource::set_priority(System.Int32)");
    if (!get_inj || !set_inj || !get_dir || !set_dir) {
        expect(false, "AudioSource priority icalls (Unity 6 _Injected and Unity 2020 direct) resolve");
        return;
    }

    // Null-handle safety.
    expect(get_inj(0) == 0, "get_priority_Injected(0) returns 0");
    set_inj(0, 16);
    expect(get_dir(nullptr) == 0, "get_priority(nullptr) returns 0");
    set_dir(nullptr, 16);

    auto* src = new audio::AudioSourceComponent();
    intptr_t native = reinterpret_cast<intptr_t>(src);
    Obj obj = reinterpret_cast<Obj>(&native);

    expect(get_inj(native) == 128 && get_dir(obj) == 128, "AudioSource.priority defaults to 128");
    set_inj(native, 16);
    expect(get_inj(native) == 16 && get_dir(obj) == 16, "set_priority_Injected round-trips via injected and direct");
    set_dir(obj, 224);
    expect(get_inj(native) == 224 && get_dir(obj) == 224, "direct set_priority round-trips via injected and direct");

    // Clamping to [0, 256].
    set_inj(native, 0);
    expect(get_inj(native) == 0, "priority 0 accepted at lower bound");
    set_inj(native, 256);
    expect(get_inj(native) == 256, "priority 256 accepted at upper bound");
    set_inj(native, -1);
    expect(get_inj(native) == 0, "negative priority clamps to 0");
    set_inj(native, std::numeric_limits<int32_t>::min());
    expect(get_inj(native) == 0, "INT32_MIN priority clamps to 0");
    set_inj(native, 257);
    expect(get_inj(native) == 256, "priority > 256 clamps to 256");
    set_inj(native, std::numeric_limits<int32_t>::max());
    expect(get_inj(native) == 256, "INT32_MAX priority clamps to 256");

    // Retired/destroyed native handle safety.
    retire_object(src);
    expect(get_inj(native) == 0 && get_dir(obj) == 0, "retired AudioSource priority getter returns 0");
    set_inj(native, 32);
    set_dir(obj, 32);
    flush_graveyard();
}

void test_offline_pcm_icalls(audio::Mixer& m) {
    using PlaySched = void (*)(intptr_t, double);
    using SetSched = void (*)(intptr_t, double);
    using SetF = void (*)(intptr_t, float);
    using SetI = void (*)(intptr_t, int32_t);
    using SetB = void (*)(intptr_t, bool);
    using StopFn = void (*)(intptr_t, bool);
    auto play_sched = icall<PlaySched>("UnityEngine.AudioSource::Play_Injected(System.IntPtr,System.Double)");
    auto set_start = icall<SetSched>("UnityEngine.AudioSource::SetScheduledStartTime_Injected(System.IntPtr,System.Double)");
    auto set_end = icall<SetSched>("UnityEngine.AudioSource::SetScheduledEndTime_Injected(System.IntPtr,System.Double)");
    auto set_pitch = icall<SetF>("UnityEngine.AudioSource::SetPitch_Injected(System.IntPtr,System.Single)");
    auto set_vol = icall<SetF>("UnityEngine.AudioSource::set_volume_Injected(System.IntPtr,System.Single)");
    auto set_loop = icall<SetB>("UnityEngine.AudioSource::set_loop_Injected(System.IntPtr,System.Boolean)");
    auto set_samples = icall<SetI>("UnityEngine.AudioSource::set_timeSamples_Injected(System.IntPtr,System.Int32)");
    auto set_time = icall<SetF>("UnityEngine.AudioSource::set_time_Injected(System.IntPtr,System.Single)");
    auto stop = icall<StopFn>("UnityEngine.AudioSource::Stop_Injected(System.IntPtr,System.Boolean)");
    if (!play_sched || !set_start || !set_end || !set_pitch || !set_vol || !set_loop || !set_samples || !set_time ||
        !stop) {
        expect(false, "offline PCM icalls resolve");
        return;
    }

    const int rate = m.rate();
    const int block = m.config().block;
    constexpr int kLen = 4096;
    std::vector<int16_t> pcm(size_t(kLen) * 2);
    for (int i = 0; i < kLen; i++) {
        pcm[size_t(i) * 2] = int16_t((i + 1) * 4);
        pcm[size_t(i) * 2 + 1] = int16_t(-pcm[size_t(i) * 2]);
    }
    auto clip = audio::ClipAudio::from_pcm16("icall_ramp", pcm, 2, rate);
    auto sample_l = [&](int idx) { return float(pcm[size_t(idx) * 2]) / 32768.0f; };

    auto* src = new audio::AudioSourceComponent();
    const auto h = reinterpret_cast<intptr_t>(src);
    src->clip_resolved = true;
    m.set_clip(src->source, clip);

    // 1. PlayScheduled + SetScheduledStartTime + SetScheduledEndTime via Unity icalls: sample-accurate window.
    const int64_t base = m.dsp_frames();
    const int64_t s_off = 317, e_off = 1483;
    play_sched(h, double(base + 800) / double(rate));
    set_start(h, double(base + s_off) / double(rate));
    set_end(h, double(base + e_off) / double(rate));
    std::vector<float> rendered;
    const int blocks = (int(e_off) + block * 2 - 1) / block;
    std::vector<float> tmp(size_t(block) * 2);
    for (int b = 0; b < blocks; b++) {
        m.render(tmp.data(), block);
        rendered.insert(rendered.end(), tmp.begin(), tmp.end());
    }
    int64_t bad_sched = 0;
    for (int64_t f = 0; f < int64_t(blocks) * block; f++) {
        const float want = (f >= s_off && f < e_off) ? sample_l(int(f - s_off)) : 0.0f;
        if (rendered[size_t(f) * 2] != want || rendered[size_t(f) * 2 + 1] != -want) bad_sched++;
    }
    expect(bad_sched == 0 && !m.is_playing(src->source),
           "AudioSource PlayScheduled/SetScheduledStartTime/SetScheduledEndTime icalls are sample-exact");

    // 2. Mid-playback seeking via set_timeSamples_Injected & set_time_Injected produces exact offline PCM.
    set_loop(h, true);
    set_vol(h, 1.0f);
    set_pitch(h, 1.0f);
    set_samples(h, 0);
    play_sched(h, 0.0);
    m.render(tmp.data(), block);  // frames [0..block-1]
    set_samples(h, 2000);
    m.render(tmp.data(), block);
    int64_t bad_seek = 0;
    for (int i = 0; i < block; i++) {
        const float want = sample_l((2000 + i) % kLen);
        if (tmp[size_t(i) * 2] != want || tmp[size_t(i) * 2 + 1] != -want) bad_seek++;
    }
    set_time(h, float(1200.0 / double(rate)));
    m.render(tmp.data(), block);
    for (int i = 0; i < block; i++) {
        const float want = sample_l((1200 + i) % kLen);
        if (tmp[size_t(i) * 2] != want || tmp[size_t(i) * 2 + 1] != -want) bad_seek++;
    }
    expect(bad_seek == 0, "AudioSource set_timeSamples and set_time mid-playback seeks produce bit-exact offline PCM");

    // 3. Pitch scaling via SetPitch_Injected (2.0x and 0.5x) produces accurate resampled PCM.
    stop(h, true);
    set_loop(h, false);
    set_samples(h, 0);
    set_pitch(h, 2.0f);
    play_sched(h, 0.0);
    m.render(tmp.data(), block);
    int64_t bad_pitch2 = 0;
    for (int i = 0; i < block; i++) {
        const float want = sample_l(i * 2);
        if (tmp[size_t(i) * 2] != want || tmp[size_t(i) * 2 + 1] != -want) bad_pitch2++;
    }
    stop(h, true);
    set_samples(h, 0);
    set_pitch(h, 0.5f);
    play_sched(h, 0.0);
    m.render(tmp.data(), block);
    double max_pitch_half_err = 0.0;
    for (int i = 0; i < block; i++) {
        const double want = (0.5 * double(i) + 1.0) * 4.0 / 32768.0;
        max_pitch_half_err = std::max(max_pitch_half_err, std::fabs(double(tmp[size_t(i) * 2]) - want));
        max_pitch_half_err = std::max(max_pitch_half_err, std::fabs(double(tmp[size_t(i) * 2 + 1]) + want));
    }
    expect(bad_pitch2 == 0 && max_pitch_half_err < 1e-6,
           "AudioSource SetPitch_Injected (2.0x and 0.5x) produces exact offline resampled PCM");

    stop(h, true);
    retire_object(src);
    flush_graveyard();
}

int run_priority_virtualization() {
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    radical::test::set_env("RADICAL_AUDIO_RATE", "48000");
    radical::test::set_env("RADICAL_AUDIO_REAL_VOICES", "1");

    using SetI = void (*)(intptr_t, int32_t);
    using GetI = int32_t (*)(intptr_t);
    using SetF = void (*)(intptr_t, float);
    using SetB = void (*)(intptr_t, bool);
    using PlayHelper = void (*)(intptr_t, uint64_t);
    using StopFn = void (*)(intptr_t, bool);

    auto set_prio = icall<SetI>("UnityEngine.AudioSource::set_priority_Injected(System.IntPtr,System.Int32)");
    auto get_prio = icall<GetI>("UnityEngine.AudioSource::get_priority_Injected(System.IntPtr)");
    auto set_vol = icall<SetF>("UnityEngine.AudioSource::set_volume_Injected(System.IntPtr,System.Single)");
    auto set_loop = icall<SetB>("UnityEngine.AudioSource::set_loop_Injected(System.IntPtr,System.Boolean)");
    auto play_helper = icall<PlayHelper>("UnityEngine.AudioSource::PlayHelper_Injected(System.IntPtr,System.UInt64)");
    auto stop = icall<StopFn>("UnityEngine.AudioSource::Stop_Injected(System.IntPtr,System.Boolean)");
    if (!set_prio || !get_prio || !set_vol || !set_loop || !play_helper || !stop) {
        expect(false, "priority virtualization icalls resolve");
        return 1;
    }

    audio::Mixer* m = audio::mixer();
    if (!m || m->config().real_voices != 1) {
        expect(false, "null mixer starts with real_voices = 1");
        return 1;
    }

    const int rate = m->rate();
    const int frames = m->config().block;
    auto clip = audio::ClipAudio::from_pcm16("dc_half", std::vector<int16_t>(size_t(rate), 16384), 1, rate);

    auto* quiet_src = new audio::AudioSourceComponent();
    auto* loud_src = new audio::AudioSourceComponent();
    const auto quiet_h = reinterpret_cast<intptr_t>(quiet_src);
    const auto loud_h = reinterpret_cast<intptr_t>(loud_src);
    quiet_src->clip_resolved = true;
    loud_src->clip_resolved = true;
    m->set_clip(quiet_src->source, clip);
    m->set_clip(loud_src->source, clip);
    set_loop(quiet_h, true);
    set_loop(loud_h, true);
    set_vol(quiet_h, 0.2f);   // 0.5 * 0.2 = 0.10
    set_vol(loud_h, 0.8f);    // 0.5 * 0.8 = 0.40
    set_prio(quiet_h, 16);    // higher priority despite being 4x quieter
    set_prio(loud_h, 128);    // default priority

    play_helper(quiet_h, 0);
    play_helper(loud_h, 0);

    std::vector<float> buf(size_t(frames) * 2, 0.0f);
    auto settled_sample = [&]() {
        m->render(buf.data(), frames);
        m->render(buf.data(), frames);
        return buf[(size_t(frames) - 1) * 2];
    };

    const float v_high_prio_quiet = settled_sample();
    expect(std::fabs(v_high_prio_quiet - 0.10f) < 0.002f,
           "with real_voices=1, quiet priority=16 voice stays real over louder priority=128 voice");

    // Live priority demotion on playing voice immediately swaps which voice gets the real slot.
    set_prio(quiet_h, 224);
    expect(get_prio(quiet_h) == 224, "live priority demotion reads back 224");
    const float v_demoted = settled_sample();
    expect(std::fabs(v_demoted - 0.40f) < 0.002f,
           "live demotion to priority=224 immediately promotes louder priority=128 voice to real");

    // Equal priority breaks ties by audibility (louder voice stays real).
    set_prio(quiet_h, 128);
    const float v_tied = settled_sample();
    expect(std::fabs(v_tied - 0.40f) < 0.002f,
           "equal priority=128 keeps louder voice real");

    // Live priority promotion restores the quieter high-priority voice to real.
    set_prio(quiet_h, 16);
    const float v_promoted = settled_sample();
    expect(std::fabs(v_promoted - 0.10f) < 0.002f,
           "live promotion back to priority=16 restores quiet voice to real");

    stop(quiet_h, true);
    stop(loud_h, true);
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "priority-virtualization") == 0) return run_priority_virtualization();
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_AUDIO_CLOCK", "frames");
    radical::test::set_env("RADICAL_AUDIO_RATE", "48000");
    radical::test::set_env("RADICAL_AUDIO_REVERB", "full");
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
    if (argc == 2 && std::strcmp(argv[1], "bench") == 0) {
        benchmark_audio(*m);
        audio::shutdown();
        return 0;
    }
    test_spatial_lifetime(*m);
    test_source_filters(*m);
    test_distortion(*m);
    test_zone(*m, argc, argv);
    test_spatial(*m);
    test_panning(*m);
    test_priority_icalls();
    test_offline_pcm_icalls(*m);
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

    // AudioSource.mute (Unity 6 injected + Unity 2020 direct) silences mixed output and restores on unmute.
    {
        auto get_mute = icall<bool (*)(intptr_t)>("UnityEngine.AudioSource::get_mute_Injected(System.IntPtr)");
        auto set_mute = icall<void (*)(intptr_t, bool)>("UnityEngine.AudioSource::set_mute_Injected(System.IntPtr,System.Boolean)");
        auto get_mute_direct = icall<bool (*)(Il2CppObject*)>("UnityEngine.AudioSource::get_mute()");
        auto set_mute_direct = icall<void (*)(Il2CppObject*, bool)>("UnityEngine.AudioSource::set_mute(System.Boolean)");
        expect(get_mute && set_mute && get_mute_direct && set_mute_direct, "AudioSource.mute icalls resolve");
        if (get_mute && set_mute && get_mute_direct && set_mute_direct) {
            intptr_t tone_native = tone_self;
            auto* tone_obj = reinterpret_cast<Il2CppObject*>(&tone_native);
            expect(!get_mute(tone_self) && !get_mute_direct(tone_obj), "AudioSource.mute defaults to false");
            set_mute_direct(tone_obj, true);
            expect(get_mute(tone_self) && get_mute_direct(tone_obj), "direct set_mute updates mute state");
            const float v_muted = tail_sample();
            expect(std::fabs(v_muted) < 1e-6f, "AudioSource.mute=true silences mixed output");
            set_mute(tone_self, false);
            expect(!get_mute(tone_self) && !get_mute_direct(tone_obj), "injected set_mute clears mute state");
            const float v_unmuted = tail_sample();
            expect(std::fabs(v_unmuted - ceil_m12) < 0.005f, "AudioSource.mute=false restores mixed output");
        }
    }

    // AudioSource.time getter (Unity 6 injected + Unity 2020 direct) matches set_time / position.
    {
        auto set_t = icall<void (*)(intptr_t, float)>(
            "UnityEngine.AudioSource::set_time_Injected(System.IntPtr,System.Single)");
        auto get_t = icall<float (*)(intptr_t)>("UnityEngine.AudioSource::get_time_Injected(System.IntPtr)");
        auto get_t_direct = icall<float (*)(Il2CppObject*)>("UnityEngine.AudioSource::get_time()");
        expect(set_t && get_t && get_t_direct, "AudioSource.get_time icalls resolve");
        if (set_t && get_t && get_t_direct) {
            set_t(tone_self, 0.25f);
            const float t_inj = get_t(tone_self);
            intptr_t tone_native = tone_self;
            const float t_dir = get_t_direct(reinterpret_cast<Il2CppObject*>(&tone_native));
            expect(std::fabs(t_inj - 0.25f) < 0.002f && std::fabs(t_dir - 0.25f) < 0.002f,
                   "AudioSource.get_time returns playback time in seconds");
            expect(get_t(0) == 0.0f, "AudioSource.get_time on null handle returns 0");

            // Deferred clip with known declared length: seeking past end clamps get_time to (length - 1) / rate.
            auto* def_known = new audio::AudioSourceComponent();
            def_known->clip_resolved = true;
            m->set_clip(def_known->source,
                        audio::ClipAudio::deferred("def_known", audio::LoadType::Streaming, 1, 1000, 1000,
                                                   [](std::string*, double*) { return nullptr; }));
            set_t(reinterpret_cast<intptr_t>(def_known), 5.0f);
            expect(std::fabs(get_t(reinterpret_cast<intptr_t>(def_known)) - 0.999f) < 0.002f,
                   "AudioSource.get_time clamps known-length deferred clip to duration");

            // Deferred clip with unknown declared length (0): seeking stays unclamped until stream opens.
            auto* def_unknown = new audio::AudioSourceComponent();
            def_unknown->clip_resolved = true;
            m->set_clip(def_unknown->source,
                        audio::ClipAudio::deferred("def_unknown", audio::LoadType::Streaming, 1, 1000, 0,
                                                   [](std::string*, double*) { return nullptr; }));
            set_t(reinterpret_cast<intptr_t>(def_unknown), 2.5f);
            expect(std::fabs(get_t(reinterpret_cast<intptr_t>(def_unknown)) - 2.5f) < 0.002f,
                   "AudioSource.get_time leaves unknown-length deferred stream unclamped");
        }
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}
