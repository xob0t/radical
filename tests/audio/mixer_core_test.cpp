// Core audio mixer, playback, scheduling, FSB5 validation, Vorbis setup, and output recovery tests.
#include "mixer_test_common.h"
#include "sample_kernels_test.h"
#include "three_band_eq_test.h"
#include "audio/fp_flush.h"
#include "audio/reverb.h"

namespace {

using namespace radical::audio_test;

void test_play_scheduled_intro_loop() {
    std::printf("PlayScheduled intro then loop:\n");
    for (int rate : {44100, 48000}) {
        const int clip_rate = 44100;
        const int64_t L = 100003, Lloop = 50021;
        Rig rig(rate);
        rig.run(4096);  // the clock is somewhere
        auto intro = ramp_clip("intro", int(L), clip_rate, 0);
        auto loop = ramp_clip("loop", int(Lloop), clip_rate, 7);
        auto intro_s = sine_clip("intro sine", 0, L, clip_rate, 441.3);
        auto loop_s = sine_clip("loop sine", L, Lloop, clip_rate, 441.3);
        const bool exact = rate == clip_rate;
        Source a, b;
        a.clip = exact ? intro : intro_s;
        b.clip = exact ? loop : loop_s;
        b.loop = true;
        const double dsp = rig.mixer.dsp_time();
        const float length = float(double(L) / clip_rate);  // AudioClip.length is a float
        rig.mixer.play(a, Mixer::When::AtDsp, dsp + 0.5);
        rig.mixer.play(b, Mixer::When::AtDsp, double(length) + (dsp + 0.5));
        check(rig.mixer.is_playing(a) && rig.mixer.is_playing(b), "%d Hz: isPlaying is true for scheduled sources", rate);
        const int64_t base = int64_t(rig.out.size() / 2);
        const int64_t s0 = std::llround((dsp + 0.5) * rate);
        const int64_t join = std::llround((double(length) + dsp + 0.5) * rate);
        rig.run(int64_t(double(L + 2 * Lloop) * rate / clip_rate) + rate);
        (void)base;
        if (exact) {
            int64_t bad = 0;
            for (int64_t i = 0; i < L; i++)
                if (rig.l(s0 + i) != s16((int(i) % 30000) + 1) || rig.r(s0 + i) != -s16((int(i) % 30000) + 1)) bad++;
            check(bad == 0 && rig.l(s0 - 1) == 0, "44100 Hz: intro starts at dsp frame %lld exactly, all %lld frames bit-exact",
                  (long long)s0, (long long)L);
            check(join == s0 + L, "44100 Hz: loop scheduled at frame %lld = intro start + %lld", (long long)join,
                  (long long)(join - s0));
            for (int64_t i = 0; i < 2 * Lloop; i++)
                if (rig.l(join + i) != s16(int((i % Lloop + 7) % 30000) + 1)) bad++;
            check(bad == 0, "44100 Hz: loop follows with no gap or overlap, and wraps bit-exactly twice");
        } else {
            // Resampled: compare with the ideal continuous sine at the output rate.
            double worst = 0;
            int64_t span = int64_t(double(L + Lloop) * rate / clip_rate) - 4;
            for (int64_t i = 4; i < span; i++) {
                double t = double(i) / rate;
                double ideal = std::sin(2 * kPi * 441.3 * t) * 16000.0 / 32768.0;
                worst = std::max(worst, std::fabs(double(rig.l(s0 + i)) - ideal));
            }
            double at_join = 0;
            for (int64_t i = join - s0 - 8; i < join - s0 + 8; i++) {
                double ideal = std::sin(2 * kPi * 441.3 * double(i) / rate) * 16000.0 / 32768.0;
                at_join = std::max(at_join, std::fabs(double(rig.l(s0 + i)) - ideal));
            }
            check(worst < 0.01 && at_join < 0.01,
                  "48000 Hz: intro+loop match one continuous sine within %.4f (%.4f around the join at +%lld)", worst,
                  at_join, (long long)(join - s0));
        }
        check(!rig.mixer.is_playing(a) && rig.mixer.is_playing(b), "%d Hz: intro ended (isPlaying false), loop plays", rate);
    }
}

void test_fast_resampling(bool frame_driven) {
    // One Doppler spike can exhaust the 4096-frame PCM ring before a 1024-frame output block ends.
    // Back at normal speed the cursor must still match the ramp, including across a loop.
    Rig rig(frame_driven ? Rig::cfg(48000, 32, 512) : RtRig::cfg(48000));
    Source s;
    constexpr int length = 7001;
    s.clip = ramp_clip("fast", length, 48000, 0);
    s.loop = true;
    s.doppler = 6;
    rig.mixer.play(s);
    check(wait_for([&] { return s.stream && s.stream->opened(); }), "PCM opened before rendering");
    rig.run(1024);
    s.doppler = 1;
    rig.mixer.update_params(s);
    rig.run(1024);
    int bad = 0;
    for (int i = 0; i < 2048; i++) {
        const int frame = i < 1024 ? i * 6 : 6144 + i - 1024;
        const float expected = s16(frame % length + 1);
        if (rig.l(i) != expected || rig.r(i) != -expected) bad++;
    }
    const auto underruns = rig.mixer.stats().underruns.load();
    check(!bad && !underruns, "6x then 1x PCM loop (%s): %d mismatched stereo frames, %llu underruns",
          frame_driven ? "frame-driven" : "real-time", bad, (unsigned long long)underruns);
}

void test_fast_vorbis() {
    // In frame-driven mode even compressed streams are filled synchronously. Force two refills
    // inside the first block, then check the natural end in the second.
    auto cfg = Rig::cfg(44100, 32, 512);
    cfg.memory_buffer_ms = 250;
    Rig rig(cfg);
    constexpr int length = 30000;
    auto bank = std::make_shared<MemoryBytes>(make_vorbis_bank(length, 0, nullptr));
    std::string error;
    auto clip = ClipAudio::load("fast Vorbis", bank, LoadType::CompressedInMemory, &error);
    const auto ref = clip ? decode_all(*clip, 0) : std::vector<float>();
    Source s;
    s.pitch = 3;
    s.doppler = 8;
    rig.mixer.play_one_shot(s, clip, 1);
    rig.run(2048);
    bool exact = ref.size() >= 2 * length;
    for (int i = 0; exact && i < 2048; i++) {
        const int frame = 24 * i;
        exact = rig.l(i) == (frame < length ? ref[2 * frame] : 0) &&
                rig.r(i) == (frame < length ? ref[2 * frame + 1] : 0);
    }
    check(exact && !rig.mixer.is_playing(s) && !rig.mixer.stats().underruns.load(),
          "24x frame-driven Vorbis matches the decoded reference and ends on time");
}

void test_play_stop_position() {
    std::printf("Play, isPlaying, Stop, time:\n");
    Rig rig(44100);
    auto c = ramp_clip("c", 5000, 44100, 100);
    Source s;
    s.clip = c;
    check(!rig.mixer.is_playing(s), "not playing before Play");
    rig.mixer.play(s);
    check(rig.mixer.is_playing(s), "isPlaying right after Play, before any mixing");
    rig.run(1024);
    check(rig.l(0) == s16(101) && rig.l(1023) == s16(1124), "Play starts on the next block, first sample exact");
    rig.run(4096);
    check(!rig.mixer.is_playing(s), "isPlaying false after the clip ended");
    check(rig.l(4999) == s16(5100) && rig.l(5000) == 0, "last sample at frame 4999, silence after");
    rig.mixer.set_position(s, 2000);  // time while stopped: where the next Play starts
    rig.mixer.play(s);
    rig.run(1024);
    check(rig.l(5120) == s16(2101), "time set before Play: starts at frame 2000");
    rig.mixer.stop(s);
    check(!rig.mixer.is_playing(s), "isPlaying false right after Stop");
    rig.run(1024);
    check(rig.l(6144) == 0 && rig.l(7167) == 0, "Stop silences from the next block");
}

void test_play_one_shot() {
    std::printf("PlayOneShot:\n");
    Rig rig(44100);
    auto c = ramp_clip("c", 3000, 44100, 0);
    Source s;
    rig.mixer.play_one_shot(s, c, 0.5f);
    check(rig.mixer.is_playing(s), "isPlaying true for a queued one-shot");
    rig.mixer.play_one_shot(s, c, 0.5f);
    rig.run(1024);
    check(std::fabs(rig.l(10) - s16(11)) < 1e-6f, "two one-shots at 0.5 sum to the clip");
    check(rig.mixer.is_playing(s), "isPlaying true while one-shots play");
    rig.mixer.stop(s);
    check(!rig.mixer.is_playing(s), "Stop() stops one-shots (isPlaying false at once)");
    rig.run(1024);
    check(rig.l(1100) == 0, "and silences them");
    rig.mixer.play_one_shot(s, c, 1.0f);
    rig.run(4096);
    check(!rig.mixer.is_playing(s), "isPlaying false after a one-shot ends");
}

void test_pause_loop_params_listener_delayed() {
    std::printf("Pause, loop, volume, pan, listener, scheduled end, PlayDelayed:\n");
    Rig rig(44100);
    auto c = ramp_clip("c", 1000, 44100, 0);
    Source s;
    s.clip = c;
    s.loop = true;
    rig.mixer.play(s);
    rig.run(1024);
    check(rig.l(999) == s16(1000) && rig.l(1000) == s16(1), "loop wraps from the last frame to the first");
    rig.mixer.pause(s);
    check(!rig.mixer.is_playing(s), "isPlaying false while paused");
    rig.run(1024);
    check(rig.l(1500) == 0, "paused: silent");
    rig.mixer.unpause(s);
    rig.run(1024);
    check(rig.l(2048) == s16(25), "unpause resumes where it paused (frame 24 of the loop)");
    s.volume = 0.5f;
    s.pan = 1.0f;
    rig.mixer.update_params(s);
    rig.run(1024);
    check(rig.l(3072 + 100) == 0 && std::fabs(rig.r(3072 + 100) + 0.5f * s16((3072 + 100 - 1024) % 1000 + 1)) < 1e-6f,
          "pan 1 silences the left, volume 0.5 halves the right (after the ramp)");
    rig.mixer.set_listener_volume(0.0f);
    rig.run(1024);
    check(rig.r(4096 + 200) == 0, "AudioListener.volume 0 silences the mix");
    rig.mixer.set_listener_volume(1.0f);
    rig.mixer.set_scheduled_end(s, double(6000) / 44100);
    rig.run(4096);
    check(rig.r(5999) != 0 && rig.r(6000) == 0 && !rig.mixer.is_playing(s),
          "SetScheduledEndTime stops at the exact frame, isPlaying false");
    Source d;
    d.clip = c;
    const int64_t now = rig.mixer.dsp_frames();
    rig.mixer.play(d, Mixer::When::AfterSeconds, 0.01);
    rig.run(2048);
    const int64_t at = now + 441;
    check(rig.l(at - 1) == 0 && rig.l(at) == s16(1), "PlayDelayed(0.01) starts 441 frames after the call");
}

void test_zone_send() {
    constexpr int rate = 48000;
    for (bool off : {false, true}) {
        auto config = Rig::cfg(rate, 32, 512);
        config.reverbs_off = off;
        Rig rig(config);
        Source source;
        source.zone_send = .5f;
        source.filters.distortion = .5f;
        ReverbParams room;
        room.independent_levels = true;
        room.dry_db = -100;
        room.wet_db = -10;
        room.early_delay_ms = 100;
        rig.mixer.set_zone(&room);
        auto impulse = ClipAudio::from_pcm16("impulse", std::vector<int16_t>{4096, 0}, 1, rate);
        rig.mixer.play_one_shot(source, impulse, .5f);
        rig.mixer.play_one_shot(source, impulse, .5f);
        rig.out.resize(16384);
        {
            TrackHeap heap;
            rig.mixer.render(rig.out.data(), 8192);
            check(heap.allocs() == 0 && heap.frees() == 0, "zone return mixes without heap traffic");
        }
        check(std::abs(rig.l(0) - .3f) < 2e-6f, "zone send preserves distorted one-shots");
        check(off ? rig.l(4799) == 0 : std::abs(rig.l(4799)) > 1e-6f,
              "an enabled zone rings after the voices finish, and reverb off stays dry");
        rig.mixer.set_zone(nullptr);
        {
            TrackHeap heap;
            rig.mixer.render(rig.out.data(), 8192);
            check(heap.allocs() == 0 && heap.frees() == 0, "zone teardown returns buffers to the main thread");
        }
        check(std::all_of(rig.out.begin(), rig.out.end(), [](float v) { return v == 0; }),
              "removing a zone clears its tail");
    }
}

void test_three_band_eq() {
    const int response = three_band_eq_response();
    check(response == 0, "three-band EQ response (failure code %d)", response);

    // A pooled source can change tracks. Enable and clear the EQ on an already
    // playing voice, and verify the low band operates before distortion.
    Rig rig(48000);
    Source s;
    s.clip = ClipAudio::from_pcm16("dc", std::vector<int16_t>(8192, 4096), 1, 48000);
    s.filters.distortion = .5f;
    rig.mixer.play(s);
    rig.run(1024);
    s.filters.eq = ThreeBandEqParams::from_db(-6.0206f, 0, -12, 375, 3750, 1);
    rig.mixer.update_params(s);
    rig.run(4096);
    s.filters.eq = {};
    rig.mixer.update_params(s);
    rig.run(1024);
    check(std::abs(rig.l(5000) - 1.f / 6.f) < 2e-5f, "EQ halves DC before distortion (got %g)", double(rig.l(5000)));
    check(std::abs(rig.l(900) - .3f) < 2e-5f && rig.l(6000) == rig.l(900), "reset clears EQ and leaves distortion");

    // Seek away from a nonzero segment, or discard it while the clock advances
    // without decoding. Neither may carry old integrator values into silence.
    for (bool seek : {true, false}) {
        MixerConfig cfg = Rig::cfg(48000, 2, 4);
        cfg.frame_driven = seek;
        Rig cut(cfg);
        Source input;
        std::vector<int16_t> data(16384);
        std::fill_n(data.begin(), 4096, 4096);
        input.clip = ClipAudio::from_pcm16("cut", std::move(data), 1, 48000);
        input.filters.eq = ThreeBandEqParams::from_db(0, -80, -80, 150, 3000, 1);
        cut.mixer.play(input);
        cut.run(2048);
        check(std::abs(cut.l(2000) - .125f) < 1e-4f, "EQ established DC before discontinuity");
        if (seek) {
            cut.mixer.pause(input);
            cut.run(1024);
            input.priority = 1;
            cut.mixer.update_params(input);
            cut.mixer.unpause(input);
            cut.run(1024);
            check(std::abs(cut.l(3072) - .125f) < 1e-4f, "pause and parameter update preserve EQ history");
            cut.mixer.set_position(input, 8192);
        } else {
            input.mute = true;
            cut.mixer.update_params(input);
            cut.run(6144);
            input.mute = false;
            cut.mixer.update_params(input);
        }
        const size_t from = cut.out.size();
        cut.run(1024);
        check(std::all_of(cut.out.begin() + from, cut.out.end(), [](float v) { return v == 0; }),
              "EQ clears after %s", seek ? "seek" : "silent skip");
    }
}

void test_distortion_mix() {
    constexpr int rate = 48000;
    auto clip = ClipAudio::from_pcm16("dc", std::vector<int16_t>(4096, 4096), 1, rate);
    Rig rig(rate, 3, 4);
    Source a, b;
    a.filters.distortion = .5f;
    b.filters.distortion = .25f;
    b.priority = 0;
    rig.mixer.play_one_shot(a, clip, .5f);
    rig.mixer.play_one_shot(b, clip, 1);
    rig.mixer.play_one_shot(a, clip, .25f);  // virtual
    rig.mixer.play_one_shot(a, clip, .5f);
    rig.out.resize(4096);
    {
        TrackHeap heap;
        rig.mixer.render(rig.out.data(), 2048);
        check(heap.allocs() == 0 && heap.frees() == 0, "distorted sources mix without heap traffic");
    }
    check(std::abs(rig.l(0) - .4923077f) < 2e-6f && std::abs(rig.r(2047) - .4923077f) < 2e-6f,
          "distortion groups overlapping shots by source and respects virtual voice priority");

    // DistortionProbe.cs: sixth sample after a 1/16 to 1/8 step at 48 kHz.
    for (bool after : {false, true}) {
        Rig edge(rate);
        Source s;
        std::vector<int16_t> steps(1024, 4096);
        std::fill_n(steps.begin(), 768, 2048);
        s.clip = ClipAudio::from_pcm16("step", std::move(steps), 1, rate);
        s.filters.distortion = .5f;
        s.filters.low_hz = 1000;
        s.filters.low_after = after;
        edge.mixer.play(s);
        edge.run(1024);
        const float want = after ? .1677534f : .1678727f;
        check(std::abs(edge.l(773) - want) < 2e-5f, "low-pass %s distortion at the step (got %.7f)",
              after ? "after" : "before", double(edge.l(773)));
    }
}

void test_voice_limits() {
    std::printf("Voice limits:\n");
    Rig rig(44100, 4, 6);
    auto c = ramp_clip("c", 20000, 44100, 0);
    std::vector<Source> s(8);
    for (int i = 0; i < 8; i++) {
        s[i].clip = c;
        s[i].priority = i < 2 ? 0 : 128;
        rig.mixer.play(s[i]);
    }
    rig.run(1024);
    check(std::fabs(rig.l(100) - 4 * s16(101)) < 1e-5f, "4 real voices sound, the rest are virtual");
    int playing = 0;
    for (auto& x : s) playing += rig.mixer.is_playing(x);
    check(playing == 6, "past 6 virtual voices the lowest stop: %d of 8 still playing", playing);
    check(rig.mixer.is_playing(s[0]) && rig.mixer.is_playing(s[1]), "priority 0 voices kept");

    // Live priority updates via update_params() immediately re-rank real vs virtual voices.
    Rig live(48000, 1, 4);
    auto dc = ClipAudio::from_pcm16("dc", std::vector<int16_t>(48000, 16384), 1, 48000);
    Source quiet_hi, loud_mid;
    quiet_hi.clip = loud_mid.clip = dc;
    quiet_hi.loop = loud_mid.loop = true;
    quiet_hi.volume = 0.2f;   // 0.10
    loud_mid.volume = 0.8f;   // 0.40
    quiet_hi.priority = 16;
    loud_mid.priority = 128;
    live.mixer.play(quiet_hi);
    live.mixer.play(loud_mid);
    live.run(2048);
    check(std::fabs(live.l(live.out.size() / 2 - 1) - 0.10f) < 0.002f,
          "live priority: quiet priority 16 stays real over loud 128");
    quiet_hi.priority = 224;
    live.mixer.update_params(quiet_hi);
    live.run(2048);
    check(std::fabs(live.l(live.out.size() / 2 - 1) - 0.40f) < 0.002f,
          "live priority: demoting to 224 promotes loud 128 to real");
    quiet_hi.priority = 16;
    live.mixer.update_params(quiet_hi);
    live.run(2048);
    check(std::fabs(live.l(live.out.size() / 2 - 1) - 0.10f) < 0.002f,
          "live priority: promoting back to 16 restores quiet voice");
}

void test_realtime_in_memory_stream() {
    std::printf("Streams fed by a decoder thread (real-time mode):\n");
    MixerConfig cfg;
    cfg.rate = 44100;
    cfg.frame_driven = false;
    Mixer m(cfg);
    auto c = ramp_clip("c", 200000, 44100, 3);
    Source s;
    s.clip = c;
    m.play(s);
    // The streamer/mem_worker opens the voice's stream (a Play reads nothing itself): once it has,
    // the mixer fills it. Wait deterministically instead of sleeping a fixed interval.
    check(wait_for([&] { return s.stream && s.stream->opened(); }), "in-memory stream opens on worker");
    std::vector<float> out(200000 * 2 + 4096);
    for (int at = 0; at < 200000; at += 512) m.render(&out[size_t(at) * 2], 512);
    int64_t bad = 0;
    for (int64_t i = 0; i < 199000; i++)
        if (out[size_t(2 * i)] != s16(int((i + 3) % 30000) + 1)) bad++;
    check(bad == 0, "in-memory clip plays bit-exactly with the mixer filling its own stream");
}

void test_fsb5_bad_banks() {
    std::printf("FSB5 parsing of bad banks:\n");
    std::string why;
    bool r = parses(make_bank({}), &why);
    check(r, "a well-formed stereo bank parses (%s)", why.c_str());
    BankSpec b;
    b.channel_chunk = 9;
    r = parses(make_bank(b), &why);
    check(!r, "a channels chunk of 9 is rejected (%s)", why.c_str());
    b.channel_chunk = 200;
    r = parses(make_bank(b), &why);
    check(!r, "a channels chunk of 200 is rejected (%s)", why.c_str());
    BankSpec v0;
    v0.version0 = true;
    v0.sample_headers = 0;
    std::vector<uint8_t> bank0 = make_bank(v0);
    bank0.resize(0x40);  // nothing past the version-0 header
    Fsb5Sound s;
    std::string err;
    size_t need = 0;
    r = parse_fsb5(bank0.data(), bank0.size(), bank0.size(), s, &err, &need);
    check(!r,
          "a version-0 bank of 0x40 bytes with sample_headers 0 is rejected without reading past it (%s)", err.c_str());
    BankSpec off;
    off.offset = 64;
    off.declared_data = 32;  // the sound starts past the data section
    r = parses(make_bank(off), &why);
    check(!r, "a sound offset past the declared data is rejected (%s)", why.c_str());
    BankSpec big;
    big.declared_data = 1 << 20;  // data section larger than the bank
    r = parses(make_bank(big), &why);
    check(!r, "a data section past the end of the bank is rejected (%s)", why.c_str());
    BankSpec dang;
    dang.dangling_chunk = true;
    r = parses(make_bank(dang), &why);
    check(!r, "an extra-chunk flag with no chunk is rejected (%s)", why.c_str());
    check(!ClipAudio::from_pcm16("x", std::vector<int16_t>(90), 9, 44100) &&
              !ClipAudio::from_pcm16("x", std::vector<int16_t>(90), 0, 44100),
          "PCM clips with 0 or 9 channels are refused");
    // Eight channels is the most: it loads and downmixes all 8 channels (7.1 SMPTE) to stereo.
    BankSpec eight;
    eight.channels = 8;
    eight.channel_chunk = 8;
    std::vector<int16_t> pcm;
    auto bytes = std::make_shared<MemoryBytes>(make_bank(eight, &pcm));
    auto clip = ClipAudio::load("eight", bytes, LoadType::CompressedInMemory, &err);
    check(clip && clip->channels() == 8, "an 8-channel bank loads");
    if (clip) {
        Rig rig(44100);
        Source src;
        src.clip = clip;
        rig.mixer.play(src);
        rig.run(1024);
        constexpr float kInvSqrt2 = 0.7071067811865475f;
        const float want_l =
            s16(pcm[5 * 8 + 0]) + kInvSqrt2 * (s16(pcm[5 * 8 + 2]) + s16(pcm[5 * 8 + 4]) + s16(pcm[5 * 8 + 6]));
        const float want_r =
            s16(pcm[5 * 8 + 1]) + kInvSqrt2 * (s16(pcm[5 * 8 + 2]) + s16(pcm[5 * 8 + 5]) + s16(pcm[5 * 8 + 7]));
        check(std::fabs(rig.l(5) - want_l) < 1e-5f && std::fabs(rig.r(5) - want_r) < 1e-5f,
              "and downmixes all 8 channels (7.1 BS.775) to stereo");
    }

    // 4b. FSB5 header_end overflow check (sample_headers = 0xfffffff0 wraps base + sample_headers on 32-bit
    // and exceeds bank_size on 64-bit).
    {
        BankSpec wrap;
        wrap.sample_headers = 0xfffffff0u;
        std::vector<uint8_t> bank = make_bank(wrap);
        bank.resize(0x48);  // 0x3c + 8 + 4; on 32-bit 0x3c + 0xfffffff0 wraps to 0x2c < 0x48
        Fsb5Sound s;
        std::string err;
        size_t need = 12345;
        const bool ok = parse_fsb5(bank.data(), bank.size(), bank.size(), s, &err, &need);
        check(!ok && need == 0,
              "4b: FSB5 sample_headers=0xfffffff0 rejected without wrap or bogus need (ok=%d, need=%llu, err=%s)",
              int(ok), (unsigned long long)need, err.c_str());
    }
}

// The Vorbis headers packed from an encoder setup alone (vorbis_setup.c) are libvorbis's own, as
// vorbis_analysis_init and vorbis_analysis_headerout make them.
void vorbis_setup_tests() {
    std::printf("Vorbis setup headers without the encoder's state:\n");
    int same = 0, total = 0;
    for (int ch : {1, 2, 6})
        for (int rate : {22050, 32000, 44100, 48000})
            for (int qi : {100, 70, 40, 10, -10}) {
                vorbis_info vi;
                vorbis_info_init(&vi);
                if (vorbis_encode_init_vbr(&vi, ch, rate, float(qi) / 100.0f) != 0) {
                    vorbis_info_clear(&vi);
                    continue;
                }
                total++;
                RadicalVorbisHeaders h;
                vorbis_dsp_state vd;
                vorbis_comment vc;
                vorbis_comment_init(&vc);
                ogg_packet id, comment, setup;
                if (radical_vorbis_headers(&vi, &h) && vorbis_analysis_init(&vd, &vi) == 0) {
                    if (vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup) == 0 && id.bytes == h.ident_bytes &&
                        comment.bytes == h.comment_bytes && setup.bytes == h.setup_bytes &&
                        std::memcmp(id.packet, h.ident, size_t(id.bytes)) == 0 &&
                        std::memcmp(comment.packet, h.comment, size_t(comment.bytes)) == 0 &&
                        std::memcmp(setup.packet, h.setup, size_t(setup.bytes)) == 0)
                        same++;
                    vorbis_dsp_clear(&vd);
                    radical_vorbis_headers_free(&h);
                }
                vorbis_comment_clear(&vc);
                vorbis_info_clear(&vi);
            }
    check(total > 0 && same == total, "%d of %d encoder setups (1, 2, 6 channels; 22.05-48 kHz; quality -0.1 to 1) pack "
          "the same three headers as through vorbis_analysis_init", same, total);
}

void test_vorbis_setup_quality_search() {
    // 6d. Vorbis setup search finds Unity's default 0.70, 1.00, 0.50, 0.00, -0.10, and off-grid 0.73.
    int matched = 0, tested = 0;
    for (int qi : {70, 100, 50, 0, -10, 73}) {
        vorbis_info vi;
        vorbis_info_init(&vi);
        if (vorbis_encode_init_vbr(&vi, 2, 44100, float(qi) / 100.0f) != 0) {
            vorbis_info_clear(&vi);
            continue;
        }
        RadicalVorbisHeaders h;
        if (radical_vorbis_headers(&vi, &h)) {
            tested++;
            const uint32_t crc = crc32(h.setup, size_t(h.setup_bytes));
            auto found = vorbis_headers(2, 44100, crc);
            if (found && found->setup.size() == size_t(h.setup_bytes) &&
                std::memcmp(found->setup.data(), h.setup, size_t(h.setup_bytes)) == 0)
                matched++;
            radical_vorbis_headers_free(&h);
        }
        vorbis_info_clear(&vi);
    }
    check(tested == 6 && matched == 6,
          "6d: Vorbis setup search matches common (0.7, 1.0, ...) and off-grid (0.73) qualities (%d/%d)",
          matched, tested);
}

void test_audio_source_time_validation() {
    // 4a. AudioSource.time validation: reject non-finite / negative, clamp huge finite floats to INT64_MAX.
    int64_t f = -1;
    const bool rej_inf = !seconds_to_sample(INFINITY, 44100, f);
    const bool rej_ninf = !seconds_to_sample(-INFINITY, 44100, f);
    const bool rej_nan = !seconds_to_sample(NAN, 44100, f);
    const bool rej_neg = !seconds_to_sample(-0.5f, 44100, f);
    int64_t huge = 0, fltmax = 0, normal = 0, zero_rate = -1;
    const bool ok_huge = seconds_to_sample(1e30f, 48000, huge) && huge == INT64_MAX;
    const bool ok_fltmax = seconds_to_sample(FLT_MAX, 44100, fltmax) && fltmax == INT64_MAX;
    const bool ok_normal = seconds_to_sample(1.5f, 44100, normal) && normal == 66150;
    const bool ok_zrate = seconds_to_sample(1.0f, 0, zero_rate) && zero_rate == 0;
    check(rej_inf && rej_ninf && rej_nan && rej_neg && ok_huge && ok_fltmax && ok_normal && ok_zrate,
          "4a: seconds_to_sample rejects +/-inf/NaN/neg and clamps huge finite floats to INT64_MAX");
}

void test_nan_and_gain_clamping() {
    // F3. NaN/Inf/negative volume_scale in PlayOneShot and NaN volume/pan in voice_better must preserve
    // strict weak ordering in std::sort and admit_voice without UB or NaN samples in output.
    Rig rig(44100, 4, 12);
    auto c = ramp_clip("nan-test", 10000, 44100, 10);
    Source oneshot_src;
    // Mix NaN, +Inf, -Inf, negative one-shots with valid voices and direct NaN Source fields.
    for (int i = 0; i < 16; i++) {
        const float bad_scale = (i % 4 == 0) ? NAN : (i % 4 == 1) ? INFINITY : (i % 4 == 2) ? -INFINITY : -0.5f;
        rig.mixer.play_one_shot(oneshot_src, c, bad_scale);
    }
    std::vector<Source> nan_srcs(4);
    for (int i = 0; i < 4; i++) {
        nan_srcs[size_t(i)].clip = c;
        nan_srcs[size_t(i)].volume = (i % 2 == 0) ? NAN : 1.0f;
        nan_srcs[size_t(i)].pan = (i % 2 == 1) ? NAN : 0.0f;
        rig.mixer.play(nan_srcs[size_t(i)]);
    }
    std::vector<Source> good(4);
    for (Source& s : good) {
        s.clip = c;
        s.volume = 0.5f;
        rig.mixer.play(s);
    }
    rig.run(2048);
    bool all_finite = true;
    for (float x : rig.out) all_finite &= std::isfinite(x);
    // The 4 good voices at volume 0.5 (audibility 0.5) plus 2 pan=NAN/vol=1.0 voices (audibility 1.0 -> pan treated as 0)
    // or the 4 loudest voices win; importantly no crash, all outputs finite, and valid voices play cleanly.
    bool good_alive = true;
    for (const Source& s : good) good_alive &= rig.mixer.is_playing(s);
    // Also test a pure NaN-volume_scale vs valid-voices scenario where good voices get all 4 real slots.
    Rig rig2(44100, 4, 8);
    Source os2;
    for (int i = 0; i < 20; i++) rig2.mixer.play_one_shot(os2, c, NAN);
    std::vector<Source> g2(4);
    for (Source& s : g2) {
        s.clip = c;
        s.volume = 0.25f;
        rig2.mixer.play(s);
    }
    rig2.run(1024);
    bool all_finite2 = true;
    for (float x : rig2.out) all_finite2 &= std::isfinite(x);
    const bool exact_sum = std::fabs(rig2.l(100) - s16(111)) < 1e-5f;  // 4 * 0.25 * clip[100]
    check(all_finite && good_alive && all_finite2 && exact_sum,
          "F3: NaN/Inf/neg PlayOneShot & NaN voice params preserve strict weak ordering, finite mix, and valid voices win "
          "(finite=%d/%d, exact=%d)", int(all_finite), int(all_finite2), int(exact_sum));

    // F3b. Extreme finite gains (FLT_MAX listener volume, voice volume, or PlayOneShot scale) must never
    // overflow ramps or sums into Inf/NaN, and silence must stay 0.
    Rig rig3(44100);
    rig3.mixer.set_listener_volume(FLT_MAX);
    rig3.run(1024);  // silent mix ramped from 1.0 -> FLT_MAX (previously overflowed to INF and 0 * INF = NaN)
    bool silent_zero = true;
    for (float x : rig3.out) silent_zero &= (x == 0.0f);
    Source loud;
    loud.clip = c;
    loud.volume = FLT_MAX;
    rig3.mixer.play(loud);
    rig3.mixer.play_one_shot(loud, c, FLT_MAX);
    rig3.run(1024);
    rig3.mixer.set_listener_volume(0.0f);
    rig3.run(1024);  // ramp down from clamped max -> 0
    rig3.mixer.set_listener_volume(FLT_MAX);
    rig3.run(1024);  // ramp back up from 0 -> clamped max
    bool extreme_finite = true;
    for (float x : rig3.out) extreme_finite &= std::isfinite(x);
    check(silent_zero && extreme_finite && rig3.mixer.listener_volume() < FLT_MAX,
          "F3b: FLT_MAX listener/voice/oneshot gains stay finite across ramps and preserve silence "
          "(silent_zero=%d, finite=%d, listener_vol=%g)",
          int(silent_zero), int(extreme_finite), double(rig3.mixer.listener_volume()));

    // F3c. PlayOneShot scale is not clamped by itself: only the final combined gain
    // (source volume * one-shot scale * listener) is clamped to the maximum (1024.0f), while
    // NaN/Inf/negative scales still produce silence.
    Rig rig4(44100);
    Source tiny_src;
    tiny_src.volume = 0.0001f;
    rig4.mixer.play_one_shot(tiny_src, c, 2000.0f);  // 0.0001 * 2000 * 1.0 = 0.2
    rig4.run(1024);
    const float want_02 = 0.2f * s16(111);
    const bool ok_small_vol = std::fabs(rig4.l(100) - want_02) < 1e-5f;

    Rig rig5(44100);
    rig5.mixer.set_listener_volume(0.0001f);
    rig5.run(1024);  // settle listener ramp to 0.0001
    Source unit_src;
    unit_src.volume = 1.0f;
    rig5.mixer.play_one_shot(unit_src, c, 2000.0f);  // 1.0 * 2000 * 0.0001 = 0.2
    rig5.run(1024);
    const bool ok_small_listener = std::fabs(rig5.l(1024 + 100) - want_02) < 1e-5f;

    Rig rig6(44100);
    std::vector<int16_t> small_pcm(4000 * 2, 10);
    auto small_c = ClipAudio::from_pcm16("small", std::move(small_pcm), 2, 44100);
    rig6.mixer.set_listener_volume(100.0f);
    rig6.run(1024);  // settle listener ramp to 100.0
    Source big_src;
    big_src.volume = 100.0f;
    rig6.mixer.play_one_shot(big_src, small_c, 100.0f);  // 100 * 100 * 100 = 1e6 -> clamped to 1024 (< 0 dBFS)
    rig6.run(1024);
    const float want_cap = 1024.0f * s16(10);
    const bool ok_combined_cap = std::isfinite(rig6.l(1024 + 100)) &&
                                 std::fabs(rig6.l(1024 + 100) - want_cap) < 1e-4f;

    Rig rig7(44100);
    Source bad_src;
    bad_src.volume = 0.0001f;
    rig7.mixer.play_one_shot(bad_src, c, NAN);
    rig7.mixer.play_one_shot(bad_src, c, INFINITY);
    rig7.mixer.play_one_shot(bad_src, c, -INFINITY);
    rig7.mixer.play_one_shot(bad_src, c, -2000.0f);
    rig7.run(1024);
    bool bad_silent = true;
    for (float x : rig7.out) bad_silent &= (x == 0.0f);
    check(ok_small_vol && ok_small_listener && ok_combined_cap && bad_silent,
          "F3c: PlayOneShot clamps combined gain only (0.0001*2000*1=%g want %g, 1*2000*0.0001=%g, "
          "100^3->cap=%g want %g, bad_silent=%d)",
          double(rig4.l(100)), double(want_02), double(rig5.l(1024 + 100)),
          double(rig6.l(1024 + 100)), double(want_cap), int(bad_silent));
}

void test_loop_off_at_boundary() {
    std::printf("Loop turned off at the boundary:\n");
    Rig rig(44100);
    const int L = 3073;  // after 3 blocks the cursor sits on the last frame, the wrap fetched
    auto c = ramp_clip("c", L, 44100, 0);
    Source s;
    s.clip = c;
    s.loop = true;
    rig.mixer.play(s);
    rig.run(3072);
    rig.mixer.set_loop(s, false);
    rig.run(2048);
    check(rig.l(3072) == s16(3073) && rig.l(3073) == 0 && rig.l(3500) == 0 && !rig.mixer.is_playing(s),
          "1:1: the last frame plays, then the voice ends instead of another pass");
    // Resampled (pitch 0.5: two output frames per clip frame): the half-way sample after the
    // last frame must interpolate toward silence, not toward the next pass's first frame.
    Rig r2(44100);
    const int L2 = 1537;  // output 3072 = clip frame 1536 = the last; the wrap was fetched
    auto c2 = ramp_clip("c2", L2, 44100, 100);
    Source s2;
    s2.clip = c2;
    s2.loop = true;
    s2.pitch = 0.5f;
    r2.mixer.play(s2);
    r2.run(3072);
    r2.mixer.set_loop(s2, false);
    r2.run(1024);
    const float last = s16((L2 - 1 + 100) % 30000 + 1);
    check(r2.l(3072) == last && std::fabs(r2.l(3073) - 0.5f * last) < 1e-6f && r2.l(3074) == 0,
          "pitch 0.5: interpolates from the last frame down to silence, then ends");
    // Turned back on before the end: the pass continues seamlessly.
    Rig r3(44100);
    auto c3 = ramp_clip("c3", L, 44100, 0);
    Source s3;
    s3.clip = c3;
    s3.loop = true;
    r3.mixer.play(s3);
    r3.run(3072);
    r3.mixer.set_loop(s3, false);
    r3.mixer.set_loop(s3, true);
    r3.run(1024);
    check(r3.l(3072) == s16(3073) && r3.l(3073) == s16(1) && r3.l(3074) == s16(2), "loop off and on again: wraps normally");
}

void test_voice_stealing_by_audibility() {
    std::printf("Voice stealing by audibility:\n");
    Rig rig(44100, 2, 2);
    auto c = ramp_clip("c", 20000, 44100, 0);
    Source muted, quiet1, quiet2;
    for (Source* s : {&muted, &quiet1, &quiet2}) s->clip = c;
    muted.loop = true;
    muted.mute = true;
    muted.volume = 1.0f;
    quiet1.volume = quiet2.volume = 0.5f;
    rig.mixer.play(muted);
    rig.mixer.play(quiet1);
    rig.mixer.play(quiet2);
    rig.run(1024);
    check(std::fabs(rig.l(100) - s16(101)) < 1e-6f, "two audible voices at 0.5 get the 2 real voices (sum = the clip)");
    check(!rig.mixer.is_playing(muted) && rig.mixer.is_playing(quiet1) && rig.mixer.is_playing(quiet2),
          "past the voice limit the muted loop is the one stopped, not an audible voice");
}

void test_listener_pause() {
    std::printf("AudioListener.pause (Unity: dspTime frozen, scheduled sounds frozen, ignoreListenerPause plays):\n");
    Rig rig(44100);
    auto c = ramp_clip("c", 20000, 44100, 0);
    Source paused_src, menu, later;
    paused_src.clip = menu.clip = later.clip = c;
    menu.ignore_listener_pause = true;
    rig.mixer.play(paused_src);
    rig.run(1024);
    const double t0 = rig.mixer.dsp_time();
    rig.mixer.play(later, Mixer::When::AtDsp, t0 + 2048.0 / 44100);  // due 2048 frames from now
    rig.mixer.set_listener_pause(true);
    rig.mixer.play(menu);
    rig.run(4096);
    check(rig.mixer.dsp_time() == t0, "dspTime does not move while paused");
    check(rig.l(1024 + 100) == s16(101), "the ignoreListenerPause source plays (alone)");
    rig.mixer.set_listener_pause(false);
    rig.run(4096);
    const int64_t back = 1024 + 4096;
    check(rig.l(back) == s16(1025) + s16(4097), "the paused source resumes where it stopped (with the menu sound)");
    check(rig.l(back + 2047) == s16(1024 + 2047 + 1) + s16(4096 + 2047 + 1) &&
              rig.l(back + 2048) == s16(1024 + 2048 + 1) + s16(4096 + 2048 + 1) + s16(1),
          "the scheduled sound starts 2048 frames of unpaused time later, as Unity documents");
}

void test_output_peak_limiter() {
    std::printf("Output peak limiter (0 dBFS threshold, instant attack, ~100 ms release):\n");
    constexpr float kThreshold = 1.0f;  // 0 dBFS

    // 1. Sub-0 dBFS signal (-0.3 dBFS sine, peak 0.966) passes bit-exact (limiter does nothing <= 0 dBFS).
    {
        Rig rig(48000);
        std::vector<int16_t> pcm(2048 * 2);
        for (int i = 0; i < 2048; i++) {
            const float s = std::sin(2.0 * kPi * 440.0 * double(i) / 48000.0) * 31650.0;  // 0.9659 = -0.3 dBFS
            pcm[2 * i] = int16_t(std::lrint(s));
            pcm[2 * i + 1] = int16_t(-pcm[2 * i]);
        }
        std::vector<int16_t> expected = pcm;
        auto clip = ClipAudio::from_pcm16("sub0db", std::move(pcm), 2, 48000);
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        rig.run(2048);
        int bad = 0;
        for (int i = 0; i < 2048; i++) {
            if (rig.l(i) != s16(expected[2 * i]) || rig.r(i) != s16(expected[2 * i + 1])) bad++;
        }
        check(bad == 0, "sub-0 dBFS signal (-0.3 dBFS sine) passes bit-exact (%d mismatches)", bad);
    }

    // 2. +6 dBFS input (2.0 linear) stays <= 0 dBFS (1.0) with instant attack and stereo-linked gain,
    //    then releases smoothly (~100 ms) back to unity bit-exact in float.
    {
        Rig rig(48000);
        constexpr int kBurst = 2048;
        constexpr int kTail = 48000 * 2;  // 2 s quiet tail (~20 release time constants)
        std::vector<int16_t> pcm(size_t(kBurst + kTail) * 2);
        for (int i = 0; i < kBurst; i++) {
            pcm[2 * i] = int16_t(32767);       // ~1.0 -> with listener_volume=2.0 -> +6 dBFS (2.0)
            pcm[2 * i + 1] = int16_t(16384);   // 0.5 -> 0 dBFS (1.0)
        }
        for (int i = kBurst; i < kBurst + kTail; i++) {
            pcm[2 * i] = int16_t(4096);        // 0.125 -> with listener_volume=2.0 -> 0.25 (-12 dBFS)
            pcm[2 * i + 1] = int16_t(-4096);
        }
        auto clip = ClipAudio::from_pcm16("hot", std::move(pcm), 2, 48000);
        rig.mixer.set_listener_volume(2.0f);
        rig.run(1024);  // settle listener ramp to 2.0
        Source s;
        s.clip = clip;
        rig.mixer.play(s);
        rig.run(kBurst + kTail);

        float max_abs = 0.0f;
        for (int i = 1024; i < 1024 + kBurst + kTail; i++) {
            max_abs = std::max(max_abs, std::max(std::fabs(rig.l(i)), std::fabs(rig.r(i))));
        }
        check(max_abs <= kThreshold + 1e-6f && max_abs >= 0.999f,
              "+6 dBFS burst peak clamped to 0 dBFS (1.0): max=%.6f", double(max_abs));

        // Stereo-linked gain preserves the 2:1 L/R ratio on the burst.
        const float burst_l = rig.l(1024 + 100);
        const float burst_r = rig.r(1024 + 100);
        const float ratio = burst_l > 0.0f ? (burst_r / burst_l) : 0.0f;
        check(std::fabs(ratio - 0.5f) < 1e-3f,
              "stereo-linked limiter preserves L/R balance (R/L=%.5f, want 0.5)", double(ratio));

        // Release (~100 ms = 4800 frames): right after burst, gain is ~0.50;
        // after 1 time constant (~4800 frames), gain has recovered ~63% toward 1.0 (~0.816);
        // by end of 2 s tail, gain is back to 1.0 bit-exact.
        const float quiet_unattenuated = 2.0f * s16(4096);  // 0.25 exact
        const float g_immediate = rig.l(1024 + kBurst + 1) / quiet_unattenuated;
        const float g_100ms = rig.l(1024 + kBurst + 4800) / quiet_unattenuated;
        const float tail_sample = rig.l(1024 + kBurst + kTail - 10);
        check(g_immediate < 0.60f && g_100ms > 0.72f && g_100ms < 0.92f,
              "~100 ms release recovers smoothly (g0=%.3f, g@100ms=%.3f)", double(g_immediate), double(g_100ms));
        check(tail_sample == quiet_unattenuated,
              "limiter returns to unity bit-exact after release (tail=%.8f, want=%.8f)",
              double(tail_sample), double(quiet_unattenuated));
    }

    // 3. Non-finite (+/-Inf, NaN) sample is zeroed without producing NaN or muting subsequent audio.
    {
        float atten = 0.0f;
        const float coeff = std::exp(-1.0f / (0.100f * 48000.0f));
        float buf[8] = {
            INFINITY, 0.5f,
            -INFINITY, -0.5f,
            NAN, 0.25f,
            0.75f, -0.5f,
        };
        apply_output_limiter(buf, 4, atten, coeff);
        const bool zeros_ok = buf[0] == 0.0f && buf[1] == 0.0f && buf[2] == 0.0f && buf[3] == 0.0f &&
                              buf[4] == 0.0f && buf[5] == 0.0f;
        const bool next_ok = buf[6] == 0.75f && buf[7] == -0.5f && atten == 0.0f;
        check(zeros_ok && next_ok,
              "non-finite (+/-Inf, NaN) frames zeroed with no NaN or gain dip (next=%.2f/%.2f, atten=%g)",
              double(buf[6]), double(buf[7]), double(atten));
    }
}

void test_bus_dynamics() {
    std::printf("Bus routing & FMOD-compatible compressor/limiter DSP:\n");
    constexpr int kRate = 48000;
    auto dc_clip = [](const char* name, int frames, float amp_l, float amp_r) {
        std::vector<int16_t> pcm(size_t(frames) * 2);
        const int16_t il = int16_t(std::clamp(int(std::lround(amp_l * 32767.0f)), -32768, 32767));
        const int16_t ir = int16_t(std::clamp(int(std::lround(amp_r * 32767.0f)), -32768, 32767));
        for (int i = 0; i < frames; i++) {
            pcm[2 * i] = il;
            pcm[2 * i + 1] = ir;
        }
        return ClipAudio::from_pcm16(name, std::move(pcm), 2, kRate);
    };

    // 1. Limiter: ceiling -10 dB (0.31623), maximizer +3 dB (1.41254), release 40 ms.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(1, 0, 1.0f, 1.0f);
        Mixer::BusEffect lim;
        lim.kind = Mixer::BusEffect::Kind::Limiter;
        lim.release_ms = 40.0f;
        lim.ceiling_db = -10.0f;
        lim.makeup_db = 3.0f;
        lim.linked = true;
        rig.mixer.add_bus_effect(1, lim);

        // Quiet -20 dB DC (0.1) should be boosted by +3 dB to -17 dB (~0.14125).
        Source s_quiet;
        s_quiet.clip = dc_clip("quiet", 4096, 0.1f, 0.1f);
        rig.mixer.set_source_bus(s_quiet, 1, 1.0f);
        rig.mixer.play(s_quiet);
        rig.run(4096);
        const float q_out = rig.l(2000);
        const float q_want = 0.1f * std::pow(10.0f, 3.0f / 20.0f);
        check(std::fabs(q_out - q_want) < 1e-3f,
              "limiter below ceiling boosts by maximizer gain (+3 dB): got %.5f, want %.5f", double(q_out),
              double(q_want));

        // Loud 0 dB burst followed by -40 dB tail: instant clamp to -10 dB, exponential release ~8.69 dB / 40 ms.
        constexpr int kBurst = 2048, kTail = 4800;
        std::vector<int16_t> pcm(size_t(kBurst + kTail) * 2);
        for (int i = 0; i < kBurst + kTail; i++) {
            const int16_t v = i < kBurst ? 32000 : 328;  // ~0.977 vs ~0.01
            pcm[2 * i] = v;
            pcm[2 * i + 1] = v;
        }
        Source s_step;
        s_step.clip = ClipAudio::from_pcm16("lim_step", std::move(pcm), 2, kRate);
        rig.mixer.set_source_bus(s_step, 1, 1.0f);
        rig.mixer.play(s_step);
        rig.run(8192);
        const float ceil_lin = std::pow(10.0f, -10.0f / 20.0f);
        const float burst_first = rig.l(4096 + 10);
        check(std::fabs(burst_first - ceil_lin) < 1e-3f,
              "limiter instant attack clamps to -10 dBFS ceiling: got %.5f, want %.5f", double(burst_first),
              double(ceil_lin));
        // After 20 ms (960 frames) of 40 ms release, envelope has decayed by exp(-0.5) => +4.34 dB recovery.
        const float tail_in = 328.0f / 32768.0f;
        const float g0_db = 20.0f * std::log10(std::max(1e-9f, rig.l(4096 + kBurst + 1) / tail_in));
        const float g20_db = 20.0f * std::log10(std::max(1e-9f, rig.l(4096 + kBurst + 960) / tail_in));
        const float slope_db = g20_db - g0_db;
        check(slope_db > 3.8f && slope_db < 4.9f,
              "limiter 40 ms exponential release recovers ~+4.34 dB in 20 ms (got %+.2f dB)", double(slope_db));
    }

    // 2. Compressor: stereo-linked sqrt(L^2+R^2) (+3.01 dB) vs unlinked, matching FMOD 2.03 calibration.
    for (bool linked : {true, false}) {
        Rig rig(kRate);
        rig.mixer.set_bus(2, 0, 1.0f, 1.0f);
        Mixer::BusEffect comp;
        comp.kind = Mixer::BusEffect::Kind::Compressor;
        comp.threshold_db = -20.0f;
        comp.ratio = 4.0f;
        comp.attack_ms = 1.0f;
        comp.release_ms = 50.0f;
        comp.makeup_db = 0.0f;
        comp.linked = linked;
        rig.mixer.add_bus_effect(2, comp);

        const float a = std::pow(10.0f, -10.0f / 20.0f);  // -10 dBFS
        Source s;
        s.clip = dc_clip("comp_dc", 8192, a, a);
        rig.mixer.set_source_bus(s, 2, 1.0f);
        rig.mixer.play(s);
        rig.run(8192);
        const float out_db = 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(6000))));
        const float gr_db = out_db - (-10.0f);
        // Linked: (-10 + 3.01 - (-20)) * (1/4 - 1) = -9.758 dB; unlinked: (-10 - (-20)) * (1/4 - 1) = -7.50 dB.
        const float want_gr = linked ? -9.76f : -7.50f;
        check(std::fabs(gr_db - want_gr) < 0.15f,
              "compressor (%s) steady-state GR matches FMOD: got %+.2f dB, want %+.2f dB",
              linked ? "linked" : "unlinked", double(gr_db), double(want_gr));
    }

    // 3. Sidechain compressor + topological ordering (sidechain bus 20 > consumer bus 5) + headroom scale neutrality.
    {
        Rig rig(kRate);
        rig.mixer.set_listener_volume(10.0f);  // simulates 10x VoiceHeadroom
        // Bus 20: sidechain sender (parent 0, silent to master via post_gain=0 so we isolate bus 5's output!)
        rig.mixer.set_bus(20, 0, 1.0f, 0.0f);
        // Bus 5: consumer compressed by bus 20 (-20 dB thresh, 4:1, 0.1 ms atk, 100 ms rel); post_gain=0.1 cancels 10x listener.
        rig.mixer.set_bus(5, 0, 1.0f, 0.1f);
        Mixer::BusEffect sc;
        sc.kind = Mixer::BusEffect::Kind::Compressor;
        sc.threshold_db = -20.0f;
        sc.ratio = 4.0f;
        sc.attack_ms = 0.1f;
        sc.release_ms = 100.0f;
        sc.makeup_db = 0.0f;
        sc.linked = true;
        sc.use_sidechain = true;
        sc.sidechain_bus = 20;
        rig.mixer.add_bus_effect(5, sc);

        // Bus 5 plays -10 dB DC (volume=0.1 * input_scale=10.0 => true -10 dB inside bus, -10 dB at output).
        const float a = std::pow(10.0f, -10.0f / 20.0f);
        Source target;
        target.clip = dc_clip("target", 16384, a, a);
        target.volume = 0.1f;
        rig.mixer.set_source_bus(target, 5, 10.0f);
        rig.mixer.play(target);
        rig.run(4096);  // Sidechain bus 20 is silent: bus 5 must pass UNCOMPRESSED!
        const float unducked_db = 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(3000))));
        check(std::fabs(unducked_db - (-10.0f)) < 0.05f,
              "sidechain compressor passes uncompressed when sidechain is silent: got %+.2f dB, want -10.00 dB",
              double(unducked_db));

        // Now fire -10 dB sidechain signal on bus 20: bus 5 must duck by ~-9.76 dB!
        Source sc_src;
        sc_src.clip = dc_clip("sc_key", 4096, a, a);
        rig.mixer.set_source_bus(sc_src, 20, 1.0f);
        rig.mixer.play(sc_src);
        const size_t at = rig.out.size();
        rig.out.resize(at + 4096 * 2);
        {
            TrackHeap heap;
            rig.mixer.render(&rig.out[at], 4096);
            check(heap.allocs() == 0 && heap.frees() == 0,
                  "active bus DSP + sidechain render does 0 heap allocs/frees (got %llu/%llu)",
                  (unsigned long long)heap.allocs(), (unsigned long long)heap.frees());
        }
        rig.mixer.collect();
        const float ducked_db = 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(4096 + 3000))));
        check(std::fabs((ducked_db - unducked_db) - (-9.76f)) < 0.25f,
              "sidechain bus 20 ducks consumer bus 5 by ~-9.76 dB (got %+.2f dB)", double(ducked_db - unducked_db));
    }

    // 4. Fast-attack compressor transient accuracy against fmodstudio.dll (DC step -60 -> -6 dB, thresh -20, ratio 4).
    {
        const float a_low = 0.001f;                        // -60 dBFS
        const float a_high = std::pow(10.0f, -6.0f / 20.0f);  // -6 dBFS
        const int onset = 2048;
        std::vector<int16_t> step_pcm((onset + 1024) * 2);
        for (int i = 0; i < onset + 1024; i++) {
            const float v = i < onset ? a_low : a_high;
            const int16_t s = int16_t(std::lround(v * 32767.0f));
            step_pcm[2 * i] = s;
            step_pcm[2 * i + 1] = s;
        }
        auto step_clip = ClipAudio::from_pcm16("comp_step", std::move(step_pcm), 2, kRate);
        const float high_in_db = 20.0f * std::log10(float(std::lround(a_high * 32767.0f)) / 32768.0f);

        // 0.1 ms attack (FMOD: +0=-7.93, +1=-10.24, +4=-12.29, +8=-12.68, +31=-12.73 dB).
        {
            Rig rig(kRate);
            rig.mixer.set_bus(3, 0, 1.0f, 1.0f);
            Mixer::BusEffect fx;
            fx.kind = Mixer::BusEffect::Kind::Compressor;
            fx.threshold_db = -20.0f;
            fx.ratio = 4.0f;
            fx.attack_ms = 0.1f;
            fx.release_ms = 100.0f;
            fx.makeup_db = 0.0f;
            fx.linked = true;
            rig.mixer.add_bus_effect(3, fx);
            Source s;
            s.clip = step_clip;
            rig.mixer.set_source_bus(s, 3, 1.0f);
            rig.mixer.play(s);
            rig.run(onset + 1024);
            auto gr_at = [&](int off) {
                return 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(onset + off)))) - high_in_db;
            };
            check(gr_at(0) <= -6.0f && gr_at(0) >= -8.5f,
                  "comp 0.1 ms attack at +0 samples clamps transient near FMOD -7.93 dB (got %+.2f dB)", double(gr_at(0)));
            check(std::fabs(gr_at(4) - (-12.29f)) < 0.5f,
                  "comp 0.1 ms attack at +4 samples matches FMOD -12.29 dB (got %+.2f dB)", double(gr_at(4)));
            check(std::fabs(gr_at(8) - (-12.68f)) < 0.25f,
                  "comp 0.1 ms attack at +8 samples matches FMOD -12.68 dB (got %+.2f dB)", double(gr_at(8)));
            check(std::fabs(gr_at(31) - (-12.73f)) < 0.25f,
                  "comp 0.1 ms attack at +31 samples matches FMOD -12.73 dB (got %+.2f dB)", double(gr_at(31)));
        }

        // 1.0 ms attack (FMOD: +0=0.00, +4=-3.03, +8=-6.00, +16=-8.92, +31=-11.12, +48=-12.14, +64=-12.49 dB).
        {
            Rig rig(kRate);
            rig.mixer.set_bus(4, 0, 1.0f, 1.0f);
            Mixer::BusEffect fx;
            fx.kind = Mixer::BusEffect::Kind::Compressor;
            fx.threshold_db = -20.0f;
            fx.ratio = 4.0f;
            fx.attack_ms = 1.0f;
            fx.release_ms = 100.0f;
            fx.makeup_db = 0.0f;
            fx.linked = true;
            rig.mixer.add_bus_effect(4, fx);
            Source s;
            s.clip = step_clip;
            rig.mixer.set_source_bus(s, 4, 1.0f);
            rig.mixer.play(s);
            rig.run(onset + 1024);
            auto gr_at = [&](int off) {
                return 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(onset + off)))) - high_in_db;
            };
            check(std::fabs(gr_at(0)) < 0.1f, "comp 1.0 ms attack at +0 samples is ~0 dB (got %+.2f dB)", double(gr_at(0)));
            check(std::fabs(gr_at(4) - (-3.03f)) < 0.5f,
                  "comp 1.0 ms attack at +4 samples matches FMOD -3.03 dB (got %+.2f dB)", double(gr_at(4)));
            check(std::fabs(gr_at(8) - (-6.00f)) < 0.3f,
                  "comp 1.0 ms attack at +8 samples matches FMOD -6.00 dB (got %+.2f dB)", double(gr_at(8)));
            check(std::fabs(gr_at(16) - (-8.92f)) < 0.3f,
                  "comp 1.0 ms attack at +16 samples matches FMOD -8.92 dB (got %+.2f dB)", double(gr_at(16)));
            check(std::fabs(gr_at(31) - (-11.12f)) < 0.3f,
                  "comp 1.0 ms attack at +31 samples matches FMOD -11.12 dB (got %+.2f dB)", double(gr_at(31)));
            check(std::fabs(gr_at(48) - (-12.14f)) < 0.3f,
                  "comp 1.0 ms attack at +48 samples matches FMOD -12.14 dB (got %+.2f dB)", double(gr_at(48)));
            check(std::fabs(gr_at(64) - (-12.49f)) < 0.3f,
                  "comp 1.0 ms attack at +64 samples matches FMOD -12.49 dB (got %+.2f dB)", double(gr_at(64)));
        }
    }

    // 5. clear_bus_effects(reset_state=false) preserves compressor envelope; reset_state=true snaps gains on reuse.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(6, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Compressor;
        fx.threshold_db = -20.0f;
        fx.ratio = 4.0f;
        fx.attack_ms = 50.0f;   // slow attack so a state reset would visibly pop back toward 0 dB GR
        fx.release_ms = 200.0f;
        fx.makeup_db = 0.0f;
        fx.linked = true;
        rig.mixer.add_bus_effect(6, fx);
        const float a = std::pow(10.0f, -10.0f / 20.0f);
        Source s;
        s.clip = dc_clip("state_dc", 16384, a, a);
        rig.mixer.set_source_bus(s, 6, 1.0f);
        rig.mixer.play(s);
        rig.run(8192);
        const float before_db = 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(8191))));

        // Re-add with reset_state=false: envelope must stay compressed on the very next sample.
        rig.mixer.clear_bus_effects(6, false);
        rig.mixer.add_bus_effect(6, fx);
        rig.run(1024);
        const float after_keep_db = 20.0f * std::log10(std::max(1e-9f, std::fabs(rig.l(8192))));
        check(std::fabs(after_keep_db - before_db) < 0.25f,
              "clear_bus_effects(reset_state=false) preserves envelope across re-add (before %+.2f, after %+.2f dB)",
              double(before_db), double(after_keep_db));

        // Reuse bus 6 with reset_state=true and new gain=0.25, post_gain=0.5: must snap on sample 0 without ramping.
        rig.mixer.clear_bus_effects(6, true);
        rig.mixer.set_bus(6, 0, 0.25f, 0.5f);
        rig.run(1024);
        const float reused_sample0 = std::fabs(rig.l(8192 + 1024));
        const float expected_snap = a * 0.25f * 0.5f;
        check(std::fabs(reused_sample0 - expected_snap) < 0.002f,
              "clear_bus_effects(reset_state=true) snaps bus gains on reuse (sample0=%.5f, want %.5f)",
              double(reused_sample0), double(expected_snap));
    }
}

void test_device_loss_fallback() {
    std::printf("Device loss (fake WASAPI port):\n");
    for (auto fail : {FakePort::Padding, FakePort::GetBuffer, FakePort::ReleaseBuffer, FakePort::NoEvents}) {
        static const char* names[] = {"", "GetCurrentPadding", "GetBuffer", "ReleaseBuffer", "no device events"};
        MixerConfig cfg;
        cfg.rate = 44100;
        cfg.frame_driven = false;
        Mixer m(cfg);
        FakePort port;
        port.fail = fail;
        std::atomic<bool> quit{false};
        bool fell_back = false;
        std::thread t([&] { fell_back = run_device_loop(m, quit, port); });
        // FakePort renders at most (fail_after + 1) * 441 = 2646 frames before triggering fallback.
        // Wait deterministically until dsp_frames passes that mark (proving null output is running),
        // then verify port.calls stays frozen while dsp_frames advances by >= 2 DSP blocks (~46 ms).
        const int64_t past_port_frames = int64_t(port.fail_after + 3) * 441;
        const bool entered_fallback = wait_for([&] { return m.dsp_frames() >= past_port_frames; });
        const int calls = port.calls.load();
        const int64_t c1 = m.dsp_frames();
        const int64_t want_advance = 2048;
        const bool advanced = wait_for([&] { return m.dsp_frames() - c1 >= want_advance; });
        const int64_t c2 = m.dsp_frames();
        const int calls_after = port.calls.load();
        quit = true;
        t.join();
        check(entered_fallback && advanced && fell_back && calls_after == calls && c2 - c1 >= want_advance,
              "%s fails: the loop falls back to the wall clock and dspTime keeps advancing (+%lld frames)",
              names[fail], (long long)(c2 - c1));
    }
}

}  // namespace

void test_bus_reverb_and_sends() {
    std::printf("Bus sends and the SFX reverb:\n");
    constexpr int kRate = 48000;
    auto click_clip = [](const char* name, int frames, float amp) {
        std::vector<int16_t> pcm(size_t(frames) * 2, 0);
        const int16_t v = int16_t(std::lround(amp * 32767.0f));
        for (int i = 0; i < 32; i++) pcm[2 * i] = pcm[2 * i + 1] = v;  // a 32-frame click, then silence
        return ClipAudio::from_pcm16(name, std::move(pcm), 2, kRate);
    };
    auto dc_clip = [](const char* name, int frames, float amp) {
        std::vector<int16_t> pcm(size_t(frames) * 2, int16_t(std::lround(amp * 32767.0f)));
        return ClipAudio::from_pcm16(name, std::move(pcm), 2, kRate);
    };
    auto rms_db = [](const Rig& rig, int64_t from, int64_t to) {
        double e = 0;
        for (int64_t i = from; i < to; i++) e += double(rig.l(i)) * rig.l(i) + double(rig.r(i)) * rig.r(i);
        return 10.0 * std::log10(std::max(1e-30, e / double(2 * (to - from))));
    };

    // 1. A send: bus 1 (nothing to its parent) sends half of its signal to bus 2, which goes to the output.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(1, 0, 1.0f, 0.0f);
        rig.mixer.set_bus(2, 0, 1.0f, 1.0f);
        rig.mixer.set_bus_send(1, 2, 0.5f);
        Source s;
        s.clip = dc_clip("send_dc", 8192, 0.4f);
        rig.mixer.set_source_bus(s, 1, 1.0f);
        rig.mixer.play(s);
        rig.run(8192);
        check(std::fabs(rig.l(4000) - 0.2f) < 2e-3f, "a 0.5 send carries half the bus into its target: got %.4f, want 0.2",
              double(rig.l(4000)));
        rig.mixer.set_bus_send(1, 2, 0.0f);  // removed: nothing reaches the output any more
        rig.run(2048);
        check(std::fabs(rig.l(8192 + 1500)) < 1e-6f, "a send set to 0 stops: got %.6f", double(rig.l(8192 + 1500)));
    }

    // 2. Dry level alone (wet off): the bus is the input times the dry gain.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(3, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Reverb;
        fx.reverb.wet_db = -80.0f;
        fx.reverb.dry_db = -6.0206f;
        rig.mixer.add_bus_effect(3, fx);
        Source s;
        s.clip = dc_clip("dry_dc", 4096, 0.4f);
        rig.mixer.set_source_bus(s, 3, 1.0f);
        rig.mixer.play(s);
        rig.run(4096);
        check(std::fabs(rig.l(3000) - 0.2f) < 2e-3f, "reverb dry -6 dB, wet off: got %.4f, want 0.2", double(rig.l(3000)));
    }

    // 2b. Reverbs off (MixerConfig::reverbs_off): the dry level still applies, and nothing follows the sound.
    {
        MixerConfig cfg = Rig::cfg(kRate, 32, 512);
        cfg.reverbs_off = true;
        Rig rig(cfg);
        rig.mixer.set_bus(3, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Reverb;
        fx.reverb.wet_db = 0.0f;
        fx.reverb.dry_db = -6.0206f;
        rig.mixer.add_bus_effect(3, fx);
        Source s;
        s.clip = dc_clip("off_dc", 4096, 0.4f);
        rig.mixer.set_source_bus(s, 3, 1.0f);
        rig.mixer.play(s);
        rig.run(4096 + 9600);
        check(std::fabs(rig.l(3000) - 0.2f) < 2e-3f && std::fabs(rig.l(4096 + 4800)) < 1e-6f,
              "reverb off: dry -6 dB applies (%.4f, want 0.2), no tail after the sound (%.6f)", double(rig.l(3000)),
              double(rig.l(4096 + 4800)));
    }

    // 2c. Sends turned on and off on a bus that carries nothing give their slots back: twelve targets in turn, each
    //     on then off with blocks mixed between, then one more is accepted and carries a signal.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(1, 0, 1.0f, 0.0f);
        for (int t = 20; t < 32; t++) rig.mixer.set_bus(t, 0, 1.0f, 1.0f);
        bool all = true;
        for (int t = 20; t < 32; t++) {
            all = rig.mixer.set_bus_send(1, t, 0.5f) && all;
            rig.run(1024);
            rig.mixer.set_bus_send(1, t, 0.0f);
            rig.run(1024);
        }
        check(all, "sends on and off in turn on a silent bus are all accepted");
        const bool last = rig.mixer.set_bus_send(1, 40, 0.5f);
        rig.mixer.set_bus(40, 0, 1.0f, 1.0f);
        Source s;
        s.clip = dc_clip("reclaim_dc", 8192, 0.4f);
        rig.mixer.set_source_bus(s, 1, 1.0f);
        rig.mixer.play(s);
        const int64_t at = int64_t(rig.out.size() / 2);
        rig.run(8192);
        check(last && std::fabs(rig.l(at + 4000) - 0.2f) < 2e-3f,
              "after them a new send is accepted and carries the bus: %.4f, want 0.2", double(rig.l(at + 4000)));
        check(rig.mixer.sends_refused() == 0, "the mixer refused no send (%llu)",
              (unsigned long long)rig.mixer.sends_refused());
        // Eight sends on at once fill the bus; a ninth is refused, and accepted once one is off.
        for (int t = 20; t < 27; t++) rig.mixer.set_bus_send(1, t, 0.1f);
        const bool ninth = rig.mixer.set_bus_send(1, 27, 0.1f);
        rig.mixer.set_bus_send(1, 20, 0.0f);
        const bool again = rig.mixer.set_bus_send(1, 27, 0.1f);
        check(!ninth && again, "a ninth send is refused (%d), and accepted once one is off (%d)", int(!ninth), int(again));
    }

    // 2d. A send that would close a cycle is refused: into the bus's own parent chain, or back along another send.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(7, 8, 1.0f, 1.0f);  // 7 -> parent 8
        rig.mixer.set_bus(8, 0, 1.0f, 1.0f);
        rig.mixer.set_bus(9, 0, 1.0f, 1.0f);
        rig.mixer.set_bus(10, 0, 1.0f, 1.0f);
        const bool up = rig.mixer.set_bus_send(8, 7, 0.5f);  // 8 sends into 7, which feeds 8
        const bool fwd = rig.mixer.set_bus_send(9, 10, 0.5f);
        const bool back = rig.mixer.set_bus_send(10, 9, 0.5f);
        rig.run(2048);
        check(!up && fwd && !back && rig.mixer.sends_refused() == 0,
              "a send closing a cycle is refused (into its parent's child %d, back along a send %d), a plain one isn't (%d)",
              int(!up), int(!back), int(fwd));
    }

    // 2e. A bus's effect chain changes as one edit: a block mixed between ClearBusEffects and the adds after it (the
    //     mixer thread runs any time) still has the old chain, so the dry level never jumps.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(11, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Reverb;
        fx.reverb.wet_db = -80.0f;
        fx.reverb.dry_db = -6.0206f;
        rig.mixer.add_bus_effect(11, fx);
        Source s;
        s.clip = dc_clip("atomic_dc", 16384, 0.4f);
        rig.mixer.set_source_bus(s, 11, 1.0f);
        rig.mixer.play(s);
        rig.run(4096);
        rig.mixer.clear_bus_effects(11, false);  // a snapshot changing the reverb: clear, then add again
        std::vector<float> mid(2048);
        rig.mixer.render(mid.data(), 1024);  // the mixer thread, between the two calls
        rig.mixer.add_bus_effect(11, fx);
        rig.run(4096);
        float lo = 1.0f, hi = 0.0f;
        for (int i = 0; i < 1024; i++) lo = std::min(lo, mid[size_t(2 * i)]), hi = std::max(hi, mid[size_t(2 * i)]);
        check(std::fabs(lo - 0.2f) < 2e-3f && std::fabs(hi - 0.2f) < 2e-3f && std::fabs(rig.l(4096 + 3000) - 0.2f) < 2e-3f,
              "an effect chain edit is atomic: between its calls the block stays at %.4f..%.4f, after %.4f (want 0.2)",
              double(lo), double(hi), double(rig.l(4096 + 3000)));
    }

    // 2f. Denormals: the mixer's blocks flush them to zero (x86), so decaying filter states cost nothing extra.
    {
        volatile float a = 1e-30f, b = 1e-10f;
        float inside;
        {
            const ScopedFlushDenormals scope;
            inside = a * b;
        }
        const float outside = a * b;
#if defined(RADICAL_AUDIO_HAS_FTZ)
        check(inside == 0.0f && outside != 0.0f, "flush-to-zero in the mixer's scope (%g) and not outside it (%g)",
              double(inside), double(outside));
#else
        check(true, "no flush-to-zero control on this CPU (%g %g)", double(inside), double(outside));
#endif
    }

    // 3. A click into a wet-only reverb: a tail that goes on after the source has ended (the bus has no voice in it),
    //    decays at the set decay time (60 dB in decay_ms), and dies faster with a shorter decay.
    for (float decay_ms : {1000.0f, 2500.0f}) {
        Rig rig(kRate);
        rig.mixer.set_bus(4, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Reverb;
        fx.reverb.decay_ms = decay_ms;
        fx.reverb.hf_decay_ratio = 100.0f;
        fx.reverb.wet_db = 0.0f;
        fx.reverb.dry_db = -80.0f;
        rig.mixer.add_bus_effect(4, fx);
        Source s;
        s.clip = click_clip("click", 1024, 0.9f);
        rig.mixer.set_source_bus(s, 4, 1.0f);
        rig.mixer.play(s);
        rig.run(kRate * 3);
        // Level over two windows 200 ms long, 300 ms apart, after the early part.
        const double a = rms_db(rig, kRate * 3 / 10, kRate * 5 / 10), b = rms_db(rig, kRate * 6 / 10, kRate * 8 / 10);
        const double slope = (a - b) / 0.3;  // dB per second
        const double want = 60.0 / (decay_ms / 1000.0);
        check(a > -90.0 && slope > want * 0.7 && slope < want * 1.3,
              "reverb decay %.0f ms: the tail goes on with the bus empty (%.1f dB) and falls %.1f dB/s (want %.1f)",
              double(decay_ms), a, slope, want);
        check(rms_db(rig, kRate * 3 - 4800, kRate * 3) < a - 30.0, "reverb %.0f ms: the tail dies away",
              double(decay_ms));
    }

    // 3b. Levels against FMOD's SFX Reverb DSP on its own (the game's fmodstudio.dll, 2.03, offline): the same 100 ms
    //     burst of white noise (mono, uniform +-0.25) through each, wet only; the tail's RMS 0.3-1.0 s and 1.0-2.0 s
    //     after the first output. Rubinite's church hall (Space_Sanctuary) and a critical-strike return (VitalStrike
    //     Audio4: 1.7 s, wet +11.5 dB). And the late reverb's first output where FMOD's is, at early + late delay.
    {
        struct Case {
            const char* name;
            radical::audio::ReverbParams p;
            double fmod_a, fmod_b;  // dB
        };
        const Case cases[] = {
            {"hall 4.3 s", {4300, 20, 40, 5000, 50, 100, 100, 250, 0, 5000, 50, 0, -80}, -36.2, -48.8},
            {"crit 1.7 s +11.5 dB", {1700, 12.5f, 32, 5000, 50, 100, 100, 250, 0, 5000, 50, 11.5f, -80}, -32.3, -61.3},
        };
        for (const Case& c : cases) {
            std::vector<float> buf(size_t(kRate) * 3 * 2, 0.0f);
            uint32_t seed = 12345;
            for (int i = 0; i < kRate / 10; i++) {
                seed = seed * 1664525u + 1013904223u;
                const float v = (float(seed >> 8) / float(1u << 24) - 0.5f) * 0.5f;
                buf[2 * i] = buf[2 * i + 1] = v;
            }
            radical::audio::Reverb rev(kRate, c.p);
            for (int i = 0; i < kRate * 3; i += 1024)
                rev.process(&buf[2 * size_t(i)], std::min(1024, kRate * 3 - i));
            int on = 0;
            auto quiet = [&](int i) {
                return std::fabs(buf[2 * size_t(i)]) < 1e-3f && std::fabs(buf[2 * size_t(i) + 1]) < 1e-3f;
            };
            while (on < kRate * 3 && quiet(on)) on++;
            auto win = [&](double a, double b) {
                double e = 0;
                const int i0 = on + int(a * kRate), i1 = std::min(kRate * 3, on + int(b * kRate));
                for (int i = i0; i < i1; i++)
                    e += double(buf[2 * i]) * buf[2 * i] + double(buf[2 * i + 1]) * buf[2 * i + 1];
                return 10.0 * std::log10(std::max(e / (2.0 * (i1 - i0)), 1e-20));
            };
            const double a = win(0.3, 1.0), b = win(1.0, 2.0);
            check(std::fabs(a - c.fmod_a) < 1.5 && std::fabs(b - c.fmod_b) < 1.5,
                  "reverb %s against FMOD's: tail %.1f / %.1f dB (FMOD %.1f / %.1f)", c.name, a, b, c.fmod_a, c.fmod_b);
        }
        // The late reverb alone (mix 100%): its first output 60 ms after an impulse (early 20 + late 40 ms), as FMOD's.
        radical::audio::ReverbParams p{1500, 20, 40, 5000, 50, 100, 100, 250, 0, 20000, 100, 0, -80};
        std::vector<float> buf(size_t(kRate) / 5 * 2, 0.0f);
        buf[0] = buf[1] = 1.0f;
        radical::audio::Reverb rev(kRate, p);
        rev.process(buf.data(), kRate / 5);
        int first = 0;
        while (first < kRate / 5 && std::fabs(buf[2 * size_t(first)]) < 1e-6f &&
               std::fabs(buf[2 * size_t(first) + 1]) < 1e-6f)
            first++;
        check(std::abs(first - kRate * 60 / 1000) <= kRate * 2 / 1000, "late reverb's first output at %.1f ms (want 60)",
              first * 1000.0 / kRate);
    }

    // 4. A reverb re-added after a clear that keeps state (a snapshot lowering its wet level by 6 dB): the tail goes on
    //    from where it was, 6 dB down, instead of starting over empty.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(6, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Reverb;
        fx.reverb.decay_ms = 3000.0f;
        fx.reverb.hf_decay_ratio = 100.0f;
        fx.reverb.wet_db = 0.0f;
        fx.reverb.dry_db = -80.0f;
        rig.mixer.add_bus_effect(6, fx);
        Source s;
        s.clip = click_clip("click_keep", 1024, 0.9f);
        rig.mixer.set_source_bus(s, 6, 1.0f);
        rig.mixer.play(s);
        rig.run(kRate / 2);
        const double before = rms_db(rig, kRate / 2 - 4800, kRate / 2);
        rig.mixer.clear_bus_effects(6, false);
        fx.reverb.wet_db = -6.0f;
        rig.mixer.add_bus_effect(6, fx);
        rig.run(kRate / 2);
        const double after = rms_db(rig, kRate / 2 + 1024, kRate / 2 + 1024 + 4800);
        // 3 s decay: 20 dB/s, so about -2 dB over the ~0.11 s between the windows, plus the -6 dB.
        check(after < before - 6.5 && after > before - 10.0,
              "a reverb re-added keeping state keeps its tail: %.1f dB, then %.1f dB at wet -6 dB", before, after);
    }

    // 5. The HF decay ratio: at 25% the high band falls faster than the low band.
    {
        Rig rig(kRate);
        rig.mixer.set_bus(5, 0, 1.0f, 1.0f);
        Mixer::BusEffect fx;
        fx.kind = Mixer::BusEffect::Kind::Reverb;
        fx.reverb.decay_ms = 2000.0f;
        fx.reverb.hf_decay_ratio = 25.0f;
        fx.reverb.hf_reference_hz = 4000.0f;
        fx.reverb.wet_db = 0.0f;
        fx.reverb.dry_db = -80.0f;
        rig.mixer.add_bus_effect(5, fx);
        Source s;
        s.clip = click_clip("click_hf", 1024, 0.9f);
        rig.mixer.set_source_bus(s, 5, 1.0f);
        rig.mixer.play(s);
        rig.run(kRate);
        // Band energies by a DFT over 100 ms Hann windows: 200-400 Hz and 5-7 kHz.
        auto band = [&](int64_t from, double f0, double f1) {
            const int N = 4800;
            double e = 0;
            for (double f = f0; f <= f1; f += 10.0 * kRate / N) {
                double re = 0, im = 0;
                for (int i = 0; i < N; i++) {
                    const double w = 2 * kPi * f * i / kRate;
                    const double v = rig.l(from + i) * (0.5 - 0.5 * std::cos(2 * kPi * i / N));  // Hann
                    re += v * std::cos(w);
                    im -= v * std::sin(w);
                }
                e += re * re + im * im;
            }
            return e;
        };
        const double lo_drop = 10 * std::log10(band(kRate / 10, 200, 400) / std::max(1e-30, band(kRate / 2, 200, 400)));
        const double hi_drop = 10 * std::log10(band(kRate / 10, 5000, 7000) / std::max(1e-30, band(kRate / 2, 5000, 7000)));
        // 0.4 s apart: the low band falls about 0.4 * 30 = 12 dB (decay 2 s), 5-7 kHz at least 3x as much.
        check(lo_drop > 8.0 && lo_drop < 16.0 && hi_drop > 3.0 * lo_drop,
              "HF decay ratio 25%%: 5-7 kHz falls %.1f dB in 0.4 s, 200-400 Hz %.1f dB", hi_drop, lo_drop);
    }

    // 6. Clearing or shrinking bus reverb effects retires Reverb* back to collect() (zero leaks, zero mixer frees).
    {
        const size_t base_bytes = Reverb::live_bytes();
        Rig rig(kRate);
        rig.mixer.set_bus(7, 0, 1.0f, 1.0f);
        Mixer::BusEffect rev;
        rev.kind = Mixer::BusEffect::Kind::Reverb;
        rev.reverb.decay_ms = 2000.0f;
        rev.reverb.wet_db = 0.0f;
        rev.reverb.dry_db = -80.0f;

        // Add two reverbs to bus 7.
        rig.mixer.add_bus_effect(7, rev);
        rig.mixer.add_bus_effect(7, rev);
        rig.run(1024);
        const size_t two_bytes = Reverb::live_bytes() - base_bytes;
        const size_t one_bytes = two_bytes / 2;
        check(two_bytes > 0 && two_bytes == one_bytes * 2,
              "bus reverb lifetime: two reverbs allocate %llu bytes", (unsigned long long)two_bytes);

        // Full reset clear with 0 effects: mixer thread must not delete; collect() drops live_bytes back to base.
        rig.mixer.clear_bus_effects(7, true);
        rig.mixer.flush_staged();
        std::vector<float> tmp(1024 * 2);
        uint64_t mixer_frees = 0;
        {
            TrackHeap th;
            rig.mixer.render(tmp.data(), 1024);
            mixer_frees = th.frees();
        }
        rig.mixer.collect();
        check(mixer_frees == 0 && Reverb::live_bytes() == base_bytes,
              "bus reverb lifetime: clear_bus_effects(reset=true) releases all reverbs on collect() (mixer_frees=%llu live=%llu)",
              (unsigned long long)mixer_frees, (unsigned long long)(Reverb::live_bytes() - base_bytes));

        // Re-add two reverbs, then shrink to one with reset_state=true: only one reverb stays live.
        rig.mixer.add_bus_effect(7, rev);
        rig.mixer.add_bus_effect(7, rev);
        rig.run(1024);
        rig.mixer.clear_bus_effects(7, true);
        rig.mixer.add_bus_effect(7, rev);
        rig.mixer.flush_staged();
        {
            TrackHeap th;
            rig.mixer.render(tmp.data(), 1024);
            mixer_frees = th.frees();
        }
        rig.mixer.collect();
        check(mixer_frees == 0 && Reverb::live_bytes() - base_bytes == one_bytes,
              "bus reverb lifetime: shrink with reset=true keeps exactly one reverb (mixer_frees=%llu live=%llu want=%llu)",
              (unsigned long long)mixer_frees, (unsigned long long)(Reverb::live_bytes() - base_bytes),
              (unsigned long long)one_bytes);

        // Re-add second reverb, then shrink with reset_state=false: a subsequent preserve-clear retires the dropped slot.
        rig.mixer.add_bus_effect(7, rev);
        rig.run(1024);
        check(Reverb::live_bytes() - base_bytes == two_bytes,
              "bus reverb lifetime: re-growing to two reverbs allocates second reverb");
        rig.mixer.clear_bus_effects(7, false);
        rig.mixer.add_bus_effect(7, rev);
        rig.run(1024);
        rig.mixer.clear_bus_effects(7, false);
        rig.mixer.add_bus_effect(7, rev);
        rig.mixer.flush_staged();
        {
            TrackHeap th;
            rig.mixer.render(tmp.data(), 1024);
            mixer_frees = th.frees();
        }
        rig.mixer.collect();
        check(mixer_frees == 0 && Reverb::live_bytes() - base_bytes == one_bytes,
              "bus reverb lifetime: preserve-clear after shrink retires unpreserved slot (mixer_frees=%llu live=%llu want=%llu)",
              (unsigned long long)mixer_frees, (unsigned long long)(Reverb::live_bytes() - base_bytes),
              (unsigned long long)one_bytes);

        // Split clear(false) -> set_bus -> add_bus_effect still preserves slot 0 without nulling or leaking it.
        rig.mixer.clear_bus_effects(7, false);
        rig.mixer.set_bus(7, 0, 1.0f, 1.0f);
        rig.mixer.add_bus_effect(7, rev);
        rig.run(1024);
        check(Reverb::live_bytes() - base_bytes == one_bytes,
              "bus reverb lifetime: split preserve-clear and add keeps active reverb alive (%llu)",
              (unsigned long long)(Reverb::live_bytes() - base_bytes));

        // Final reset clear drops back to base_bytes.
        rig.mixer.clear_bus_effects(7, true);
        rig.run(1024);
        check(Reverb::live_bytes() == base_bytes,
              "bus reverb lifetime: final clear returns live_bytes to baseline (%llu)",
              (unsigned long long)(Reverb::live_bytes() - base_bytes));
    }
}

void test_silent_stream_fast_path() {
    std::printf("Silent worker-backed stream fast path:\n");
    constexpr int kRate = 44100;
    constexpr int kLength = 20000;
    auto bank = std::make_shared<MemoryBytes>(make_vorbis_bank(kLength, 0, nullptr));
    std::string error;
    auto clip = ClipAudio::load("silent_vorbis", bank, LoadType::CompressedInMemory, &error);
    const auto ref = clip ? decode_all(*clip, 0) : std::vector<float>();
    check(clip && ref.size() >= size_t(kLength) * 2, "decoded reference Vorbis clip for silent fast path");
    if (!clip || ref.size() < size_t(kLength) * 2) return;

    auto cfg = Rig::cfg(kRate, 32, 512);
    Rig rig(cfg);
    rig.mixer.set_bus(7, 0, 1.0f, 1.0f);
    Source s;
    s.clip = clip;
    s.volume = 0.0f;
    rig.mixer.set_source_bus(s, 7, 1.0f);
    rig.mixer.play(s);
    rig.run(4096);
    float max_silent = 0.0f;
    for (int i = 0; i < 4096; i++)
        max_silent = std::max(max_silent, std::max(std::fabs(rig.l(i)), std::fabs(rig.r(i))));
    check(max_silent == 0.0f && rig.mixer.is_playing(s), "zero-volume Vorbis stream stays silent and keeps playing");

    s.volume = 1.0f;
    rig.mixer.update_params(s);
    rig.run(4096);
    // After the gain ramp (~256 frames), samples must match the decoded reference at the exact elapsed offset.
    float worst = 0.0f;
    for (int i = 4096 + 512; i < 8192; i++) {
        worst = std::max(worst, std::fabs(rig.l(i) - ref[2 * size_t(i)]));
        worst = std::max(worst, std::fabs(rig.r(i) - ref[2 * size_t(i) + 1]));
    }
    check(worst < 1e-4f && rig.mixer.stats().underruns.load() == 0,
          "unmuted Vorbis stream resumes frame-exact after silent fast path (worst=%.6f)", double(worst));
}

void test_bus_gain_and_silent_voice_ranking() {
    std::printf("Voice ranking (bus gain, silent exclusion, non-looping/newest tie-break):\n");
    constexpr int kRate = 48000;
    auto dc = ClipAudio::from_pcm16("dc", std::vector<int16_t>(kRate, 16384), 1, kRate);  // 0.5 linear

    // 1. Muted / zero-volume voice with priority=0 must NOT steal the sole real-voice slot from an
    //    audible priority=128 voice.
    {
        Rig rig(kRate, 1, 8);
        Source muted_hi, zero_hi, audible_lo;
        muted_hi.clip = zero_hi.clip = audible_lo.clip = dc;
        muted_hi.loop = zero_hi.loop = audible_lo.loop = true;
        muted_hi.priority = 0;
        muted_hi.mute = true;
        muted_hi.volume = 1.0f;
        zero_hi.priority = 0;
        zero_hi.volume = 0.0f;
        audible_lo.priority = 128;
        audible_lo.volume = 0.5f;  // 0.25 output
        rig.mixer.play(muted_hi);
        rig.mixer.play(zero_hi);
        rig.mixer.play(audible_lo);
        rig.run(2048);
        check(std::fabs(rig.l(2047) - 0.25f) < 0.002f,
              "muted/zero-vol priority=0 voices do not steal real slot from audible priority=128 (got %.4f)",
              double(rig.l(2047)));
    }

    // 2. AudioMixerGroup bus faded to 0 (-80 dB), both directly and via a faded parent bus:
    //    priority=0 voices on the faded bus drop to audibility==0 and do NOT steal real slots
    //    from audible priority=128 voices on an active UI bus.
    {
        Rig rig(kRate, 1, 8);
        rig.mixer.set_bus(1, 0, 0.0f, 1.0f);  // parent gameplay bus faded to 0 (-80 dB)
        rig.mixer.set_bus(2, 1, 1.0f, 1.0f);  // child gameplay bus (inherits 0 from parent!)
        rig.mixer.set_bus(3, 0, 1.0f, 1.0f);  // active UI SFX bus
        Source faded_gp, ui_sfx;
        faded_gp.clip = ui_sfx.clip = dc;
        faded_gp.loop = true;
        faded_gp.priority = 0;
        faded_gp.volume = 1.0f;
        ui_sfx.loop = false;
        ui_sfx.priority = 128;
        ui_sfx.volume = 0.6f;  // 0.30 output
        rig.mixer.set_source_bus(faded_gp, 2, 1.0f);
        rig.mixer.set_source_bus(ui_sfx, 3, 1.0f);
        rig.mixer.play(faded_gp);
        rig.mixer.play(ui_sfx);
        rig.run(2048);
        check(std::fabs(rig.l(2047) - 0.30f) < 0.002f,
              "faded parent bus priority=0 voice does not steal real slot from audible UI bus (got %.4f)",
              double(rig.l(2047)));

        // Restoring parent bus gain to 1.0 immediately promotes priority=0 gameplay voice back to real!
        rig.mixer.set_bus(1, 0, 1.0f, 1.0f);
        rig.run(2048);
        check(std::fabs(rig.l(4095) - 0.50f) < 0.002f,
              "restoring parent bus gain promotes priority=0 gameplay voice back to real (got %.4f)",
              double(rig.l(4095)));
    }

    // 3. Equal priority & equal audibility tie-breakers:
    //    (a) non-looping one-shot SFX beats looping ambience;
    //    (b) among two non-looping voices at equal priority/audibility, newer voice beats older voice.
    {
        Rig rig(kRate, 1, 8);
        auto dc_lo = ClipAudio::from_pcm16("dc_lo", std::vector<int16_t>(kRate, 8192), 1, kRate);   // 0.25
        auto dc_hi = ClipAudio::from_pcm16("dc_hi", std::vector<int16_t>(kRate, 24576), 1, kRate);  // 0.75
        Source ambient, sfx_old, sfx_new;
        ambient.clip = dc_lo;
        ambient.loop = true;
        ambient.priority = 128;
        ambient.volume = 1.0f;
        sfx_old.clip = dc_hi;
        sfx_old.loop = false;
        sfx_old.priority = 128;
        sfx_old.volume = 1.0f;
        rig.mixer.play(ambient);
        rig.mixer.play(sfx_old);
        rig.run(2048);
        check(std::fabs(rig.l(2047) - 0.75f) < 0.002f,
              "equal priority/audibility tie-break: non-looping SFX beats looping ambience (got %.4f)",
              double(rig.l(2047)));

        sfx_new.clip = dc_lo;
        sfx_new.loop = false;
        sfx_new.priority = 128;
        sfx_new.volume = 1.0f;
        rig.mixer.play(sfx_new);
        rig.run(2048);
        check(std::fabs(rig.l(4095) - 0.25f) < 0.002f,
              "equal priority/audibility tie-break: newer non-looping voice beats older voice (got %.4f)",
              double(rig.l(4095)));
    }
}

void test_1to1_fast_path_parity() {
    std::printf("1:1 fast path parity with general resampler:\n");
    constexpr int kRate = 48000;

    // A 3-channel clip with channel 2 == 0 produces identical stereo samples in Voice::pull()
    // (L + kInvSqrt2 * 0 == L, R + kInvSqrt2 * 0 == R) while bypassing the 1:1 mono/stereo fast
    // path and running the general scalar resampler loop, giving an exact A/B reference.
    auto make_pair = [&](int ch, int len, int seed) {
        std::vector<int16_t> fast_pcm(size_t(len) * size_t(ch));
        std::vector<int16_t> ref_pcm(size_t(len) * 3);
        for (int i = 0; i < len; i++) {
            const int16_t lv = int16_t((((i * 37 + seed * 131) % 24001) - 12000));
            const int16_t rv = ch == 2 ? int16_t((((i * 53 + seed * 97 + 4000) % 24001) - 12000)) : lv;
            if (ch == 1) {
                fast_pcm[size_t(i)] = lv;
            } else {
                fast_pcm[size_t(i) * 2] = lv;
                fast_pcm[size_t(i) * 2 + 1] = rv;
            }
            ref_pcm[size_t(i) * 3] = lv;
            ref_pcm[size_t(i) * 3 + 1] = rv;
            ref_pcm[size_t(i) * 3 + 2] = 0;
        }
        return std::make_pair(ClipAudio::from_pcm16("fast", std::move(fast_pcm), ch, kRate),
                              ClipAudio::from_pcm16("ref", std::move(ref_pcm), 3, kRate));
    };

    auto compare_buffers = [](const std::vector<float>& a, const std::vector<float>& b) {
        if (a.size() != b.size()) return int64_t(-1);
        int64_t diffs = 0;
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i] != b[i]) diffs++;
        }
        return diffs;
    };

    // 1. Mono & stereo, non-looping and looping, across chunk/block/short-length boundaries.
    const int lengths[] = {1, 2, 3, 4, 5, 255, 256, 257, 513, 1024, 1500};
    int64_t total_diffs = 0;
    int playing_mismatches = 0;
    for (int ch : {1, 2}) {
        for (bool loop : {false, true}) {
            for (int len : lengths) {
                auto [fast_clip, ref_clip] = make_pair(ch, len, len + ch * 17 + (loop ? 7 : 0));
                Rig fast_rig(kRate), ref_rig(kRate);
                Source fs, rs;
                fs.clip = fast_clip;
                rs.clip = ref_clip;
                fs.loop = rs.loop = loop;
                fs.volume = rs.volume = 0.75f;
                fs.pan = rs.pan = (ch == 1) ? -0.35f : 0.45f;
                fast_rig.mixer.play(fs);
                ref_rig.mixer.play(rs);
                const int64_t render_frames = loop ? 3072 : std::max<int64_t>(2048, ((len + 1023) / 1024 + 1) * 1024);
                fast_rig.run(render_frames);
                ref_rig.run(render_frames);
                total_diffs += compare_buffers(fast_rig.out, ref_rig.out);
                if (fast_rig.mixer.is_playing(fs) != ref_rig.mixer.is_playing(rs)) playing_mismatches++;
            }
        }
    }
    check(total_diffs == 0 && playing_mismatches == 0,
          "1:1 fast path bit-exact across mono/stereo, loop/oneshot, lengths 1..1500 (diffs=%lld, playing_mismatch=%d)",
          (long long)total_diffs, playing_mismatches);

    // 2. Scheduled mid-block start & scheduled end, multiple pan settings, and multi-voice accumulation.
    {
        auto [fast_m, ref_m] = make_pair(1, 2000, 11);
        auto [fast_s, ref_s] = make_pair(2, 2000, 29);
        Rig fast_rig(kRate), ref_rig(kRate);
        Source fm, rm, fs, rs;
        fm.clip = fast_m;
        rm.clip = ref_m;
        fs.clip = fast_s;
        rs.clip = ref_s;
        fm.volume = rm.volume = 0.4f;
        fm.pan = rm.pan = -1.0f;
        fs.volume = rs.volume = 0.35f;
        fs.pan = rs.pan = 0.6f;
        fast_rig.mixer.play(fm, Mixer::When::AtDsp, 137.0 / kRate);
        ref_rig.mixer.play(rm, Mixer::When::AtDsp, 137.0 / kRate);
        fast_rig.mixer.set_scheduled_end(fm, 1037.0 / kRate);
        ref_rig.mixer.set_scheduled_end(rm, 1037.0 / kRate);
        fast_rig.mixer.play(fs, Mixer::When::AtDsp, 53.0 / kRate);
        ref_rig.mixer.play(rs, Mixer::When::AtDsp, 53.0 / kRate);
        fast_rig.mixer.set_scheduled_end(fs, 1891.0 / kRate);
        ref_rig.mixer.set_scheduled_end(rs, 1891.0 / kRate);
        fast_rig.run(3072);
        ref_rig.run(3072);
        const int64_t diffs = compare_buffers(fast_rig.out, ref_rig.out);
        check(diffs == 0 && !fast_rig.mixer.is_playing(fm) && !fast_rig.mixer.is_playing(fs),
              "1:1 fast path scheduled start/end + multi-voice sum bit-exact (diffs=%lld)", (long long)diffs);
    }

    // 3. Dynamic loop toggle off mid-stream + bus routing (ramped & steady fader/send/parent sum).
    {
        auto [fast_clip, ref_clip] = make_pair(2, 700, 43);
        Rig fast_rig(kRate), ref_rig(kRate);
        for (Rig* r : {&fast_rig, &ref_rig}) {
            r->mixer.set_bus(1, 0, 0.8f, 0.9f);   // parent bus (steady gain + post gain != 1)
            r->mixer.set_bus(2, 1, 0.6f, 1.0f);   // child bus (post gain == 1)
            r->mixer.set_bus(3, 0, 1.0f, 0.5f);   // send target bus
            r->mixer.set_bus_send(2, 3, 0.25f);
        }
        Source fs, rs;
        fs.clip = fast_clip;
        rs.clip = ref_clip;
        fs.loop = rs.loop = true;
        fs.volume = rs.volume = 0.5f;
        fast_rig.mixer.set_source_bus(fs, 2, 1.0f);
        ref_rig.mixer.set_source_bus(rs, 2, 1.0f);
        fast_rig.mixer.play(fs);
        ref_rig.mixer.play(rs);
        fast_rig.run(1024);
        ref_rig.run(1024);
        // Ramp bus gains and send gain while toggling loop off.
        for (Rig* r : {&fast_rig, &ref_rig}) {
            r->mixer.set_bus(2, 1, 0.35f, 0.7f);
            r->mixer.set_bus_send(2, 3, 0.1f);
        }
        fast_rig.mixer.set_loop(fs, false);
        ref_rig.mixer.set_loop(rs, false);
        fast_rig.run(2048);
        ref_rig.run(2048);
        const int64_t diffs = compare_buffers(fast_rig.out, ref_rig.out);
        check(diffs == 0 && !fast_rig.mixer.is_playing(fs) && !ref_rig.mixer.is_playing(rs),
              "1:1 fast path loop toggle + bus fader/send/parent sum bit-exact (diffs=%lld)", (long long)diffs);
    }

    // 4. Mid-stream pitch transitions (1:1 -> 1.05 -> 0.73 -> 1.0): verifies v.cur/v.next handoff
    //    and that returning to pitch 1.0 with non-zero v.frac stays off the 1:1 fast path.
    {
        int64_t diffs = 0;
        for (int ch : {1, 2}) {
            auto [fast_clip, ref_clip] = make_pair(ch, 8000, 61 + ch);
            Rig fast_rig(kRate), ref_rig(kRate);
            Source fs, rs;
            fs.clip = fast_clip;
            rs.clip = ref_clip;
            fs.loop = rs.loop = true;
            fs.volume = rs.volume = 0.7f;
            fs.pan = rs.pan = ch == 1 ? 0.25f : -0.3f;
            fast_rig.mixer.play(fs);
            ref_rig.mixer.play(rs);
            fast_rig.run(1024);
            ref_rig.run(1024);
            for (float p : {1.05f, 0.73f, 1.0f}) {
                fs.pitch = rs.pitch = p;
                fast_rig.mixer.update_params(fs);
                ref_rig.mixer.update_params(rs);
                fast_rig.run(p == 1.0f ? 2048 : 1024);
                ref_rig.run(p == 1.0f ? 2048 : 1024);
            }
            diffs += compare_buffers(fast_rig.out, ref_rig.out);
        }
        check(diffs == 0,
              "1:1 fast path mid-stream pitch transitions (1->1.05->0.73->1) bit-exact (diffs=%lld)",
              (long long)diffs);
    }

    // Spatial stereo sums the two input channels before accumulating into the destination.
    // Exercise non-integral phase on both sides of short loop and chunk boundaries.
    for (int len : {7, 255, 256, 257, 1027}) {
        auto [fast_clip, ref_clip] = make_pair(2, len, 47);
        Rig fast(kRate), ref(kRate);
        Source x, y;
        x.clip = fast_clip;
        y.clip = ref_clip;
        x.loop = y.loop = true;
        x.volume = y.volume = 2.5f;
        x.spatial_pan = y.spatial_pan = {.7f, -.8f, .3f, true};
        fast.mixer.play(x);
        ref.mixer.play(y);
        fast.run(1024);
        ref.run(1024);
        for (float pitch : {.125f, .91875f, 1.33f, 2.75f, 1.f}) {
            x.pitch = y.pitch = pitch;
            x.pan = y.pan = pitch > 1 ? -.75f : .45f;
            fast.mixer.update_params(x);
            ref.mixer.update_params(y);
            fast.run(1024);
            ref.run(1024);
        }
        fast.mixer.set_loop(x, false);
        ref.mixer.set_loop(y, false);
        fast.run(2048);
        ref.run(2048);
        check(!fast.mixer.is_playing(x) && !ref.mixer.is_playing(y) && compare_buffers(fast.out, ref.out) == 0,
              "spatial stereo crossfeed, ramps, clipping and pitch match scalar reference (length %d)", len);
    }

    // Hold the bank closed until Play has panned the declared format. Once it opens,
    // the mono samples must still use both columns of that stereo gain matrix.
    for (int declared : {0, 2}) {
        for (float pitch : {1.f, .75f}) {
            BankSpec spec;
            spec.channels = 1;
            spec.samples = 2048;
            std::vector<int16_t> pcm;
            auto bytes = std::make_shared<GatedBytes>(make_bank(spec, &pcm));
            std::vector<int16_t> ref_pcm(pcm.size() * 3);
            for (size_t i = 0; i < pcm.size(); ++i) ref_pcm[3 * i] = ref_pcm[3 * i + 1] = pcm[i];

            RtRig fast(44100);
            Rig ref(44100);
            Source x, y;
            x.clip = ClipAudio::deferred("deferred mono", LoadType::Streaming, declared, 44100, spec.samples,
                                         [bytes](std::string*, double*) { return bytes; });
            y.clip = ClipAudio::from_pcm16("ref", std::move(ref_pcm), 3, 44100);
            x.spatial_pan = y.spatial_pan = {.7f, -.8f, .3f, true};
            x.pitch = y.pitch = pitch;
            fast.mixer.play(x);
            bytes->open_all = true;
            const bool opened = wait_for([&] { return x.stream && x.stream->opened(); });
            ref.mixer.play(y);
            fast.run(1024);
            ref.run(1024);
            check(opened && x.clip->channels() == 1 && ref.l(512) != 0 && compare_buffers(fast.out, ref.out) == 0,
                  "deferred mono crossfeed matches scalar reference (declared %d, pitch %.2f)", declared, pitch);
        }
    }

    // 5. Mid-stream gain ramp and filter toggle (1:1 -> ramped/filtered -> 1:1).
    {
        int64_t diffs = 0;
        for (int ch : {1, 2}) {
            auto [fast_clip, ref_clip] = make_pair(ch, 8000, 79 + ch);
            Rig fast_rig(kRate), ref_rig(kRate);
            Source fs, rs;
            fs.clip = fast_clip;
            rs.clip = ref_clip;
            fs.loop = rs.loop = true;
            fs.volume = rs.volume = 0.8f;
            fast_rig.mixer.play(fs);
            ref_rig.mixer.play(rs);
            fast_rig.run(1024);
            ref_rig.run(1024);
            // Ramp volume down + enable low-pass filter (forces general path).
            fs.volume = rs.volume = 0.4f;
            fs.filters.low_hz = rs.filters.low_hz = 2000.0f;
            fs.filters.low_q = rs.filters.low_q = 1.0f;
            fast_rig.mixer.update_params(fs);
            ref_rig.mixer.update_params(rs);
            fast_rig.run(1024);
            ref_rig.run(1024);
            // Disable filter and settle back into 1:1 bulk fast path.
            fs.filters.low_hz = rs.filters.low_hz = 0.0f;
            fast_rig.mixer.update_params(fs);
            ref_rig.mixer.update_params(rs);
            fast_rig.run(2048);
            ref_rig.run(2048);
            // Trigger gain/pan-only ramp block, then return to steady 1:1 fast path.
            fs.volume = rs.volume = 0.9f;
            fs.pan = rs.pan = -0.5f;
            fast_rig.mixer.update_params(fs);
            ref_rig.mixer.update_params(rs);
            fast_rig.run(2048);
            ref_rig.run(2048);
            diffs += compare_buffers(fast_rig.out, ref_rig.out);
        }
        check(diffs == 0,
              "1:1 fast path mid-stream gain ramp and filter toggle (1:1->ramp/filter->1:1) bit-exact (diffs=%lld)",
              (long long)diffs);
    }

    // 6. Boundary loop=false right at length-1 (next_wrapped -> held_valid) and toggling loop=true back before wrap.
    {
        int64_t diffs = 0;
        int play_mismatch = 0;
        constexpr int kBoundaryLen = 1025;  // after 1024 frames at 1:1, cur_index == 1024 == L - 1, next_wrapped == true
        for (int ch : {1, 2}) {
            // (a) Toggle loop=false at L-1 and let the voice end cleanly.
            {
                auto [fast_clip, ref_clip] = make_pair(ch, kBoundaryLen, 101 + ch);
                Rig fast_rig(kRate), ref_rig(kRate);
                Source fs, rs;
                fs.clip = fast_clip;
                rs.clip = ref_clip;
                fs.loop = rs.loop = true;
                fast_rig.mixer.play(fs);
                ref_rig.mixer.play(rs);
                fast_rig.run(1024);
                ref_rig.run(1024);
                fast_rig.mixer.set_loop(fs, false);
                ref_rig.mixer.set_loop(rs, false);
                fast_rig.run(1024);
                ref_rig.run(1024);
                diffs += compare_buffers(fast_rig.out, ref_rig.out);
                if (fast_rig.mixer.is_playing(fs) || ref_rig.mixer.is_playing(rs)) play_mismatch++;
            }
            // (b) Toggle loop=false at L-1, render 1 frame at pitch=0.5 (populates held_valid without
            //     wrapping), then toggle loop=true, finish the half-step wrap (frac returns to 0),
            //     and resume pitch=1.0 on the 1:1 bulk fast path.
            {
                auto [fast_clip, ref_clip] = make_pair(ch, kBoundaryLen, 113 + ch);
                auto cfg = Rig::cfg(kRate, 32, 512);
                cfg.block = 1;
                Rig fast_rig(cfg), ref_rig(cfg);
                Source fs, rs;
                fs.clip = fast_clip;
                rs.clip = ref_clip;
                fs.loop = rs.loop = true;
                fast_rig.mixer.play(fs);
                ref_rig.mixer.play(rs);
                fast_rig.run(1024);
                ref_rig.run(1024);
                fast_rig.mixer.set_loop(fs, false);
                ref_rig.mixer.set_loop(rs, false);
                fs.pitch = rs.pitch = 0.5f;
                fast_rig.mixer.update_params(fs);
                ref_rig.mixer.update_params(rs);
                fast_rig.run(1);  // cur_index stays L-1, next_wrapped->held_valid, frac becomes 0.5
                ref_rig.run(1);
                fast_rig.mixer.set_loop(fs, true);
                ref_rig.mixer.set_loop(rs, true);
                fast_rig.run(1);  // consumes held_valid on wrap, cur_index=0, frac returns to 0
                ref_rig.run(1);
                fs.pitch = rs.pitch = 1.0f;
                fast_rig.mixer.update_params(fs);
                ref_rig.mixer.update_params(rs);
                fast_rig.run(2048);  // back on 1:1 bulk fast path across another wrap
                ref_rig.run(2048);
                diffs += compare_buffers(fast_rig.out, ref_rig.out);
                if (!fast_rig.mixer.is_playing(fs) || !ref_rig.mixer.is_playing(rs)) play_mismatch++;
            }
        }
        check(diffs == 0 && play_mismatch == 0,
              "1:1 fast path boundary loop=false at L-1 (held_valid) and restore bit-exact (diffs=%lld, play=%d)",
              (long long)diffs, play_mismatch);
    }

    // 7. Vorbis stereo & mono decode parity (verifies single-pass stereo interleave with distinct
    //    L/R channels and channel order, plus mono channels_ == 1 memcpy path).
    {
        auto make_vorbis_sine_bank = [](int channels, int64_t samples) {
            auto put32 = [](std::vector<uint8_t>& v, uint32_t x) {
                for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (8 * i)));
            };
            vorbis_info vi;
            vorbis_info_init(&vi);
            vorbis_encode_init_vbr(&vi, channels, 44100, 1.0f);
            vorbis_comment vc;
            vorbis_comment_init(&vc);
            vorbis_dsp_state vd;
            vorbis_analysis_init(&vd, &vi);
            vorbis_block vb;
            vorbis_block_init(&vd, &vb);
            ogg_packet id, comment, setup;
            vorbis_analysis_headerout(&vd, &vc, &id, &comment, &setup);
            const uint32_t crc = crc32(setup.packet, size_t(setup.bytes));
            std::vector<uint8_t> data;
            auto drain = [&] {
                while (vorbis_analysis_blockout(&vd, &vb) == 1) {
                    vorbis_analysis(&vb, nullptr);
                    vorbis_bitrate_addblock(&vb);
                    ogg_packet op;
                    while (vorbis_bitrate_flushpacket(&vd, &op)) {
                        data.push_back(uint8_t(op.bytes & 0xff));
                        data.push_back(uint8_t(op.bytes >> 8));
                        data.insert(data.end(), op.packet, op.packet + op.bytes);
                    }
                }
            };
            for (int64_t at = 0; at < samples; at += 1024) {
                const int n = int(std::min<int64_t>(1024, samples - at));
                float** buf = vorbis_analysis_buffer(&vd, n);
                for (int i = 0; i < n; i++) {
                    const double t = double(at + i) / 44100.0;
                    buf[0][i] = 0.5f * float(std::sin(2 * kPi * 440.0 * t));
                    if (channels == 2) buf[1][i] = -0.35f * float(std::sin(2 * kPi * 880.0 * t));
                }
                vorbis_analysis_wrote(&vd, n);
                drain();
            }
            vorbis_analysis_wrote(&vd, 0);
            drain();
            vorbis_block_clear(&vb);
            vorbis_dsp_clear(&vd);
            vorbis_comment_clear(&vc);
            vorbis_info_clear(&vi);
            std::vector<uint8_t> sh;
            const uint64_t ch_bit = channels == 2 ? 1ull : 0ull;
            const uint64_t packed = 1ull | 8ull << 1 | ch_bit << 5 | uint64_t(samples) << 34;
            put32(sh, uint32_t(packed));
            put32(sh, uint32_t(packed >> 32));
            put32(sh, 0u | 8u << 1 | 11u << 25);
            put32(sh, crc);
            put32(sh, 0);
            std::vector<uint8_t> bank = {'F', 'S', 'B', '5'};
            put32(bank, 1);
            put32(bank, 1);
            put32(bank, uint32_t(sh.size()));
            put32(bank, 0);
            put32(bank, uint32_t(data.size()));
            put32(bank, uint32_t(Codec::Vorbis));
            bank.resize(0x3c, 0);
            bank.insert(bank.end(), sh.begin(), sh.end());
            bank.insert(bank.end(), data.begin(), data.end());
            return bank;
        };

        constexpr int64_t kVorbisFrames = 4096;
        // Stereo: distinct 440 Hz L and inverted 880 Hz R verify exact L/R interleave and order.
        {
            auto bank = std::make_shared<MemoryBytes>(make_vorbis_sine_bank(2, kVorbisFrames));
            std::string err;
            auto clip = ClipAudio::load("vorbis-stereo-interleave", bank, LoadType::CompressedInMemory, &err);
            check(clip != nullptr && clip->channels() == 2, "loaded synthetic stereo Vorbis clip");
            if (clip) {
                const auto pcm = decode_all(*clip, 0);
                float max_err_l = 0.0f, max_err_r = 0.0f, max_lr_diff = 0.0f;
                for (int64_t i = 256; i < kVorbisFrames - 256; i++) {
                    const double t = double(i) / 44100.0;
                    const float want_l = 0.5f * float(std::sin(2 * kPi * 440.0 * t));
                    const float want_r = -0.35f * float(std::sin(2 * kPi * 880.0 * t));
                    const float got_l = pcm[size_t(i) * 2];
                    const float got_r = pcm[size_t(i) * 2 + 1];
                    max_err_l = std::max(max_err_l, std::fabs(got_l - want_l));
                    max_err_r = std::max(max_err_r, std::fabs(got_r - want_r));
                    max_lr_diff = std::max(max_lr_diff, std::fabs(got_l - got_r));
                }
                check(pcm.size() == size_t(kVorbisFrames) * 2 && max_err_l < 0.02f && max_err_r < 0.02f &&
                          max_lr_diff > 0.5f,
                      "stereo Vorbis interleave preserves distinct L/R channels & order (len=%llu errL=%.4f errR=%.4f lrDiff=%.3f)",
                      (unsigned long long)pcm.size(), double(max_err_l), double(max_err_r), double(max_lr_diff));
            }
        }
        // Mono: exercises VorbisDecoder::read channels_ == 1 memcpy fast path.
        {
            auto bank = std::make_shared<MemoryBytes>(make_vorbis_sine_bank(1, kVorbisFrames));
            std::string err;
            auto clip = ClipAudio::load("vorbis-mono-memcpy", bank, LoadType::CompressedInMemory, &err);
            check(clip != nullptr && clip->channels() == 1, "loaded synthetic mono Vorbis clip");
            if (clip) {
                const auto pcm = decode_all(*clip, 0);
                float max_err = 0.0f, peak = 0.0f;
                for (int64_t i = 256; i < kVorbisFrames - 256; i++) {
                    const double t = double(i) / 44100.0;
                    const float want = 0.5f * float(std::sin(2 * kPi * 440.0 * t));
                    const float got = pcm[size_t(i)];
                    max_err = std::max(max_err, std::fabs(got - want));
                    peak = std::max(peak, std::fabs(got));
                }
                check(pcm.size() == size_t(kVorbisFrames) && max_err < 0.02f && peak > 0.45f,
                      "mono Vorbis memcpy path matches encoded sine (len=%llu err=%.4f peak=%.3f)",
                      (unsigned long long)pcm.size(), double(max_err), double(peak));
            }
        }
    }
}

void test_offline_pcm_playback_accuracy() {
    std::printf("Offline PCM playback sample accuracy (scheduled, loop, seek, pitch, fades, overlap):\n");
    constexpr int kRate = 48000;

    // 1. Scheduled playback: PlayScheduled + SetScheduledStartTime (moved later & earlier) + SetScheduledEndTime
    //    (sample-accurate mid-block onset & cutoff, and end <= start silent cutoff).
    {
        Rig rig(kRate);
        rig.run(1024);  // advance DSP clock so schedule times are strictly non-zero
        auto clip_a = ramp_clip("sched_a", 4000, kRate, 100);
        auto clip_b = ramp_clip("sched_b", 4000, kRate, 5000);
        auto clip_c = ramp_clip("sched_c", 4000, kRate, 10000);

        // 1a. Non-block-aligned start (1379) and end (2913) crossing multiple 1024-frame blocks.
        Source s_win;
        s_win.clip = clip_a;
        const int64_t a_start = 1379, a_end = 2913;
        rig.mixer.play(s_win, Mixer::When::AtDsp, double(a_start) / kRate);
        rig.mixer.set_scheduled_end(s_win, double(a_end) / kRate);
        rig.run(4096);  // total rendered: [0, 5120)
        int64_t bad = 0;
        for (int64_t f = 1024; f < 5120; f++) {
            const float want_l = (f >= a_start && f < a_end) ? s16(int((100 + (f - a_start)) % 30000) + 1) : 0.0f;
            const float want_r = -want_l;
            if (rig.l(f) != want_l || rig.r(f) != want_r) bad++;
        }
        check(bad == 0 && !rig.mixer.is_playing(s_win),
              "offline scheduled window [%lld, %lld): bit-exact onset/cutoff across blocks (bad=%lld)",
              (long long)a_start, (long long)a_end, (long long)bad);

        // 1b. SetScheduledStartTime moved LATER (6000 -> 6833) and EARLIER (8500 -> 5555) before onset.
        Source s_later, s_earlier;
        s_later.clip = clip_b;
        s_earlier.clip = clip_c;
        const int64_t e_start = 5555, e_end = 6222;
        const int64_t l_start = 6833, l_end = 7600;
        rig.mixer.play(s_later, Mixer::When::AtDsp, 6000.0 / kRate);
        rig.mixer.set_scheduled_start(s_later, double(l_start) / kRate);
        rig.mixer.set_scheduled_end(s_later, double(l_end) / kRate);
        rig.mixer.play(s_earlier, Mixer::When::AtDsp, 8500.0 / kRate);
        rig.mixer.set_scheduled_start(s_earlier, double(e_start) / kRate);
        rig.mixer.set_scheduled_end(s_earlier, double(e_end) / kRate);
        rig.run(4096);  // total rendered: [0, 9216)
        int64_t bad_move = 0;
        for (int64_t f = 5120; f < 9216; f++) {
            float want_l = 0.0f;
            if (f >= e_start && f < e_end) want_l = s16(int((10000 + (f - e_start)) % 30000) + 1);
            else if (f >= l_start && f < l_end) want_l = s16(int((5000 + (f - l_start)) % 30000) + 1);
            if (rig.l(f) != want_l || rig.r(f) != -want_l) bad_move++;
        }
        check(bad_move == 0 && !rig.mixer.is_playing(s_later) && !rig.mixer.is_playing(s_earlier),
              "offline SetScheduledStartTime moved earlier [%lld,%lld) and later [%lld,%lld): bit-exact (bad=%lld)",
              (long long)e_start, (long long)e_end, (long long)l_start, (long long)l_end, (long long)bad_move);

        // 1c. SetScheduledEndTime <= start produces 0 non-zero frames and ends cleanly.
        Source s_eq, s_before;
        s_eq.clip = clip_a;
        s_before.clip = clip_b;
        const int64_t base = int64_t(rig.out.size() / 2);
        rig.mixer.play(s_eq, Mixer::When::AtDsp, double(base + 500) / kRate);
        rig.mixer.set_scheduled_end(s_eq, double(base + 500) / kRate);
        rig.mixer.play(s_before, Mixer::When::AtDsp, double(base + 700) / kRate);
        rig.mixer.set_scheduled_end(s_before, double(base + 300) / kRate);
        rig.run(2048);
        int64_t nonzero = 0;
        for (int64_t f = base; f < base + 2048; f++)
            if (rig.l(f) != 0.0f || rig.r(f) != 0.0f) nonzero++;
        check(nonzero == 0 && !rig.mixer.is_playing(s_eq) && !rig.mixer.is_playing(s_before),
              "offline SetScheduledEndTime <= start stays completely silent and stops (nonzero=%lld)",
              (long long)nonzero);
    }

    // 2. Looping: bit-exact multi-wrap for prime / non-power-of-two lengths, plus resampled continuous sine
    //    continuity across a prime loop boundary.
    {
        int64_t bad = 0;
        for (int len : {37, 257, 1009, 1531}) {
            Rig rig(kRate);
            Source s;
            s.clip = ramp_clip("prime_loop", len, kRate, 13);
            s.loop = true;
            rig.mixer.play(s);
            constexpr int64_t kFrames = 6144;
            rig.run(kFrames);
            for (int64_t f = 0; f < kFrames; f++) {
                const float want_l = s16(int((13 + (f % len)) % 30000) + 1);
                if (rig.l(f) != want_l || rig.r(f) != -want_l) bad++;
            }
            if (!rig.mixer.is_playing(s)) bad++;
        }
        check(bad == 0, "offline looping bit-exact across prime lengths {37, 257, 1009, 1531} (bad=%lld)",
              (long long)bad);

        // Resampled periodic sine across a prime clip length (1009 @ 44100 Hz -> 48000 Hz output):
        // 11 exact cycles in 1009 samples makes the wrap boundary phase- and slope-continuous.
        constexpr int kClipRate = 44100;
        constexpr int kPrimeLen = 1009;
        const double hz = 11.0 * double(kClipRate) / double(kPrimeLen);
        Rig rig(kRate);
        Source s;
        s.clip = sine_clip("prime_sine", 0, kPrimeLen, kClipRate, hz);
        s.loop = true;
        rig.mixer.play(s);
        constexpr int64_t kFrames = 6144;  // > 5.5 full loop wraps
        rig.run(kFrames);
        double worst = 0.0;
        for (int64_t f = 0; f < kFrames; f++) {
            const double t = double(f) / double(kRate);
            const double ideal = std::sin(2.0 * kPi * hz * t) * 16000.0 / 32768.0;
            worst = std::max(worst, std::fabs(double(rig.l(f)) - ideal));
            worst = std::max(worst, std::fabs(double(rig.r(f)) - ideal));
        }
        check(worst < 2e-3 && rig.mixer.is_playing(s),
              "offline resampled prime-length loop (1009 @ 44.1k->48k): continuous sine across 5+ wraps (worst=%.6f)",
              worst);
    }

    // 3. Seeking mid-playback: forward, backward, near-end (non-looping & looping), and seconds_to_sample.
    {
        // 3a. Non-looping clip: forward seek, backward seek, seconds-based seek, near-end seek to natural EOF.
        Rig rig(kRate);
        constexpr int kLen = 4000;
        Source s;
        s.clip = ramp_clip("seek_oneshot", kLen, kRate, 50);
        rig.mixer.play(s);
        rig.run(1024);  // [0..1023] -> clip [0..1023]
        rig.mixer.set_position(s, 2500);
        rig.run(1024);  // [1024..2047] -> clip [2500..3523]
        rig.mixer.set_position(s, 500);
        rig.run(1024);  // [2048..3071] -> clip [500..1523]
        int64_t sec_frame = 0;
        const bool sec_ok = seconds_to_sample(0.03125f, kRate, sec_frame);  // 1500
        rig.mixer.set_position(s, sec_frame);
        rig.run(1024);  // [3072..4095] -> clip [1500..2523]
        rig.mixer.set_position(s, 3850);
        rig.run(1024);  // [4096..5119] -> clip [3850..3999] (150 frames), then 874 zeros
        int64_t bad = 0;
        auto verify_span = [&](int64_t out_off, int64_t clip_off, int64_t count) {
            for (int64_t i = 0; i < count; i++) {
                const float want_l = (clip_off + i < kLen) ? s16(int((50 + clip_off + i) % 30000) + 1) : 0.0f;
                if (rig.l(out_off + i) != want_l || rig.r(out_off + i) != -want_l) bad++;
            }
        };
        verify_span(0, 0, 1024);
        verify_span(1024, 2500, 1024);
        verify_span(2048, 500, 1024);
        verify_span(3072, 1500, 1024);
        verify_span(4096, 3850, 1024);
        check(sec_ok && sec_frame == 1500 && bad == 0 && !rig.mixer.is_playing(s),
              "offline mid-playback seek (forward, backward, time, near-end EOF): bit-exact (bad=%lld)",
              (long long)bad);

        // 3b. Looping prime-length clip: seek 31 frames before end and verify seamless mid-block wrap.
        Rig lrig(kRate);
        constexpr int kLoopLen = 1531;
        Source ls;
        ls.clip = ramp_clip("seek_loop", kLoopLen, kRate, 77);
        ls.loop = true;
        lrig.mixer.play(ls);
        lrig.run(1024);
        lrig.mixer.set_position(ls, kLoopLen - 31);  // 1500
        lrig.run(1024);
        int64_t lbad = 0;
        for (int64_t i = 0; i < 1024; i++) {
            const int64_t idx = (1500 + i) % kLoopLen;
            const float want_l = s16(int((77 + idx) % 30000) + 1);
            if (lrig.l(1024 + i) != want_l || lrig.r(1024 + i) != -want_l) lbad++;
        }
        check(lbad == 0 && lrig.mixer.is_playing(ls),
              "offline looping seek near end (31 frames before prime wrap): bit-exact (bad=%lld)",
              (long long)lbad);
    }

    // 4. Pitch scaling: exact linear-interpolation ramp at 0.5x & 2.0x, plus 0.75x & 1.5x continuous looping sine.
    {
        // Linear stereo ramp: clip[k] = ((k + 1) * 16) / 32768.0f (exact dyadic floats, no overflow for k < 1024).
        constexpr int kRampLen = 1001;
        std::vector<int16_t> pcm(size_t(kRampLen) * 2);
        for (int k = 0; k < kRampLen; k++) {
            pcm[size_t(k) * 2] = int16_t((k + 1) * 16);
            pcm[size_t(k) * 2 + 1] = int16_t(-pcm[size_t(k) * 2]);
        }
        auto lin_clip = ClipAudio::from_pcm16("lin_ramp", std::move(pcm), 2, kRate);

        // 4a. 0.5x pitch: exact linear interpolation midpoints and exact 2*L - 1 / 2*L duration.
        {
            Rig rig(kRate);
            Source s;
            s.clip = lin_clip;
            s.pitch = 0.5f;
            rig.mixer.play(s);
            rig.run(3072);
            double max_err = 0.0;
            int64_t nonzero_tail = 0;
            // Positions 0.0, 0.5, 1.0, ..., 1000.0 (frames 0..2000); after frame 2001, silent.
            for (int i = 0; i <= (kRampLen - 1) * 2; i++) {
                const double pos = 0.5 * double(i);
                const double want_l = (pos + 1.0) * 16.0 / 32768.0;
                max_err = std::max(max_err, std::fabs(double(rig.l(i)) - want_l));
                max_err = std::max(max_err, std::fabs(double(rig.r(i)) + want_l));
            }
            for (int i = kRampLen * 2; i < 3072; i++)
                if (rig.l(i) != 0.0f || rig.r(i) != 0.0f) nonzero_tail++;
            check(max_err < 1e-6 && nonzero_tail == 0 && !rig.mixer.is_playing(s),
                  "offline pitch 0.5x: exact linear-interp ramp & cutoff (max_err=%.2e, tail=%lld)",
                  max_err, (long long)nonzero_tail);
        }

        // 4b. 2.0x pitch: bit-exact clip[2*i] for odd length 1001 -> 501 active frames (0..500), then exact 0.
        {
            Rig rig(kRate);
            Source s;
            s.clip = lin_clip;
            s.pitch = 2.0f;
            rig.mixer.play(s);
            rig.run(1024);
            int64_t bad = 0;
            for (int i = 0; i < 1024; i++) {
                const float want_l = (i * 2 < kRampLen) ? s16((i * 2 + 1) * 16) : 0.0f;
                if (rig.l(i) != want_l || rig.r(i) != -want_l) bad++;
            }
            check(bad == 0 && !rig.mixer.is_playing(s),
                  "offline pitch 2.0x: bit-exact decimated ramp & exact odd-length cutoff (bad=%lld)",
                  (long long)bad);
        }

        // 4c. Fractional pitch (0.75x and 1.5x) on a looping continuous sine across prime length 1009.
        constexpr int kPrimeLen = 1009;
        const double hz = 11.0 * double(kRate) / double(kPrimeLen);
        auto sine = sine_clip("pitch_sine", 0, kPrimeLen, kRate, hz);
        for (float p : {0.75f, 1.5f}) {
            Rig rig(kRate);
            Source s;
            s.clip = sine;
            s.loop = true;
            s.pitch = p;
            rig.mixer.play(s);
            constexpr int64_t kFrames = 4096;
            rig.run(kFrames);
            double worst = 0.0;
            for (int64_t f = 0; f < kFrames; f++) {
                const double t = double(f) * double(p) / double(kRate);
                const double ideal = std::sin(2.0 * kPi * hz * t) * 16000.0 / 32768.0;
                worst = std::max(worst, std::fabs(double(rig.l(f)) - ideal));
                worst = std::max(worst, std::fabs(double(rig.r(f)) - ideal));
            }
            check(worst < 2.5e-3 && rig.mixer.is_playing(s),
                  "offline pitch %.2fx looping prime sine: continuous across wraps (worst=%.6f)",
                  double(p), worst);
        }
    }

    // 5. Volume & listener gain fades: per-sample monotonicity, bounded step (no click), exact ramp & steady state.
    {
        auto dc = ClipAudio::from_pcm16("fade_dc", std::vector<int16_t>(size_t(kRate), 16384), 1, kRate);  // +0.5
        constexpr int kRamp = 64;
        auto check_ramp = [](const Rig& rig, int64_t base, float from_val, float to_val, const char* label) {
            const float expected_step = std::fabs(to_val - from_val) / float(kRamp);
            const bool rising = to_val >= from_val;
            bool mono = true, bounded = true, no_overshoot = true;
            double max_ramp_err = 0.0, max_steady_err = 0.0;
            float prev = from_val;
            for (int i = 0; i < 1024; i++) {
                const float l = rig.l(base + i), r = rig.r(base + i);
                if (!std::isfinite(l) || !std::isfinite(r) || std::fabs(l - r) > 1e-6f) {
                    mono = false;
                    break;
                }
                if (rising ? (l < prev - 1e-6f) : (l > prev + 1e-6f)) mono = false;
                if (std::fabs(l - prev) > expected_step + 1e-5f) bounded = false;
                if (l < std::min(from_val, to_val) - 1e-6f || l > std::max(from_val, to_val) + 1e-6f)
                    no_overshoot = false;
                if (i < kRamp) {
                    const float want = from_val + (to_val - from_val) * (float(i + 1) / float(kRamp));
                    max_ramp_err = std::max(max_ramp_err, double(std::fabs(l - want)));
                } else {
                    max_steady_err = std::max(max_steady_err, double(std::fabs(l - to_val)));
                }
                prev = l;
            }
            check(mono && bounded && no_overshoot && max_ramp_err < 1e-5 && max_steady_err < 1e-6,
                  "offline %s (%.3f -> %.3f): smooth monotonic ramp, no click/overshoot (ramp_err=%.2e steady=%.2e)",
                  label, double(from_val), double(to_val), max_ramp_err, max_steady_err);
        };

        Rig rig(kRate);
        Source s;
        s.clip = dc;
        s.loop = true;
        s.volume = 1.0f;
        rig.mixer.play(s);
        rig.run(1024);  // steady 0.5

        // Step down 1.0 -> 0.25 (output 0.5 -> 0.125)
        s.volume = 0.25f;
        rig.mixer.update_params(s);
        rig.run(1024);
        check_ramp(rig, 1024, 0.5f, 0.125f, "source volume fade down");

        // Step up 0.25 -> 0.75 (output 0.125 -> 0.375)
        s.volume = 0.75f;
        rig.mixer.update_params(s);
        rig.run(1024);
        check_ramp(rig, 2048, 0.125f, 0.375f, "source volume fade up");

        // Fade to silence 0.75 -> 0.0 (output 0.375 -> 0.0)
        s.volume = 0.0f;
        rig.mixer.update_params(s);
        rig.run(1024);
        check_ramp(rig, 3072, 0.375f, 0.0f, "source volume fade to mute");

        // Listener volume fade 1.0 -> 0.4 on a steady 0.5 source (output 0.5 -> 0.2)
        s.volume = 1.0f;
        rig.mixer.update_params(s);
        rig.run(1024);  // settle back to 0.5
        rig.mixer.set_listener_volume(0.4f);
        rig.run(1024);
        check_ramp(rig, 5120, 0.5f, 0.2f, "listener volume fade");
    }

    // 6. Overlapping voices: concurrent looping voice + scheduled voice + staggered one-shots summed accurately
    //    (every stereo sample verified against analytical sum, with clean cutoffs when finite voices finish).
    {
        Rig rig(kRate);
        constexpr int kLoopLen = 337;   // prime looping clip
        constexpr int kSchedLen = 2000;
        constexpr int kOs1Len = 777;
        constexpr int kOs2Len = 509;
        auto clip_loop = ramp_clip("ov_loop", kLoopLen, kRate, 10);
        auto clip_sched = ramp_clip("ov_sched", kSchedLen, kRate, 4000);
        auto clip_os1 = ramp_clip("ov_os1", kOs1Len, kRate, 9000);
        auto clip_os2 = ramp_clip("ov_os2", kOs2Len, kRate, 15000);

        Source s_loop, s_sched, s_os2;
        s_loop.clip = clip_loop;
        s_loop.loop = true;
        s_loop.volume = 0.3f;
        s_loop.pan = -0.5f;  // gainL = 0.3, gainR = 0.15

        s_sched.clip = clip_sched;
        s_sched.volume = 0.25f;
        s_sched.pan = 0.5f;  // gainL = 0.125, gainR = 0.25

        s_os2.volume = 0.2f;
        s_os2.pan = 0.0f;    // with scale 0.5: gainL = 0.1, gainR = 0.1

        const int64_t sched_start = 513, sched_end = 1891;
        rig.mixer.play(s_loop);
        rig.mixer.play_one_shot(s_loop, clip_os1, 0.4f);  // inherits s_loop vol/pan -> gainL = 0.12, gainR = 0.06
        rig.mixer.play(s_sched, Mixer::When::AtDsp, double(sched_start) / kRate);
        rig.mixer.set_scheduled_end(s_sched, double(sched_end) / kRate);

        rig.run(1024);  // frames [0, 1024)
        rig.mixer.play_one_shot(s_os2, clip_os2, 0.5f);  // starts at frame 1024, ends at 1533
        rig.run(2048);  // frames [1024, 3072)

        double max_err = 0.0;
        for (int64_t f = 0; f < 3072; f++) {
            double want_l = 0.0, want_r = 0.0;
            // Voice 1: looping s_loop
            {
                const double xl = double(s16(int((10 + (f % kLoopLen)) % 30000) + 1));
                want_l += xl * 0.3;
                want_r += (-xl) * 0.15;
            }
            // Voice 2: one-shot 1 on s_loop [0, 777)
            if (f < kOs1Len) {
                const double xl = double(s16(int((9000 + f) % 30000) + 1));
                want_l += xl * 0.12;
                want_r += (-xl) * 0.06;
            }
            // Voice 3: scheduled s_sched [513, 1891)
            if (f >= sched_start && f < sched_end) {
                const double xl = double(s16(int((4000 + (f - sched_start)) % 30000) + 1));
                want_l += xl * 0.125;
                want_r += (-xl) * 0.25;
            }
            // Voice 4: one-shot 2 on s_os2 [1024, 1533)
            if (f >= 1024 && f < 1024 + kOs2Len) {
                const double xl = double(s16(int((15000 + (f - 1024)) % 30000) + 1));
                want_l += xl * 0.1;
                want_r += (-xl) * 0.1;
            }
            max_err = std::max(max_err, std::fabs(double(rig.l(f)) - want_l));
            max_err = std::max(max_err, std::fabs(double(rig.r(f)) - want_r));
        }
        check(max_err < 1e-5 && rig.mixer.is_playing(s_loop) && !rig.mixer.has_active_oneshots(s_loop) &&
                  !rig.mixer.is_playing(s_sched) && !rig.mixer.is_playing(s_os2),
              "offline overlapping voices (loop + scheduled + 2 staggered one-shots): exact stereo sum (max_err=%.2e)",
              max_err);
    }
}

int main() {
    run_case("test_offline_pcm_playback_accuracy", test_offline_pcm_playback_accuracy);
    run_case("test_bus_gain_and_silent_voice_ranking", test_bus_gain_and_silent_voice_ranking);
    run_case("audio_kernel_parity", [] {
        const int parity = audio_kernel_parity();
        check(parity == 0, "sample kernel parity (failure code %d)", parity);
    });
    run_case("test_1to1_fast_path_parity", test_1to1_fast_path_parity);
    run_case("test_play_scheduled_intro_loop", test_play_scheduled_intro_loop);
    run_case("test_fast_resampling_fd", [] { test_fast_resampling(true); });
    run_case("test_fast_resampling_rt", [] { test_fast_resampling(false); });
    run_case("test_fast_vorbis", test_fast_vorbis);
    run_case("test_silent_stream_fast_path", test_silent_stream_fast_path);
    run_case("test_play_stop_position", test_play_stop_position);
    run_case("test_play_one_shot", test_play_one_shot);
    run_case("test_pause_loop_params_listener_delayed", test_pause_loop_params_listener_delayed);
    run_case("test_voice_limits", test_voice_limits);
    run_case("test_distortion_mix", test_distortion_mix);
    run_case("test_three_band_eq", test_three_band_eq);
    run_case("test_zone_send", test_zone_send);
    run_case("test_realtime_in_memory_stream", test_realtime_in_memory_stream);
    run_case("test_fsb5_bad_banks", test_fsb5_bad_banks);
    run_case("vorbis_setup_tests", vorbis_setup_tests);
    run_case("test_vorbis_setup_quality_search", test_vorbis_setup_quality_search);
    run_case("test_audio_source_time_validation", test_audio_source_time_validation);
    run_case("test_nan_and_gain_clamping", test_nan_and_gain_clamping);
    run_case("test_loop_off_at_boundary", test_loop_off_at_boundary);
    run_case("test_voice_stealing_by_audibility", test_voice_stealing_by_audibility);
    run_case("test_listener_pause", test_listener_pause);
    run_case("test_output_peak_limiter", test_output_peak_limiter);
    run_case("test_bus_dynamics", test_bus_dynamics);
    run_case("test_bus_reverb_and_sends", test_bus_reverb_and_sends);
    run_case("test_device_loss_fallback", test_device_loss_fallback);
    return finish_suite("audio_mixer_core");
}
