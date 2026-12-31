// Tests for async lazy AudioClip loading (RADICAL_AUDIO_PRELOAD=0 / preloadAudioData=false):
// - Real-time runs defer lazy clip reads onto the mixer's loader thread (0 main-thread clip reads)
//   and start playback cleanly for both Play() and PlayOneShot().
// - Concurrent Play() + PlayOneShot() on the same in-flight lazy clip deduplicates to one worker read.
// - Stop() + clip_gone() + AudioClip destruction while queued cancels the queued read without UAF.
// - clip_gone() + AudioClip destruction while an uncancelled PlayOneShot is queued preserves the one-shot without UAF.
// - RADICAL_AUDIO_ASYNC_LAZY=0 restores synchronous main-thread reads.
// - Frame-driven runs (deterministic RADICAL_FIXED_DT null mixer and RADICAL_AUDIO=wav:...) stay 100% synchronous.
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "audio/clip.h"
#include "audio/fsb5.h"
#include "audio/mixer.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_env.h"
#include "test_runner.h"

namespace fs = std::filesystem;
using namespace radical;

namespace {

int g_failures = 0;

void check(bool cond, const char* what) {
    std::printf("%s: %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) g_failures++;
}

void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}

void put64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}

void put_tag(std::vector<uint8_t>& b, const char tag[4]) {
    b.insert(b.end(), reinterpret_cast<const uint8_t*>(tag), reinterpret_cast<const uint8_t*>(tag) + 4);
}

std::vector<uint8_t> build_pcm16_fsb5(int count, int samples_per_sound) {
    std::vector<uint8_t> data;
    std::vector<uint64_t> offsets;
    for (int i = 0; i < count; i++) {
        while (data.size() % 32 != 0) data.push_back(0);
        offsets.push_back(data.size());
        const int16_t val = int16_t(12000 + i * 2000);
        for (int s = 0; s < samples_per_sound; s++) {
            data.push_back(uint8_t(val & 0xff));
            data.push_back(uint8_t((uint16_t(val) >> 8) & 0xff));
        }
    }
    while (data.size() % 32 != 0) data.push_back(0);

    std::vector<uint8_t> sh;
    for (int i = 0; i < count; i++) {
        // rate_index=9 (48000 Hz), ch_index=0 (mono)
        const uint64_t packed = (9ull << 1) | (0ull << 5) | (((offsets[size_t(i)] / 32u) & 0x7ffffffull) << 7) |
                                ((uint64_t(samples_per_sound) & 0x3fffffffull) << 34);
        put64(sh, packed);
    }

    std::vector<uint8_t> bank;
    put_tag(bank, "FSB5");
    put32(bank, 1);  // version
    put32(bank, uint32_t(count));
    put32(bank, uint32_t(sh.size()));
    put32(bank, 0);  // name_table_size
    put32(bank, uint32_t(data.size()));
    put32(bank, uint32_t(audio::Codec::PCM16));
    bank.resize(0x3c, 0);
    bank.insert(bank.end(), sh.begin(), sh.end());
    bank.insert(bank.end(), data.begin(), data.end());
    return bank;
}

bool write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return bool(out);
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("radical_async_lazy_" + std::string(tag) + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

AudioClip* make_clip(const char* name, const fs::path& file, uint64_t size, int32_t load_type,
                     bool preload_audio_data, int samples = 48000) {
    auto* c = new AudioClip();
    c->name = name;
    c->load_type = load_type;  // 0 = DecompressOnLoad, 1 = CompressedInMemory
    c->channels = 1;
    c->frequency = 48000;
    c->bits_per_sample = 16;
    c->compression_format = 0;  // PCM
    c->length = float(double(samples) / 48000.0);
    c->preload_audio_data = preload_audio_data;
    c->load_in_background = false;
    c->resource.path = file.string();
    c->resource.offset = 0;
    c->resource.size = size;
    return c;
}

template <class Pred>
bool wait_until(Pred&& pred, int timeout_ms = 3000) {
    const auto start = std::chrono::steady_clock::now();
    const auto spin_until = start + std::chrono::milliseconds(4);
    const auto deadline = start + std::chrono::milliseconds(timeout_ms);
    while (!pred()) {
        if (audio::Mixer* m = audio::mixer()) m->collect();
        if (pred()) break;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        if (now < spin_until)
            std::this_thread::yield();
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (audio::Mixer* m = audio::mixer()) m->collect();
    return pred();
}

struct LoaderBlocker {
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        bool entered = false;
        bool release = false;
    };
    std::shared_ptr<State> state = std::make_shared<State>();
    std::shared_ptr<const audio::ClipAudio> clip;

    ~LoaderBlocker() {
        {
            std::lock_guard<std::mutex> lock(state->mu);
            state->release = true;
        }
        state->cv.notify_all();
    }

    bool start(audio::Mixer* m) {
        const std::vector<uint8_t> blk_bank = build_pcm16_fsb5(1, 256);
        audio::Fsb5Bank parsed;
        audio::Fsb5Location loc;
        std::string err;
        auto whole = std::make_shared<audio::MemoryBytes>(blk_bank);
        if (!audio::parse_fsb5_bank(*whole, parsed, &err, &loc) || parsed.sounds.size() != 1) return false;
        const audio::Fsb5Sound& bs = parsed.sounds[0];
        auto payload = std::make_shared<std::vector<uint8_t>>(
            blk_bank.begin() + ptrdiff_t(loc.offset + bs.data_offset),
            blk_bank.begin() + ptrdiff_t(loc.offset + bs.data_offset + bs.data_size));
        auto st = state;
        clip = audio::ClipAudio::deferred_sound(
            "loader_blocker", bs, audio::LoadType::CompressedInMemory,
            [payload, st](std::string*, double*) -> std::shared_ptr<audio::Bytes> {
                std::unique_lock<std::mutex> lock(st->mu);
                st->entered = true;
                st->cv.notify_all();
                st->cv.wait_for(lock, std::chrono::seconds(5), [&] { return st->release; });
                return std::make_shared<audio::MemoryBytes>(*payload);
            });
        m->load_clip(clip, audio::Mixer::LoadPriority::Background);
        std::unique_lock<std::mutex> lock(state->mu);
        return state->cv.wait_for(lock, std::chrono::seconds(3), [&] { return state->entered; });
    }

    bool finish() {
        {
            std::lock_guard<std::mutex> lock(state->mu);
            state->release = true;
        }
        state->cv.notify_all();
        return wait_until([&] { return clip && clip->ready(); });
    }
};

template <class F>
F icall(const char* name) {
    return reinterpret_cast<F>(icalls::registered_for_test(name));
}

using Load = bool (*)(Il2CppObject*);

void run_realtime_mode() {
    TempDir tmp("realtime");
    const std::vector<uint8_t> bank = build_pcm16_fsb5(1, 48000);  // 1 s mono PCM16 @ 48 kHz
    auto write_bank = [&](const char* name) {
        fs::path p = tmp.path / name;
        check(write_bytes(p, bank), name);
        return p;
    };

    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", "");
    test::set_env("RADICAL_FIXED_DT", "");
    test::set_env("RADICAL_AUDIO_PRELOAD", "0");
    test::set_env("RADICAL_AUDIO_KEEP_COMPRESSED", "1");
    test::set_env("RADICAL_AUDIO_ASYNC_LAZY", "1");

    audio::Mixer* m = audio::mixer();
    check(m != nullptr && !m->config().frame_driven && m->has_loader(),
          "real-time null mixer started with live loader thread");
    if (!m) return;

    // Install an open hook to count exact worker clip reads per ClipAudio* without race conditions.
    std::atomic<const audio::ClipAudio*> watched_clip{nullptr};
    std::atomic<int> watched_reads{0};
    m->set_open_hook([&](const audio::OpenTimes& o) {
        if (o.clip_read && o.clip == watched_clip.load(std::memory_order_acquire))
            watched_reads.fetch_add(1, std::memory_order_relaxed);
    });

    // LoadAudioData should submit background work even without a Play, and wait for foreground data.
    if (auto load = icall<Load>("UnityEngine.AudioClip::LoadAudioData()")) {
        const auto f = write_bank("explicit.resource");
        LoaderBlocker blocker;
        check(blocker.start(m), "block the loader during explicit loads");
        std::unique_ptr<AudioClip> bg(make_clip("background", f, bank.size(), 0, false));
        std::unique_ptr<AudioClip> fg(make_clip("foreground", f, bank.size(), 0, false));
        bg->load_in_background = true;
        intptr_t bg_ptr = reinterpret_cast<intptr_t>(bg.get()), fg_ptr = reinterpret_cast<intptr_t>(fg.get());
        check(load(reinterpret_cast<Il2CppObject*>(&bg_ptr)), "background load accepted");
        auto pending = audio::clip_audio(bg.get());
        check(pending && !pending->ready(), "background load returns before the worker reads the data");
        const bool loaded = load(reinterpret_cast<Il2CppObject*>(&fg_ptr));
        auto foreground = audio::clip_audio(fg.get());
        check(loaded && foreground && foreground->ready(), "foreground load finishes with the worker busy");
        check(blocker.finish() && wait_until([&] { return pending && pending->ready(); }),
              "the loader completes the background load without playback");
    } else {
        check(false, "LoadAudioData registered");
    }

    // Streaming AudioClip LoadAudioData() pre-warms asynchronously, updates loadState accurately,
    // is consumed immediately by Play(), and UnloadAudioData() cleans up and returns to Unloaded.
    {
        using LoadInj = bool (*)(intptr_t);
        using UnloadDirect = bool (*)(Il2CppObject*);
        using UnloadInj = bool (*)(intptr_t);
        using StateDirect = int32_t (*)(Il2CppObject*);
        using StateInj = int32_t (*)(intptr_t);
        auto load_direct = icall<Load>("UnityEngine.AudioClip::LoadAudioData()");
        auto load_inj = icall<LoadInj>("UnityEngine.AudioClip::LoadAudioData_Injected(System.IntPtr)");
        auto unload_direct = icall<UnloadDirect>("UnityEngine.AudioClip::UnloadAudioData()");
        auto unload_inj = icall<UnloadInj>("UnityEngine.AudioClip::UnloadAudioData_Injected(System.IntPtr)");
        auto state_direct = icall<StateDirect>("UnityEngine.AudioClip::get_loadState()");
        auto state_inj = icall<StateInj>("UnityEngine.AudioClip::get_loadState_Injected(System.IntPtr)");
        check(load_direct && load_inj && unload_direct && unload_inj && state_direct && state_inj,
              "streaming LoadAudioData / UnloadAudioData / get_loadState direct & injected icalls registered");
        if (load_direct && load_inj && unload_direct && unload_inj && state_direct && state_inj) {
            const auto f = write_bank("streaming_prewarm.resource");
            LoaderBlocker blocker;
            check(blocker.start(m), "streaming LoadAudioData: block loader");
            std::unique_ptr<AudioClip> sc(make_clip("stream_prewarm_icall", f, bank.size(),
                                                    int32_t(audio::LoadType::Streaming), false));
            intptr_t sc_ptr = reinterpret_cast<intptr_t>(sc.get());
            auto* sc_obj = reinterpret_cast<Il2CppObject*>(&sc_ptr);

            check(state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Unloaded) &&
                      state_inj(sc_ptr) == int32_t(audio::AudioDataLoadState::Unloaded),
                  "streaming LoadAudioData: initial loadState is Unloaded");
            check(load_direct(sc_obj), "streaming LoadAudioData: accepted asynchronously");
            check(state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Loading) &&
                      state_inj(sc_ptr) == int32_t(audio::AudioDataLoadState::Loading),
                  "streaming LoadAudioData: loadState is Loading while loader is blocked");
            check(blocker.finish() &&
                      wait_until([&] { return state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Loaded); }),
                  "streaming LoadAudioData: transitions to Loaded once read + prefill complete");
            auto ca = audio::clip_audio(sc.get());
            check(ca && ca->ready() && m->prewarm_ready(ca),
                  "streaming LoadAudioData: pre-warmed stream is Ready in mixer pool");

            // Play() consumes the pre-warmed stream immediately (already opened with prefilled frames).
            auto* src = new audio::AudioSourceComponent();
            audio::set_source_clip(src, sc.get());
            audio::source_clip(src);
            m->play(src->source);
            check(src->source.stream && src->source.stream->opened() && src->source.stream->available() >= 4096,
                  "streaming LoadAudioData: Play() consumes pre-warmed stream immediately with prefilled frames");
            m->stop(src->source, true);
            delete src;

            // UnloadAudioData() releases pre-warmed state & clip data -> loadState returns to Unloaded.
            check(load_inj(sc_ptr) &&
                      wait_until([&] { return state_inj(sc_ptr) == int32_t(audio::AudioDataLoadState::Loaded); }),
                  "streaming LoadAudioData_Injected: re-warms stream cleanly");
            check(unload_direct(sc_obj), "streaming UnloadAudioData: succeeded");
            check(state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Unloaded) && !audio::clip_audio_read(sc.get()),
                  "streaming UnloadAudioData: loadState returns to Unloaded and drops ClipAudio");
            // Verify injected UnloadAudioData as well after reload.
            check(load_inj(sc_ptr) &&
                      wait_until([&] { return state_inj(sc_ptr) == int32_t(audio::AudioDataLoadState::Loaded); }),
                  "streaming LoadAudioData_Injected: loads again after UnloadAudioData");
            check(unload_inj(sc_ptr) && state_inj(sc_ptr) == int32_t(audio::AudioDataLoadState::Unloaded),
                  "streaming UnloadAudioData_Injected: returns loadState to Unloaded");

            // UnloadAudioData() while playing AND while paused stops matching voices cleanly, drops old
            // ClipAudio/stream without zombie retention, and keeps source.clip reloadable.
            {
                check(load_direct(sc_obj) &&
                          wait_until([&] { return state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Loaded); }),
                      "unload-while-playing: loaded");
                auto ca_live = audio::clip_audio(sc.get());
                std::weak_ptr<const audio::ClipAudio> weak_live = ca_live;
                auto* s_play = new audio::AudioSourceComponent();
                auto* s_pause = new audio::AudioSourceComponent();
                s_play->source.loop = true;
                s_pause->source.loop = true;
                audio::set_source_clip(s_play, sc.get());
                audio::set_source_clip(s_pause, sc.get());
                audio::source_clip(s_play);
                audio::source_clip(s_pause);
                m->play(s_play->source);
                m->play(s_pause->source);
                m->pause(s_pause->source);
                check(m->is_playing(s_play->source) && s_pause->source.paused,
                      "unload-while-playing: one source playing and one source paused");
                ca_live.reset();

                check(unload_direct(sc_obj), "unload-while-playing: UnloadAudioData succeeded");
                check(!m->is_playing(s_play->source) && !s_play->source.active && !s_play->source.clip &&
                          !s_play->source.stream && s_play->clip == sc.get(),
                      "unload-while-playing: playing source stopped and backing clip/stream dropped");
                check(!m->is_playing(s_pause->source) && !s_pause->source.paused && !s_pause->source.clip &&
                          !s_pause->source.stream && s_pause->clip == sc.get(),
                      "unload-while-playing: paused source stopped and backing clip/stream dropped");
                check(m->position(s_play->source) == 0 && m->position(s_pause->source) == 0,
                      "unload-while-playing: position reads 0 cleanly with no zombie state");
                check(wait_until([&] { return weak_live.expired(); }),
                      "unload-while-playing: unloaded ClipAudio expired completely (no zombie retention)");
                check(state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Unloaded),
                      "unload-while-playing: loadState is Unloaded");

                // Reload and replay cleanly via the still-assigned source.clip.
                check(load_direct(sc_obj) &&
                          wait_until([&] { return state_direct(sc_obj) == int32_t(audio::AudioDataLoadState::Loaded); }),
                      "unload-while-playing: reloads cleanly");
                auto reloaded = audio::source_clip(s_play);
                check(reloaded && reloaded->ready(), "unload-while-playing: source_clip resolves freshly loaded clip");
                m->play(s_play->source);
                check(m->is_playing(s_play->source) && s_play->source.stream && s_play->source.stream->opened(),
                      "unload-while-playing: re-play starts immediately from reloaded pre-warmed stream");
                m->stop(s_play->source, true);
                delete s_play;
                delete s_pause;
                check(unload_direct(sc_obj), "unload-while-playing: cleanup unload succeeded");
            }
            audio::clip_gone(sc.get());

            // Rejected prime budget (no_room): loadState must return to Unloaded, never stay stuck Loading!
            {
                const auto fp = write_bank("prime_noroom.resource");
                std::unique_ptr<AudioClip> pc(make_clip("prime_noroom", fp, bank.size(),
                                                        int32_t(audio::LoadType::Streaming), true));
                intptr_t pc_ptr = reinterpret_cast<intptr_t>(pc.get());
                auto ca_p = audio::clip_audio(pc.get());
                audio::ClipAudio::set_read_ahead(32 * 1024, 4096, 0);  // 0 prime budget -> guaranteed no_room
                const uint64_t no_room_before = m->prime_stats().no_room;
                check(m->prime_clip(ca_p), "rejected prime: prime_clip accepted");
                check(wait_until([&] { return m->prime_stats().no_room > no_room_before; }),
                      "rejected prime: loader rejected prime with no_room");
                check(ca_p->state() == audio::ClipAudio::State::Pending &&
                          state_inj(pc_ptr) == int32_t(audio::AudioDataLoadState::Unloaded),
                      "rejected prime: loadState returns to Unloaded instead of sticking in Loading");
                audio::ClipAudio::set_read_ahead(256 * 1024, 40 * 1024 * 1024, 16 * 1024 * 1024);
                audio::clip_gone(pc.get());
            }

            // Failed decoder prewarm (unknown Vorbis setup CRC: ClipAudio::read succeeds, Stream::open fails):
            // loadState must report Failed (3), never falsely Loaded (2)!
            {
                std::vector<uint8_t> sh;
                // has_chunks=1 (bit 0), rate_index=9 (48000 Hz), ch_index=0 (mono), samples=4096
                const uint64_t packed = 1ull | (9ull << 1) | (0ull << 5) | (4096ull << 34);
                put64(sh, packed);
                // Vorbis chunk (type 11), size=4, bogus CRC that matches no libvorbis VBR mode
                put32(sh, (11u << 25) | (4u << 1));
                put32(sh, 0xDEADBEEFu);
                while (sh.size() % 32 != 0) sh.push_back(0);
                std::vector<uint8_t> bad_vorbis;
                put_tag(bad_vorbis, "FSB5");
                put32(bad_vorbis, 1);
                put32(bad_vorbis, 1);
                put32(bad_vorbis, uint32_t(sh.size()));
                put32(bad_vorbis, 0);
                put32(bad_vorbis, 64);
                put32(bad_vorbis, uint32_t(audio::Codec::Vorbis));
                bad_vorbis.resize(0x3c, 0);
                bad_vorbis.insert(bad_vorbis.end(), sh.begin(), sh.end());
                bad_vorbis.resize(bad_vorbis.size() + 64, 0);
                const fs::path fbad = tmp.path / "bad_vorbis_crc.resource";
                check(write_bytes(fbad, bad_vorbis), "failed prewarm: wrote bad-CRC Vorbis bank");

                std::unique_ptr<AudioClip> bc(make_clip("bad_vorbis_prewarm", fbad, bad_vorbis.size(),
                                                        int32_t(audio::LoadType::Streaming), false, 4096));
                bc->compression_format = 1;  // Vorbis
                intptr_t bc_ptr = reinterpret_cast<intptr_t>(bc.get());
                check(load_inj(bc_ptr), "failed prewarm: LoadAudioData accepted");
                check(wait_until([&] { return state_inj(bc_ptr) == int32_t(audio::AudioDataLoadState::Failed); }),
                      "failed prewarm: loadState reports Failed (3), not falsely Loaded");
                check(unload_inj(bc_ptr) && state_inj(bc_ptr) == int32_t(audio::AudioDataLoadState::Unloaded),
                      "failed prewarm: UnloadAudioData resets Failed back to Unloaded");
                audio::clip_gone(bc.get());
            }

            // Ready clip still queued in prime_queue_ must be removed on UnloadAudioData (weak_ptr expires).
            {
                const auto fr = write_bank("ready_primed_unload.resource");
                LoaderBlocker blocker;
                check(blocker.start(m), "ready-in-prime unload: block loader");
                std::unique_ptr<AudioClip> rc(make_clip("ready_primed_unload", fr, bank.size(),
                                                        int32_t(audio::LoadType::Streaming), true));
                intptr_t rc_ptr = reinterpret_cast<intptr_t>(rc.get());
                auto ca_r = audio::clip_audio(rc.get());
                check(m->prime_clip(ca_r), "ready-in-prime unload: queued into prime_queue_");
                // Finish reading ca_r synchronously so state() == Ready WHILE prime_queue_ still holds strong ref!
                check(ca_r->read() && ca_r->ready(), "ready-in-prime unload: clip became Ready while still in prime_queue_");
                std::weak_ptr<const audio::ClipAudio> weak_r = ca_r;
                ca_r.reset();
                check(unload_inj(rc_ptr), "ready-in-prime unload: UnloadAudioData succeeded");
                check(weak_r.expired(),
                      "ready-in-prime unload: Ready clip removed from prime_queue_ immediately while loader blocked");
                check(blocker.finish(), "ready-in-prime unload: loader blocker released");
                audio::clip_gone(rc.get());
            }
        }
    }

    // 1. Play() on a lazy RADICAL_AUDIO_PRELOAD=0 clip (KEEP_COMPRESSED=1): 0 main-thread reads,
    //    worker loads off main thread and playback starts cleanly.
    {
        const fs::path f = write_bank("lazy_play.resource");
        AudioClip* c = make_clip("lazy_play", f, bank.size(), 0 /*DecompressOnLoad*/, true);
        audio::clip_loaded(c);
        check(!audio::clip_audio_read(c), "RADICAL_AUDIO_PRELOAD=0: clip_loaded does not eagerly load");

        auto* s = new audio::AudioSourceComponent();
        (void)audio::take_frame();
        audio::set_source_clip(s, c);
        const std::shared_ptr<const audio::ClipAudio>& ca = audio::source_clip(s);
        check(ca != nullptr, "Play lazy: source_clip creates deferred ClipAudio");
        m->play(s->source);
        const audio::FrameFigures f0 = audio::take_frame();
        check(f0.clip_reads == 0, "Play lazy: zero synchronous main-thread clip reads");

        check(wait_until([&] { return ca && ca->ready() && m->waiting() == 0; }),
              "Play lazy: loader finishes reading and voice opens");
        check(m->is_playing(s->source), "Play lazy: source is playing after async load");
        int total_starts = f0.starts;
        const bool sounded = wait_until([&] {
            total_starts += audio::take_frame().starts;
            return total_starts >= 1;
        });
        check(sounded, "Play lazy: voice starts sounding on mixer thread");
        m->stop(s->source, true);
        audio::clip_gone(c);
        delete s;
        delete c;
    }

    // 2. PlayOneShot() with KEEP_COMPRESSED=0 (DecompressOnLoad) also loads asynchronously.
    {
        test::set_env("RADICAL_AUDIO_KEEP_COMPRESSED", "0");
        const fs::path f = write_bank("lazy_oneshot.resource");
        AudioClip* c = make_clip("lazy_oneshot", f, bank.size(), 0 /*DecompressOnLoad*/, true);
        auto* s = new audio::AudioSourceComponent();
        (void)audio::take_frame();
        std::shared_ptr<const audio::ClipAudio> ca = audio::clip_audio(c);
        m->play_one_shot(s->source, ca, 1.0f);
        const audio::FrameFigures f0 = audio::take_frame();
        check(f0.clip_reads == 0, "PlayOneShot lazy: zero synchronous main-thread clip reads");
        check(wait_until([&] { return ca && ca->ready() && m->waiting() == 0; }),
              "PlayOneShot lazy: loader finishes reading and voice opens");
        int total_starts = f0.starts;
        const bool sounded = wait_until([&] {
            total_starts += audio::take_frame().starts;
            return total_starts >= 1;
        });
        check(sounded, "PlayOneShot lazy: voice starts sounding on mixer thread");
        m->stop(s->source, true);
        audio::clip_gone(c);
        delete s;
        delete c;
        test::set_env("RADICAL_AUDIO_KEEP_COMPRESSED", "1");
    }

    // 3. Duplicate Play() + PlayOneShot() while load is in flight: deduplicated (single worker read),
    //    both voices open and play once loader finishes.
    {
        LoaderBlocker blocker;
        check(blocker.start(m), "dedup: loader busy on blocker");

        const fs::path f = write_bank("lazy_dedup.resource");
        AudioClip* c = make_clip("lazy_dedup", f, bank.size(), 0, true);
        auto* s1 = new audio::AudioSourceComponent();
        auto* s2 = new audio::AudioSourceComponent();
        const uint64_t reads_before = audio::clip_audio_reads();
        (void)audio::take_frame();

        audio::set_source_clip(s1, c);
        const std::shared_ptr<const audio::ClipAudio>& ca1 = audio::source_clip(s1);
        watched_reads.store(0, std::memory_order_relaxed);
        watched_clip.store(ca1.get(), std::memory_order_release);
        m->play(s1->source);

        // Second concurrent trigger (PlayOneShot on another source) while still Pending behind blocker.
        std::shared_ptr<const audio::ClipAudio> ca2 = audio::clip_audio(c);
        m->play_one_shot(s2->source, ca2, 0.8f);
        const audio::FrameFigures f0 = audio::take_frame();

        check(ca1 != nullptr && ca1 == ca2 && ca1->state() == audio::ClipAudio::State::Pending,
              "dedup: both callers share one Pending ClipAudio while loader is blocked");
        check(audio::clip_audio_reads() == reads_before + 1 && f0.clip_reads == 0,
              "dedup: clip_audio_reads incremented once with zero main-thread reads");

        check(blocker.finish(), "dedup: blocker released and finished");
        check(wait_until([&] { return ca1->ready() && m->waiting() == 0; }),
              "dedup: clip loaded and both voices opened");
        int total_starts = f0.starts;
        const bool both_sounded = wait_until([&] {
            total_starts += audio::take_frame().starts;
            return total_starts >= 2;
        });
        check(both_sounded, "dedup: both Play() and PlayOneShot() voices started sounding");
        check(watched_reads.load(std::memory_order_relaxed) == 1,
              "dedup: worker read the clip exactly once (no double read)");

        watched_clip.store(nullptr, std::memory_order_release);
        m->stop(s1->source, true);
        m->stop(s2->source, true);
        audio::clip_gone(c);
        delete s1;
        delete s2;
        delete c;
    }

    // 4. Stop() + clip_gone() + delete AudioClip while queued behind busy loader:
    //    load is cancelled (never read by worker), voice never plays, zero UAF.
    {
        LoaderBlocker blocker;
        check(blocker.start(m), "cancel: loader busy on blocker");

        const fs::path f = write_bank("lazy_cancel.resource");
        AudioClip* c = make_clip("lazy_cancel", f, bank.size(), 0, true);
        auto* s = new audio::AudioSourceComponent();
        audio::set_source_clip(s, c);
        std::weak_ptr<const audio::ClipAudio> weak_ca;
        {
            const std::shared_ptr<const audio::ClipAudio>& ca = audio::source_clip(s);
            check(ca && ca->state() == audio::ClipAudio::State::Pending,
                  "cancel: clip is Pending behind busy loader");
            weak_ca = ca;
            watched_reads.store(0, std::memory_order_relaxed);
            watched_clip.store(ca.get(), std::memory_order_release);
        }
        m->play(s->source);

        // Stop and destroy AudioClip while loader is STILL blocked on blocker.
        m->stop(s->source, true);
        audio::clip_gone(c);
        delete c;

        check(blocker.finish(), "cancel: blocker released and finished");
        // Wait for mixer to process Stop + mem_worker to drop cancelled Stream.
        check(wait_until([&] { return weak_ca.expired(); }),
              "cancel: ClipAudio freed cleanly after Stop + clip_gone");
        check(watched_reads.load(std::memory_order_relaxed) == 0,
              "cancel: cancelled clip was never read by loader thread");
        check(!m->is_playing(s->source), "cancel: stopped source is not playing");

        watched_clip.store(nullptr, std::memory_order_release);
        delete s;
    }

    // 5. clip_gone() + delete AudioClip while an uncancelled PlayOneShot is queued behind busy loader:
    //    one-shot stream stays alive and plays cleanly without UAF.
    {
        LoaderBlocker blocker;
        check(blocker.start(m), "oneshot-destroy: loader busy on blocker");

        const fs::path f = write_bank("lazy_oneshot_destroy.resource");
        AudioClip* c = make_clip("lazy_oneshot_destroy", f, bank.size(), 0, true);
        auto* s = new audio::AudioSourceComponent();
        (void)audio::take_frame();
        std::weak_ptr<const audio::ClipAudio> weak_ca;
        {
            std::shared_ptr<const audio::ClipAudio> ca = audio::clip_audio(c);
            weak_ca = ca;
            watched_reads.store(0, std::memory_order_relaxed);
            watched_clip.store(ca.get(), std::memory_order_release);
            m->play_one_shot(s->source, ca, 1.0f);
        }

        // Destroy AudioClip while one-shot is still queued behind blocker.
        audio::clip_gone(c);
        delete c;

        check(blocker.finish(), "oneshot-destroy: blocker released and finished");
        int total_starts = 0;
        const bool sounded = wait_until([&] {
            total_starts += audio::take_frame().starts;
            return watched_reads.load(std::memory_order_relaxed) == 1 && total_starts >= 1;
        });
        check(sounded, "oneshot-destroy: live one-shot still loads and sounds cleanly with no UAF");

        watched_clip.store(nullptr, std::memory_order_release);
        m->stop(s->source, true);
        check(wait_until([&] { return weak_ca.expired(); }),
              "oneshot-destroy: ClipAudio freed cleanly once one-shot stops");
        delete s;
    }

    // 6. RADICAL_AUDIO_ASYNC_LAZY=0 restores synchronous main-thread reads.
    {
        test::set_env("RADICAL_AUDIO_ASYNC_LAZY", "0");
        const fs::path f = write_bank("lazy_sync_optout.resource");
        AudioClip* c = make_clip("lazy_sync_optout", f, bank.size(), 0, true);
        (void)audio::take_frame();
        std::shared_ptr<const audio::ClipAudio> ca = audio::clip_audio(c);
        const audio::FrameFigures f0 = audio::take_frame();
        check(ca != nullptr && ca->ready() && f0.clip_reads == 1,
              "RADICAL_AUDIO_ASYNC_LAZY=0: reads synchronously on main thread");
        audio::clip_gone(c);
        delete c;
        test::set_env("RADICAL_AUDIO_ASYNC_LAZY", "1");
    }

    // 7. RADICAL_AUDIO_PRELOAD=1 with preloadAudioData=false also defers on real-time loader.
    {
        test::set_env("RADICAL_AUDIO_PRELOAD", "1");
        const fs::path f = write_bank("no_preload_flag.resource");
        AudioClip* c = make_clip("no_preload_flag", f, bank.size(), 0, false /*preload_audio_data*/);
        auto* s = new audio::AudioSourceComponent();
        (void)audio::take_frame();
        audio::set_source_clip(s, c);
        const std::shared_ptr<const audio::ClipAudio>& ca = audio::source_clip(s);
        m->play(s->source);
        const audio::FrameFigures f0 = audio::take_frame();
        check(ca != nullptr && f0.clip_reads == 0,
              "preloadAudioData=false: defers clip read off main thread");
        check(wait_until([&] { return ca->ready() && m->waiting() == 0; }),
              "preloadAudioData=false: loader finishes reading and voice opens");
        m->stop(s->source, true);
        audio::clip_gone(c);
        delete s;
        delete c;
    }

    m->set_open_hook(nullptr);
    audio::shutdown();
}

void test_direct_playback(audio::Mixer* m, const fs::path& file, size_t size) {
    using Obj = Il2CppObject*;
    auto length = icall<float (*)(Obj)>("UnityEngine.AudioClip::get_length()");
    auto load = icall<Load>("UnityEngine.AudioClip::LoadAudioData()");
    auto get_clip = icall<Obj (*)(Obj)>("UnityEngine.AudioSource::get_clip()");
    auto set_clip = icall<void (*)(Obj, Obj)>("UnityEngine.AudioSource::set_clip(UnityEngine.AudioClip)");
    auto volume = icall<float (*)(Obj)>("UnityEngine.AudioSource::get_volume()");
    auto set_volume = icall<void (*)(Obj, float)>("UnityEngine.AudioSource::set_volume(System.Single)");
    auto priority = icall<int32_t (*)(Obj)>("UnityEngine.AudioSource::get_priority()");
    auto set_priority = icall<void (*)(Obj, int32_t)>("UnityEngine.AudioSource::set_priority(System.Int32)");
    auto pitch = icall<float (*)(Obj)>("UnityEngine.AudioSource::GetPitch(UnityEngine.AudioSource)");
    auto set_pitch =
        icall<void (*)(Obj, float)>("UnityEngine.AudioSource::SetPitch(UnityEngine.AudioSource,System.Single)");
    auto loop = icall<bool (*)(Obj)>("UnityEngine.AudioSource::get_loop()");
    auto set_loop = icall<void (*)(Obj, bool)>("UnityEngine.AudioSource::set_loop(System.Boolean)");
    auto awake = icall<bool (*)(Obj)>("UnityEngine.AudioSource::get_playOnAwake()");
    auto set_awake = icall<void (*)(Obj, bool)>("UnityEngine.AudioSource::set_playOnAwake(System.Boolean)");
    auto play =
        icall<void (*)(Obj, uint64_t)>("UnityEngine.AudioSource::PlayHelper(UnityEngine.AudioSource,System.UInt64)");
    auto stop = icall<void (*)(Obj, bool)>("UnityEngine.AudioSource::Stop(System.Boolean)");
    auto playing = icall<bool (*)(Obj)>("UnityEngine.AudioSource::get_isPlaying()");
    if (!length || !load || !get_clip || !set_clip || !volume || !set_volume || !priority || !set_priority ||
        !pitch || !set_pitch || !loop || !set_loop || !awake || !set_awake || !play || !stop || !playing) {
        check(false, "direct audio icalls registered");
        return;
    }

    // The wrapper cache uses m_CachedPtr at offset zero before managed::init.
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t n) { return std::calloc(1, n); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Obj, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_object_get_class = [](Obj) -> Il2CppClass* { return nullptr; };
    intptr_t clip_ptr = 0, source_ptr = 0;
    Obj clip = reinterpret_cast<Obj>(&clip_ptr), source = reinterpret_cast<Obj>(&source_ptr);
    std::unique_ptr<AudioClip> c(make_clip("direct", file, size, 0, false, 24000));
    audio::AudioSourceComponent s;
    managed::bind_wrapper(c.get(), clip);
    managed::bind_wrapper(&s, source);
    set_clip(source, clip);
    check(get_clip(source) == clip && length(clip) == 0.5f && !audio::clip_audio_read(c.get()),
          "direct clip assignment, identity and length keep data lazy");
    const auto reads = audio::clip_audio_reads();
    check(load(clip) && load(clip) && audio::clip_audio_reads() == reads + 1, "explicit loads reuse the clip data");
    AudioClip missing;
    intptr_t missing_ptr = reinterpret_cast<intptr_t>(&missing);
    check(!load(reinterpret_cast<Obj>(&missing_ptr)) && !load(nullptr), "missing and null clips fail to load");

    set_awake(source, false);
    set_volume(source, 0.5f);
    set_priority(source, 300);
    set_pitch(source, 2.0f);
    set_loop(source, true);
    check(!awake(source) && volume(source) == 0.5f && priority(source) == 256 && pitch(source) == 2 && loop(source),
          "direct source controls share the native state and clamp priority");
    check(!playing(source), "loading and assigning a clip leaves the source stopped");
    play(source, 0);
    check(playing(source), "queued Play counts as playing");
    std::vector<float> block(size_t(m->config().block) * 2);
    auto render = [&] { m->render(block.data(), m->config().block); };
    for (int i = 0; i < m->rate() / m->config().block; ++i) render();
    check(playing(source) && std::fabs(block.back() - 6000.0f / 32768.0f) < 0.002f,
          "looping playback mixes the bank's PCM at the requested volume");
    set_loop(source, false);
    for (int i = 0; i < m->rate() / m->config().block; ++i) render();
    check(!playing(source), "isPlaying clears at the clip end");
    play(source, 0);
    stop(source, true);
    check(!playing(source), "Stop clears queued playback");
    play(source, 0);
    set_clip(source, nullptr);
    check(!get_clip(source) && !playing(source), "clearing the clip stops playback and returns null");
}

void run_deterministic_mode() {
    TempDir tmp("deterministic");
    const std::vector<uint8_t> bank = build_pcm16_fsb5(1, 24000);
    const fs::path f = tmp.path / "det.resource";
    check(write_bytes(f, bank), "deterministic: wrote resource file");

    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", "");
    test::set_env("RADICAL_FIXED_DT", "50");
    test::set_env("RADICAL_AUDIO_PRELOAD", "0");
    test::set_env("RADICAL_AUDIO_ASYNC_LAZY", "1");
    player::timing::init();

    audio::Mixer* m = audio::mixer();
    check(m != nullptr && m->config().frame_driven && !m->has_loader(),
          "deterministic: null mixer is frame-driven with no loader thread");
    if (!m) return;

    test_direct_playback(m, f, bank.size());
    AudioClip* c = make_clip("det_lazy", f, bank.size(), 0, true, 24000);
    auto* s = new audio::AudioSourceComponent();
    (void)audio::take_frame();
    audio::set_source_clip(s, c);
    const std::shared_ptr<const audio::ClipAudio>& ca = audio::source_clip(s);
    const audio::FrameFigures f0 = audio::take_frame();
    check(ca != nullptr && ca->ready() && f0.clip_reads == 1,
          "deterministic: lazy clip stays 100% synchronous on main thread");

    m->play(s->source);
    audio::end_frame(0.02);
    check(m->is_playing(s->source), "deterministic: source plays on frame-driven mixer");

    m->stop(s->source, true);
    audio::clip_gone(c);
    delete s;
    delete c;
    audio::shutdown();
}

void run_wav_mode() {
    TempDir tmp("wav");
    const std::vector<uint8_t> bank = build_pcm16_fsb5(1, 24000);
    const fs::path f = tmp.path / "wav_clip.resource";
    const fs::path wav = tmp.path / "out.wav";
    check(write_bytes(f, bank), "wav: wrote resource file");

    test::set_env("RADICAL_AUDIO", ("wav:" + wav.string()).c_str());
    test::set_env("RADICAL_AUDIO_CLOCK", "");
    test::set_env("RADICAL_FIXED_DT", "");
    test::set_env("RADICAL_AUDIO_PRELOAD", "0");
    test::set_env("RADICAL_AUDIO_ASYNC_LAZY", "1");

    audio::Mixer* m = audio::mixer();
    check(m != nullptr && m->config().frame_driven && !m->has_loader(),
          "wav: mixer is frame-driven with no loader thread");
    if (!m) return;

    AudioClip* c = make_clip("wav_lazy", f, bank.size(), 0, true, 24000);
    auto* s = new audio::AudioSourceComponent();
    (void)audio::take_frame();
    audio::set_source_clip(s, c);
    const std::shared_ptr<const audio::ClipAudio>& ca = audio::source_clip(s);
    const audio::FrameFigures f0 = audio::take_frame();
    check(ca != nullptr && ca->ready() && f0.clip_reads == 1,
          "wav: lazy clip stays 100% synchronous on main thread");

    m->play(s->source);
    audio::end_frame(0.05);
    audio::clip_gone(c);
    delete s;
    delete c;
    audio::shutdown();

    std::error_code ec;
    const uintmax_t wav_size = fs::file_size(wav, ec);
    check(!ec && wav_size > 44, "wav: output WAV file contains mixed audio frames");
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "realtime";
    if (mode == "deterministic") run_deterministic_mode();
    else if (mode == "wav") run_wav_mode();
    else run_realtime_mode();
    return g_failures == 0 ? 0 : 1;
}
