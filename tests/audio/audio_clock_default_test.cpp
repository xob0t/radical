// Who drives the mixer (audio.h's RADICAL_AUDIO_CLOCK defaults): every output kind and clock setting, in and out of a
// deterministic run, through audio::frame_driven_clock; then, end to end, a null mixer started in a RADICAL_FIXED_DT
// run follows the frames, and RADICAL_AUDIO_CLOCK=realtime still puts it on the wall clock.
//   radical_audio_clock_default_test               the table
//   radical_audio_clock_default_test fixed-null    RADICAL_FIXED_DT=50, RADICAL_AUDIO=null, no clock: frame-driven
//   radical_audio_clock_default_test fixed-realtime  the same with RADICAL_AUDIO_CLOCK=realtime: real-time
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio/audio.h"
#include "audio/clip.h"
#include "audio/mixer.h"
#include "audio/output.h"
#include "player/timing.h"
#include "render/texture_pack_preload.h"
#include "test_env.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) g_failures++;
}

void policy_table() {
    // Platform default constants (desktop vs PS Vita).
    const auto desk = audio::default_audio_policy(false);
    expect(desk.decode_cache_mib == 8.0 && desk.decode_seconds == 3.0 && desk.memory_buffer_ms == 1000 &&
               desk.stream_buffer_ms == 3000 && desk.max_real_voices == 0,
           "desktop defaults: 8 MiB decode cache, 3.0 s max clip, 1000 ms mem ring, 3000 ms stream ring, uncapped voices");

    const auto vita = audio::default_audio_policy(true);
    expect(vita.decode_cache_mib == 32.0 && vita.decode_seconds == 5.5 && vita.memory_buffer_ms == 500 &&
               vita.stream_buffer_ms == 1500 && vita.max_real_voices == 24,
           "PS Vita defaults: 32 MiB decode cache, 5.5 s max clip, 500 ms mem ring, 1500 ms stream ring, 24 real voices");

    // Resolved defaults (real-time vs frame-driven).
    const auto vita_rt = audio::resolve_audio_policy(true, false, "", "", "", "", false);
    expect(vita_rt.decode_cache_bytes == 32ull * 1024 * 1024 && vita_rt.decode_seconds == 5.5 &&
               vita_rt.memory_buffer_ms == 500 && vita_rt.stream_buffer_ms == 1500,
           "PS Vita real-time resolved defaults match Vita budget & ring policy");

    const auto vita_fd = audio::resolve_audio_policy(true, true, "", "", "", "", false);
    expect(vita_fd.decode_cache_bytes == 32ull * 1024 * 1024 && vita_fd.decode_seconds == 5.5 &&
               vita_fd.memory_buffer_ms == 0 && vita_fd.stream_buffer_ms == 500,
           "PS Vita frame-driven resolved defaults keep memory_buffer_ms=0 and stream_buffer_ms=500");

    // Explicit env overrides (including disabling decode cache with 0).
    const auto ov = audio::resolve_audio_policy(true, false, "12.5", "4.25", "750", "2000", false);
    expect(ov.decode_cache_bytes == uint64_t(12.5 * 1024 * 1024) && ov.decode_seconds == 4.25 &&
               ov.memory_buffer_ms == 750 && ov.stream_buffer_ms == 2000,
           "PS Vita policy accepts explicit env overrides");

    const auto off = audio::resolve_audio_policy(true, false, "0", "0", "", "", false);
    expect(off.decode_cache_bytes == 0 && off.decode_seconds == 0.0,
           "PS Vita policy allows RADICAL_AUDIO_DECODE_CACHE=0 / DECODE_SECONDS=0");

    // Invalid env values fall back to the platform defaults (not hardcoded desktop numbers).
    const auto bad = audio::resolve_audio_policy(true, false, "bogus", "-5", "bogus", "99999", false);
    expect(bad.decode_cache_bytes == 32ull * 1024 * 1024 && bad.decode_seconds == 5.5 &&
               bad.memory_buffer_ms == 500 && bad.stream_buffer_ms == 1500,
           "PS Vita invalid env strings fall back to Vita defaults");

    // Checked integer parsing boundary checks for MEMORY_BUFFER_MS and STREAM_BUFFER_MS.
    const auto mem_zero = audio::resolve_audio_policy(true, false, "", "", "0", "500", false);
    expect(mem_zero.memory_buffer_ms == 0 && mem_zero.stream_buffer_ms == 500,
           "boundary: MEMORY_BUFFER_MS=0 and STREAM_BUFFER_MS=500 accepted");

    const auto mem_bounds = audio::resolve_audio_policy(true, false, "", "", "250", "10000", false);
    expect(mem_bounds.memory_buffer_ms == 250 && mem_bounds.stream_buffer_ms == 10000,
           "boundary: MEMORY_BUFFER_MS=250 and STREAM_BUFFER_MS=10000 accepted");

    for (const char* bad_mem : {"-1", "100", "249", "10001", "750ms", " 750", "999999999999999999999"}) {
        const auto r = audio::resolve_audio_policy(true, false, "", "", bad_mem, "", false);
        expect(r.memory_buffer_ms == 500,
               std::string("invalid RADICAL_AUDIO_MEMORY_BUFFER_MS=") + bad_mem + " falls back to default (500)");
    }
    for (const char* bad_stream : {"0", "-500", "499", "10001", "2500ms", " 2500", "999999999999999999999"}) {
        const auto r = audio::resolve_audio_policy(true, false, "", "", "", bad_stream, false);
        expect(r.stream_buffer_ms == 1500,
               std::string("invalid RADICAL_AUDIO_STREAM_BUFFER_MS=") + bad_stream + " falls back to default (1500)");
    }
}

void policy_overrides_e2e() {
    test::set_env("RADICAL_FIXED_DT", "");
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", "realtime");
    test::set_env("RADICAL_AUDIO_DECODE_CACHE", "20");
    test::set_env("RADICAL_AUDIO_DECODE_SECONDS", "5.5");
    test::set_env("RADICAL_AUDIO_MEMORY_BUFFER_MS", "500");
    audio::Mixer* m = audio::mixer();
    expect(m != nullptr, "policy-overrides: real-time null mixer starts");
    if (m) {
        expect(m->config().rate == 48000, "policy-overrides: 48 kHz output rate default preserved");
        expect(m->config().memory_buffer_ms == 500, "policy-overrides: RADICAL_AUDIO_MEMORY_BUFFER_MS=500 applied");
        expect(audio::ClipAudio::decode_cache_figures().budget_bytes == 20ull * 1024 * 1024,
               "policy-overrides: RADICAL_AUDIO_DECODE_CACHE=20 applied");
    }
    audio::shutdown();
}

void vita_thread_affinity_policy() {
    using NT = platform::NativeThread;
    // Core 0 is dedicated to the main gameplay/render thread: no engine NativeThread may land on it.
    for (NT::Priority p : {NT::Priority::Low, NT::Priority::Normal, NT::Priority::High, NT::Priority::Realtime}) {
        for (NT::Affinity a : {NT::Affinity::Default, NT::Affinity::Core1, NT::Affinity::Core2, NT::Affinity::Cores12}) {
            const int mask = NT::vita_affinity_mask(p, a);
            expect((mask & NT::kVitaCpuMaskUser0) == 0 && mask != 0,
                   "Vita affinity mask never includes Core 0 (main thread)");
        }
    }

    // Default affinities isolate Realtime (Core 1) from Low malloc-calling workers (Core 2), while
    // keeping Normal/High multi-core capable (Cores 1|2, e.g. pre-gameplay shader compilation).
    expect(NT::vita_affinity_mask(NT::Priority::Realtime) == NT::kVitaCpuMaskUser1,
           "Vita default affinity: Priority::Realtime pins to Core 1");
    expect(NT::vita_affinity_mask(NT::Priority::Low) == NT::kVitaCpuMaskUser2,
           "Vita default affinity: Priority::Low pins to Core 2 (disjoint from Realtime)");
    expect(NT::vita_affinity_mask(NT::Priority::Normal) == (NT::kVitaCpuMaskUser1 | NT::kVitaCpuMaskUser2),
           "Vita default affinity: Priority::Normal uses Cores 1|2");
    expect(NT::vita_affinity_mask(NT::Priority::High) == (NT::kVitaCpuMaskUser1 | NT::kVitaCpuMaskUser2),
           "Vita default affinity: Priority::High uses Cores 1|2");

    // Explicit overrides.
    expect(NT::vita_affinity_mask(NT::Priority::Normal, NT::Affinity::Core1) == NT::kVitaCpuMaskUser1,
           "Vita explicit Affinity::Core1 maps to Core 1");
    expect(NT::vita_affinity_mask(NT::Priority::Normal, NT::Affinity::Core2) == NT::kVitaCpuMaskUser2,
           "Vita explicit Affinity::Core2 maps to Core 2");
    expect(NT::vita_affinity_mask(NT::Priority::Low, NT::Affinity::Cores12) ==
               (NT::kVitaCpuMaskUser1 | NT::kVitaCpuMaskUser2),
           "Vita explicit Affinity::Cores12 maps to Cores 1|2");

    // Audio thread placement invariants: audio output (Realtime) runs alone on Core 1 while all
    // three malloc-calling audio workers (stream, mem, load) run at identical Low priority on Core 2.
    const int out_mask = NT::vita_affinity_mask(audio::kAudioOutThread.priority, audio::kAudioOutThread.affinity);
    const int stream_mask =
        NT::vita_affinity_mask(audio::kAudioStreamThread.priority, audio::kAudioStreamThread.affinity);
    const int mem_mask = NT::vita_affinity_mask(audio::kAudioMemThread.priority, audio::kAudioMemThread.affinity);
    const int load_mask = NT::vita_affinity_mask(audio::kAudioLoadThread.priority, audio::kAudioLoadThread.affinity);
    expect(audio::kAudioOutThread.priority == NT::Priority::Realtime && out_mask == NT::kVitaCpuMaskUser1,
           "audio_out runs at Realtime on Core 1");
    expect(audio::kAudioStreamThread.priority == NT::Priority::Low &&
               audio::kAudioMemThread.priority == NT::Priority::Low &&
               audio::kAudioLoadThread.priority == NT::Priority::Low,
           "audio_stream, audio_mem, audio_load share identical Priority::Low (no intra-core priority preemption)");
    expect(stream_mask == NT::kVitaCpuMaskUser2 && mem_mask == NT::kVitaCpuMaskUser2 && load_mask == NT::kVitaCpuMaskUser2,
           "audio_stream, audio_mem, audio_load all pin to Core 2");
    expect((out_mask & (stream_mask | mem_mask | load_mask)) == 0,
           "audio_out core mask is strictly disjoint from all audio workers (prevents __malloc_lock inversion)");

    // Texture-pack preloader allocates during gameplay: must also sit at Priority::Low on Core 2,
    // disjoint from Realtime audio_out on Core 1 and equal in priority to Core 2 audio workers.
    using TPPreloader = render::texture_pack::Preloader;
    const int tp_mask = NT::vita_affinity_mask(TPPreloader::kThreadPriority, TPPreloader::kThreadAffinity);
    expect(TPPreloader::kThreadPriority == NT::Priority::Low && tp_mask == NT::kVitaCpuMaskUser2 &&
               (out_mask & tp_mask) == 0,
           "texture_pack_preload runs at Priority::Low on Core 2 (disjoint from Core 1 audio_out)");

    // RingBufferPool default slot/byte bounds and cooperative worker chunk sizes.
    expect(audio::RingBufferPool::kDefaultMaxBuffers == 32 &&
               audio::RingBufferPool::kDefaultMaxTotalBytes == 8 * 1024 * 1024,
           "RingBufferPool defaults: 32 slots within 8 MiB total cap");
    expect(audio::Mixer::kWorkerFillFrames == 8192 && audio::Mixer::kCompressedWorkerFillFrames == 2048 &&
               audio::Mixer::kDecodePieceFrames == 2048,
           "worker decode chunk sizes: 8192 PCM / 2048 compressed & decode_once (~3 ms stereo Vorbis on Vita)");
}

void vita_gap_tracker_policy() {
    constexpr int kRate = 48000;
    constexpr int kGrain = 1024;  // 21333 us
    audio::VitaGapTracker tr(kGrain, kRate);
    expect(tr.grain_us == 21333 && tr.blocking_wait_us == 2666,
           "VitaGapTracker: 1024-frame @ 48 kHz -> 21333 us grain, 2666 us (2x64-sample) blocking threshold");

    // Grain 0 (initial): establishes baseline, never reports a gap.
    uint64_t t = 1000000;
    auto r0 = tr.on_output(t, t + 100, 1024, kRate);
    expect(!r0.has_prev && !r0.is_gap && !r0.stale_rest && tr.gaps == 0,
           "VitaGapTracker: initial grain has no previous interval or gap");

    // Grain 1 (normal healthy grain): 5 ms mix, 16.333 ms blocking wait inside sceAudioOutOutput.
    t = tr.last_return + 5000;
    auto r1 = tr.on_output(t, t + 16333, 960, kRate);
    expect(r1.has_prev && !r1.is_gap && !r1.stale_rest && tr.gaps == 0 && tr.stale_rest_events == 0,
           "VitaGapTracker: normal healthy grain reports zero gaps");

    // Grain 2: sceAudioOutGetRestSample returns a stale 64..320 sample reading from the expiring
    // active buffer, then on grain 3 a normal 6 ms mix passes drained_at while sceAudioOutOutput
    // still blocks ~15.3 ms waiting on the queued grain -> classified as stale_rest, NOT a gap.
    for (int stale : {320, 256, 192, 128, 64}) {
        t = tr.last_return + 4000;
        (void)tr.on_output(t, t + 17333, stale, kRate);
        t = tr.last_return + 7000;  // > 320/48000 (6.67 ms), < 21.33 ms
        auto rs = tr.on_output(t, t + 14333, 960, kRate);
        expect(rs.has_prev && !rs.is_gap && rs.stale_rest,
               "VitaGapTracker: stale rest=" + std::to_string(stale) +
                   " with 14.3 ms blocking wait is filtered as stale_rest");
    }
    expect(tr.gaps == 0 && tr.stale_rest_events == 5 && tr.min_stale_rest_samples == 64,
           "VitaGapTracker: all 5 stale 64..320 readings filtered with min_stale_rest_samples==64");

    // Genuine dry-port underrun even when rest was small (64 samples = 1.333 ms): work=5.7 ms,
    // port actually ran dry so sceAudioOutOutput returns immediately (wait=100 us < 2666 us).
    t = tr.last_return + 3000;
    (void)tr.on_output(t, t + 18333, 64, kRate);
    t = tr.last_return + 5700;
    auto r_dry = tr.on_output(t, t + 100, 1024, kRate);
    expect(r_dry.has_prev && r_dry.is_gap && !r_dry.stale_rest && r_dry.gap_seconds > 0.004 && tr.gaps == 1,
           "VitaGapTracker: genuine dry port (short wait=100 us) is still reported as a real gap");

    // Genuine slow-mix underrun: work=25 ms >= grain_us (21.333 ms) is ALWAYS reported as a real
    // gap regardless of wait_us.
    t = tr.last_return + 25000;
    auto r_slow = tr.on_output(t, t + 5000, 1024, kRate);
    expect(r_slow.has_prev && r_slow.is_gap && !r_slow.stale_rest && r_slow.gap_seconds > 0.003 && tr.gaps == 2,
           "VitaGapTracker: work >= grain_us is always reported as a real gap even if wait is long");

    // Near-full-grain rest (896 samples > grain_frames/2=512) with a real 1.33 ms underrun and 3 ms
    // syscall delay must NOT be suppressed as a stale pre-swap tail.
    {
        audio::VitaGapTracker astra(kGrain, kRate);
        auto a0 = astra.on_output(980000, 1000000, 896, kRate);
        auto a1 = astra.on_output(1020000, 1023000, 1024, kRate);
        expect(!a0.is_gap && a1.has_prev && a1.is_gap && !a1.stale_rest && astra.gaps == 1 &&
                   astra.stale_rest_events == 0 && a1.gap_seconds > 0.001,
               "VitaGapTracker: rest=896 + 20ms work + 3ms syscall wait still reports genuine underrun");
    }

    // Small rest (320 samples) with an early dry-port and 3 ms scheduling delay (total cadence 11 ms
    // << 20 ms) must NOT be suppressed as a full-grain blocking wait.
    {
        audio::VitaGapTracker hiccup(kGrain, kRate);
        (void)hiccup.on_output(980000, 1000000, 320, kRate);
        auto h1 = hiccup.on_output(1008000, 1011000, 1024, kRate);
        expect(h1.has_prev && h1.is_gap && !h1.stale_rest && hiccup.gaps == 1 && hiccup.stale_rest_events == 0,
               "VitaGapTracker: short total cadence (11 ms < grain-tick) still reports real gap");
    }

    // SDK error (rest < 0) invalidates queue estimate instead of fabricating a zero-duration queue
    // (must not fabricate a gap on short wait or a stale_rest event on long wait).
    {
        audio::VitaGapTracker err_tr(kGrain, kRate);
        (void)err_tr.on_output(1000000, 1000100, -1, kRate);
        expect(!err_tr.have_drained && err_tr.last_rest_samples == -1,
               "VitaGapTracker: negative rest_samples invalidates drained_at estimate");
        auto e_short = err_tr.on_output(1005100, 1005200, -1, kRate);
        expect(e_short.has_prev && !e_short.is_gap && !e_short.stale_rest && err_tr.gaps == 0 &&
                   err_tr.stale_rest_events == 0,
               "VitaGapTracker: SDK error followed by short wait fabricates no gap or stale event");
        auto e_long = err_tr.on_output(1010200, 1026533, 1024, kRate);
        expect(e_long.has_prev && !e_long.is_gap && !e_long.stale_rest && err_tr.gaps == 0 &&
                   err_tr.stale_rest_events == 0 && err_tr.min_stale_rest_samples == UINT64_MAX,
               "VitaGapTracker: SDK error followed by long wait fabricates no stale_rest event");
    }

    // Port reopen resets last_return/drained_at so the first grain on the new port is not a gap.
    tr.reset();
    t += 500000;
    auto r_reopen = tr.on_output(t, t + 100, 1024, kRate);
    expect(!r_reopen.has_prev && !r_reopen.is_gap && tr.gaps == 2,
           "VitaGapTracker: reset() clears state across port reopen");
}

void table() {
    policy_table();
    vita_thread_affinity_policy();
    vita_gap_tracker_policy();

    // AudioManager.m_DisableAudio + RADICAL_AUDIO_IGNORE_DISABLE + explicit RADICAL_AUDIO + RADICAL_WINDOW=hidden.
    {
        std::string wav_path;
        expect(audio::resolve_output_kind(true, "", "", false) == "null",
               "m_DisableAudio=true with unset env mixes to null");
        expect(audio::resolve_output_kind(true, "", "", true) == "device",
               "m_DisableAudio=true with RADICAL_AUDIO_IGNORE_DISABLE=1 opens device");
        expect(audio::resolve_output_kind(true, "", "hidden", true) == "null",
               "m_DisableAudio=true with RADICAL_AUDIO_IGNORE_DISABLE=1 + RADICAL_WINDOW=hidden stays null");
        expect(audio::resolve_output_kind(true, "device", "hidden", false) == "device",
               "m_DisableAudio=true with explicit RADICAL_AUDIO=device overrides both m_DisableAudio and hidden window");
        expect(audio::resolve_output_kind(true, "wav:out.wav", "", false, &wav_path) == "wav" && wav_path == "out.wav",
               "m_DisableAudio=true with explicit RADICAL_AUDIO=wav:out.wav overrides m_DisableAudio");
        expect(audio::resolve_output_kind(false, "", "", false) == "device",
               "m_DisableAudio=false with default window opens device");
        expect(audio::resolve_output_kind(false, "", "hidden", false) == "null",
               "m_DisableAudio=false with RADICAL_WINDOW=hidden uses null");
    }
    struct Row {
        const char* kind;
        const char* clock;
        bool deterministic;
        bool frame_driven;
    };
    const Row rows[] = {
        // null: the wall clock in an interactive run, the frames in a deterministic one; an explicit clock wins.
        {"null", "", false, false},
        {"null", "", true, true},
        {"null", "realtime", true, false},
        {"null", "frames", false, true},
        {"null", "frames", true, true},
        {"null", "realtime", false, false},
        // wav: the frames unless told otherwise, deterministic or not.
        {"wav", "", false, true},
        {"wav", "", true, true},
        {"wav", "realtime", false, false},
        {"wav", "realtime", true, false},
        {"wav", "frames", true, true},
        // A device keeps its own clock whatever is asked.
        {"device", "", false, false},
        {"device", "", true, false},
        {"device", "frames", true, false},
        {"device-silent", "", true, false},
        {"device-silent", "frames", false, false},
    };
    for (const Row& r : rows) {
        const bool got = audio::frame_driven_clock(r.kind, r.clock, r.deterministic);
        char what[160];
        std::snprintf(what, sizeof what, "%s, RADICAL_AUDIO_CLOCK=%s, %s: %s", r.kind, *r.clock ? r.clock : "(unset)",
                      r.deterministic ? "deterministic" : "real time", r.frame_driven ? "frames" : "wall clock");
        expect(got == r.frame_driven, what);
    }
}

void started(const char* clock, bool want_frames) {
    test::set_env("RADICAL_FIXED_DT", "50");
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", clock);
    expect(player::timing::deterministic(), "RADICAL_FIXED_DT=50 is deterministic before the player's init");
    audio::Mixer* m = audio::mixer();
    expect(m != nullptr, "the null mixer starts");
    if (m)
        expect(m->config().frame_driven == want_frames,
               std::string("deterministic null, RADICAL_AUDIO_CLOCK=") + (*clock ? clock : "(unset)") + ": " +
                   (want_frames ? "frame-driven" : "real-time"));
    audio::shutdown();
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "fixed-null") == 0)
        started("", true);
    else if (argc > 1 && std::strcmp(argv[1], "fixed-realtime") == 0)
        started("realtime", false);
    else if (argc > 1 && std::strcmp(argv[1], "policy-overrides") == 0)
        policy_overrides_e2e();
    else
        table();
    std::printf("audio_clock_default_test: %s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}
