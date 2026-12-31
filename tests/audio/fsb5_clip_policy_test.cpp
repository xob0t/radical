// Direct tests of audio::create_fsb5_clip() load policies (pre-start synchronous, post-start async,
// frame-driven WAV, loader/streamer/output-thread startup failure fallbacks), synchronous failure
// contract, RADICAL_AUDIO_TRACE=1 startup ordering, and immediate bank handle release (including
// releasing a clip while still queued behind a busy loader).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "assets/asset_objects.h"
#include "audio/audio.h"
#include "audio/clip.h"
#include "audio/fsb5.h"
#include "audio/mixer.h"
#include "player/player.h"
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

bool wait_ready(const std::shared_ptr<const audio::ClipAudio>& clip) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (clip && clip->state() == audio::ClipAudio::State::Pending &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return clip && clip->ready();
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("radical_fsb5_policy_" + std::string(tag) + "_" + std::to_string(stamp));
        fs::create_directories(path / "StreamingAssets");
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void run_default_mode() {
    // Enable RADICAL_AUDIO_TRACE before any audio:: call so trace() caches true and exercises
    // hook installation before worker submissions.
    test::set_env("RADICAL_AUDIO_TRACE", "1");

    TempDir tmp("async");
    const fs::path sa = tmp.path / "StreamingAssets";
    const fs::path bank_file = sa / "sfx.bank";
    const fs::path release_bank_file = sa / "sfx_release.bank";
    const fs::path bad_file = sa / "corrupt.bank";
    check(write_bytes(bank_file, build_pcm16_fsb5(3, 2048)), "wrote valid test bank");
    check(write_bytes(release_bank_file, build_pcm16_fsb5(1, 2048)), "wrote release-while-queued test bank");
    check(write_bytes(bad_file, {'N', 'O', 'P', 'E', 1, 2, 3, 4}), "wrote corrupt test bank");

    player::state.streaming_assets_path = sa.string();
    player::state.data_path = tmp.path.string();

    // 1. Pre-start clips always load synchronously via from_sound() regardless of env (wav, clock=frames,
    //    ASYNC_FSB5=0, or wall-clock null) because the loader thread is not confirmed until start().
    {
        const fs::path wav_file = tmp.path / "prestart.wav";
        test::set_env("RADICAL_AUDIO", ("wav:" + wav_file.string()).c_str());
        test::set_env("RADICAL_AUDIO_CLOCK", "");
        test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");
        AudioClip* c = audio::create_fsb5_clip("sfx.bank", 0, false);
        check(c != nullptr, "pre-start wav policy: create_fsb5_clip succeeds");
        if (c) {
            auto ca = audio::clip_audio(c);
            check(!c->load_in_background && ca && ca->ready(),
                  "pre-start wav policy: non-streaming clip loads synchronously via from_sound()");
            audio::release_fsb5_clip(c);
        }
        audio::clear_fsb5_bank_cache();
    }
    {
        test::set_env("RADICAL_AUDIO", "null");
        test::set_env("RADICAL_AUDIO_CLOCK", "frames");
        test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");
        AudioClip* c = audio::create_fsb5_clip("sfx.bank", 0, false);
        check(c != nullptr, "pre-start clock=frames policy: create_fsb5_clip succeeds");
        if (c) {
            auto ca = audio::clip_audio(c);
            check(!c->load_in_background && ca && ca->ready(),
                  "pre-start clock=frames policy: non-streaming clip loads synchronously");
            audio::release_fsb5_clip(c);
        }
        audio::clear_fsb5_bank_cache();
    }
    {
        test::set_env("RADICAL_AUDIO", "null");
        test::set_env("RADICAL_AUDIO_CLOCK", "");
        test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");
        check(audio::create_fsb5_clip("missing.bank", 0, false) == nullptr,
              "failure contract: missing bank fails synchronously with nullptr");
        check(audio::create_fsb5_clip("corrupt.bank", 0, false) == nullptr,
              "failure contract: invalid bank header fails synchronously with nullptr");
        check(audio::create_fsb5_clip("sfx.bank", 99, false) == nullptr,
              "failure contract: out-of-range subsound fails synchronously with nullptr");
        check(audio::create_fsb5_clip("sfx.bank", -1, false) == nullptr,
              "failure contract: negative subsound fails synchronously with nullptr");

        AudioClip* pre = audio::create_fsb5_clip("sfx.bank", 0, false);
        check(pre != nullptr, "pre-start wall-clock null: create_fsb5_clip succeeds");
        if (pre) {
            auto pre_ca = audio::clip_audio(pre);
            check(!pre->load_in_background && pre_ca && pre_ca->ready(),
                  "pre-start wall-clock null: loads synchronously before start() confirms loader");
            audio::release_fsb5_clip(pre);
        }
        audio::clear_fsb5_bank_cache();
    }

    // 2. Start wall-clock null mixer (confirms live loader thread) and verify post-start async policy.
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", "");
    test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");
    audio::Mixer* m = audio::mixer();
    check(m != nullptr && !m->config().frame_driven && m->has_loader(),
          "real-time wall-clock null mixer started with loader thread");

    // 3. Releasing a clip while still queued behind a busy loader must immediately drop its
    //    preload entry and bank handle so clear_fsb5_bank_cache() + file deletion succeeds on Windows.
    {
        const std::vector<uint8_t> blk_bank = build_pcm16_fsb5(1, 256);
        audio::Fsb5Bank parsed;
        audio::Fsb5Location loc;
        std::string perr;
        auto whole = std::make_shared<audio::MemoryBytes>(blk_bank);
        check(audio::parse_fsb5_bank(*whole, parsed, &perr, &loc) && parsed.sounds.size() == 1,
              "release-while-queued: parsed blocker FSB5");
        const audio::Fsb5Sound& bs = parsed.sounds[0];
        auto blk_payload = std::make_shared<std::vector<uint8_t>>(
            blk_bank.begin() + ptrdiff_t(loc.offset + bs.data_offset),
            blk_bank.begin() + ptrdiff_t(loc.offset + bs.data_offset + bs.data_size));

        std::atomic<bool> blk_entered{false};
        std::atomic<bool> blk_release{false};
        auto blocker = audio::ClipAudio::deferred_sound(
            "loader_blocker", bs, audio::LoadType::CompressedInMemory,
            [blk_payload, &blk_entered, &blk_release](std::string*, double*) -> std::shared_ptr<audio::Bytes> {
                blk_entered.store(true, std::memory_order_release);
                while (!blk_release.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return std::make_shared<audio::MemoryBytes>(*blk_payload);
            });
        m->load_clip(blocker, audio::Mixer::LoadPriority::Background);
        const auto d0 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!blk_entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < d0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check(blk_entered.load(std::memory_order_acquire), "release-while-queued: loader busy on blocker");

        AudioClip* queued = audio::create_fsb5_clip("sfx_release.bank", 0, false);
        check(queued != nullptr && queued->load_in_background,
              "release-while-queued: post-start clip created as deferred background load");
        std::weak_ptr<const audio::ClipAudio> weak_queued;
        if (queued) {
            auto ca = audio::clip_audio(queued);
            check(ca && ca->state() == audio::ClipAudio::State::Pending,
                  "release-while-queued: clip is Pending behind busy loader");
            weak_queued = ca;
        }

        // Release clip + clear bank cache while loader is STILL blocked on `blocker`.
        if (queued) audio::release_fsb5_clip(queued);
        audio::clear_fsb5_bank_cache();

        std::error_code ec;
        const bool removed_while_busy = fs::remove(release_bank_file, ec);
        check(weak_queued.expired(),
              "release-while-queued: ClipAudio expired immediately while loader is still busy");
        check(removed_while_busy && !ec,
              "release-while-queued: bank file deleted immediately while loader is still busy");

        blk_release.store(true, std::memory_order_release);
        check(wait_ready(blocker), "release-while-queued: blocker finished after release");
        (void)audio::take_frame();
    }

    // 4. Post-start async creation + bank handle release on load completion.
    AudioClip* post = audio::create_fsb5_clip("sfx.bank", 1, false);
    check(post != nullptr, "post-start async policy: create_fsb5_clip succeeds");
    std::shared_ptr<const audio::ClipAudio> post_ca = post ? audio::clip_audio(post) : nullptr;
    check(post && post->load_in_background && wait_ready(post_ca),
          "post-start async clip loads asynchronously to Ready (TRACE=1)");
    (void)audio::take_frame();

    // 4b. Streaming CreateFsb5Clip: Unloaded -> LoadAudioData pre-warms -> Loaded -> Play consumes ->
    //     UnloadAudioData drops prewarm & read-ahead -> Unloaded -> reloadable cleanly.
    {
        AudioClip* stream_clip = audio::create_fsb5_clip("sfx.bank", 0, true);
        check(stream_clip != nullptr, "streaming fsb5: create_fsb5_clip(..., true) succeeds");
        if (stream_clip) {
            check(audio::clip_load_state(stream_clip) == audio::AudioDataLoadState::Unloaded,
                  "streaming fsb5: initial loadState is Unloaded");
            check(audio::load_clip_data(stream_clip), "streaming fsb5: load_clip_data accepted");
            const auto d0 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (audio::clip_load_state(stream_clip) != audio::AudioDataLoadState::Loaded &&
                   std::chrono::steady_clock::now() < d0)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            check(audio::clip_load_state(stream_clip) == audio::AudioDataLoadState::Loaded,
                  "streaming fsb5: loadState reaches Loaded after pre-warm");
            auto ca = audio::clip_audio(stream_clip);
            check(ca && ca->ready() && m->prewarm_ready(ca),
                  "streaming fsb5: pre-warmed stream ready in mixer pool");

            audio::Source src;
            m->set_clip(src, ca);
            m->play(src);
            check(src.stream && src.stream->opened() && src.stream->available() >= 2048,
                  "streaming fsb5: Play() consumes pre-warmed stream immediately");
            m->stop(src, true);
            m->set_clip(src, nullptr);

            check(audio::unload_clip_data(stream_clip), "streaming fsb5: unload_clip_data succeeds");
            check(audio::clip_load_state(stream_clip) == audio::AudioDataLoadState::Unloaded,
                  "streaming fsb5: loadState returns to Unloaded after unload_clip_data");
            check(audio::load_clip_data(stream_clip), "streaming fsb5: load_clip_data reloads after unload");
            const auto d1 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (audio::clip_load_state(stream_clip) != audio::AudioDataLoadState::Loaded &&
                   std::chrono::steady_clock::now() < d1)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            check(audio::clip_load_state(stream_clip) == audio::AudioDataLoadState::Loaded,
                  "streaming fsb5: reloaded clip reaches Loaded cleanly");
            std::weak_ptr<const audio::ClipAudio> weak_ca1 = ca;
            std::weak_ptr<const audio::ClipAudio> weak_ca2 = audio::clip_audio(stream_clip);
            ca.reset();
            check(audio::unload_clip_data(stream_clip), "streaming fsb5: final unload_clip_data succeeds");
            audio::release_fsb5_clip(stream_clip);
            // Wait for mixer thread to retire the stopped Voice (freed via collect()) and streamer to
            // drop unreferenced pre-warmed streams so no streaming ClipAudio pins the bank file handle.
            const auto d2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while ((!weak_ca1.expired() || !weak_ca2.expired()) && std::chrono::steady_clock::now() < d2) {
                m->collect();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            check(weak_ca1.expired() && weak_ca2.expired(),
                  "streaming fsb5: all unloaded streaming ClipAudios expired and released bank handles");
        }
    }

    // 5. Post-start RADICAL_AUDIO_ASYNC_FSB5=0 switches back to synchronous from_sound().
    test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "0");
    AudioClip* sync_post = audio::create_fsb5_clip("sfx.bank", 2, false);
    check(sync_post != nullptr, "post-start ASYNC_FSB5=0: create_fsb5_clip succeeds");
    if (sync_post) {
        auto sync_ca = audio::clip_audio(sync_post);
        check(!sync_post->load_in_background && sync_ca && sync_ca->ready(),
              "post-start ASYNC_FSB5=0: loads synchronously via from_sound()");
    }

    // 6. After clear_fsb5_bank_cache(), loaded non-streaming clips retain zero bank file handles.
    audio::clear_fsb5_bank_cache();
    std::error_code ec;
    const bool removed = fs::remove(bank_file, ec);
    check(removed && !ec,
          "bank handle release: removing bank file succeeds after clear_fsb5_bank_cache() while clips stay alive");

    if (post) audio::release_fsb5_clip(post);
    if (sync_post) audio::release_fsb5_clip(sync_post);
    audio::shutdown();
}

void run_frame_driven_mode() {
    TempDir tmp("wav");
    const fs::path sa = tmp.path / "StreamingAssets";
    const fs::path bank_file = sa / "sfx.bank";
    const fs::path wav_file = tmp.path / "capture.wav";
    check(write_bytes(bank_file, build_pcm16_fsb5(2, 2400)), "frame-driven: wrote test bank");

    player::state.streaming_assets_path = sa.string();
    player::state.data_path = tmp.path.string();
    test::set_env("RADICAL_AUDIO", ("wav:" + wav_file.string()).c_str());
    test::set_env("RADICAL_AUDIO_CLOCK", "");
    test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");

    AudioClip* pre = audio::create_fsb5_clip("sfx.bank", 0, false);
    check(pre != nullptr, "frame-driven pre-start: create_fsb5_clip succeeds");
    if (pre) {
        auto ca = audio::clip_audio(pre);
        check(!pre->load_in_background && ca && ca->ready(),
              "frame-driven pre-start: clip loads synchronously via from_sound()");
    }

    audio::Mixer* m = audio::mixer();
    check(m != nullptr && m->config().frame_driven, "frame-driven WAV mixer started");

    AudioClip* post = audio::create_fsb5_clip("sfx.bank", 1, false);
    check(post != nullptr, "frame-driven post-start: create_fsb5_clip succeeds");
    if (post) {
        auto ca = audio::clip_audio(post);
        check(!post->load_in_background && ca && ca->ready(),
              "frame-driven post-start: clip loads synchronously via from_sound()");
        if (m) {
            audio::Source src;
            m->set_clip(src, ca);
            m->play(src);
            audio::end_frame(0.05);
        }
    }

    if (pre) audio::release_fsb5_clip(pre);
    if (post) audio::release_fsb5_clip(post);
    audio::shutdown();

    std::error_code ec;
    const uint64_t wav_size = fs::file_size(wav_file, ec);
    check(!ec && wav_size > 44, "frame-driven: WAV capture wrote audio frames");
}

void run_start_failure_mode(const char* mode) {
    TempDir tmp(mode);
    const fs::path sa = tmp.path / "StreamingAssets";
    const fs::path bank_file = sa / "sfx.bank";
    check(write_bytes(bank_file, build_pcm16_fsb5(2, 2048)), "start-failure: wrote test bank");

    player::state.streaming_assets_path = sa.string();
    player::state.data_path = tmp.path.string();
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", "");
    test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");

    const bool fail_loader = std::strcmp(mode, "fail-loader") == 0;
    const bool fail_streamer = std::strcmp(mode, "fail-streamer") == 0;
    const bool fail_output = std::strcmp(mode, "fail-output") == 0;
    audio::Mixer::set_fail_worker_starts_for_tests(fail_streamer, fail_loader);
    audio::set_fail_output_thread_start_for_tests(fail_output);

    // Pre-start clip must load synchronously via from_sound() (never left Pending).
    AudioClip* pre = audio::create_fsb5_clip("sfx.bank", 0, false);
    check(pre != nullptr, "start-failure pre-start: create_fsb5_clip succeeds");
    if (pre) {
        auto ca = audio::clip_audio(pre);
        check(!pre->load_in_background && ca && ca->ready(),
              "start-failure pre-start: clip is Ready synchronously before start()");
    }

    audio::Mixer* m = audio::mixer();
    if (fail_output) {
        check(m == nullptr, "fail-output: audio::mixer() returns nullptr when output thread fails");
    } else if (fail_streamer) {
        check(m != nullptr && m->config().frame_driven && !m->has_loader(),
              "fail-streamer: mixer fell back to frame-driven with no loader");
    } else if (fail_loader) {
        check(m != nullptr && !m->config().frame_driven && !m->has_loader(),
              "fail-loader: real-time mixer started without loader thread");
    }

    // Post-start clip after any startup failure must also load synchronously via from_sound().
    AudioClip* post = audio::create_fsb5_clip("sfx.bank", 1, false);
    check(post != nullptr, "start-failure post-start: create_fsb5_clip succeeds");
    if (post) {
        auto ca = audio::clip_audio(post);
        check(!post->load_in_background && ca && ca->ready(),
              "start-failure post-start: clip loads synchronously via from_sound()");
    }

    if (pre) audio::release_fsb5_clip(pre);
    if (post) audio::release_fsb5_clip(post);
    audio::Mixer::set_fail_worker_starts_for_tests(false, false);
    audio::set_fail_output_thread_start_for_tests(false);
    audio::shutdown();
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    // The wall-clock cases need a run that isn't deterministic: under RADICAL_FIXED_DT a null mixer follows the frames.
    test::set_env("RADICAL_FIXED_DT", "");
    if (argc > 1 && std::strcmp(argv[1], "frame-driven") == 0) {
        run_frame_driven_mode();
    } else if (argc > 1 && (std::strcmp(argv[1], "fail-loader") == 0 || std::strcmp(argv[1], "fail-streamer") == 0 ||
                            std::strcmp(argv[1], "fail-output") == 0)) {
        run_start_failure_mode(argv[1]);
    } else {
        run_default_mode();
    }

    std::printf("fsb5_clip_policy_test: %s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}
