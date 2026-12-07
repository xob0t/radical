// Direct tests of audio::create_fsb5_clip() load policies (sync vs async, pre-start and post-start),
// synchronous failure contract, RADICAL_AUDIO_TRACE=1 startup ordering, and bank handle release.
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
    // hook installation before pre-start g_background_loads submission.
    test::set_env("RADICAL_AUDIO_TRACE", "1");

    TempDir tmp("async");
    const fs::path sa = tmp.path / "StreamingAssets";
    const fs::path bank_file = sa / "sfx.bank";
    const fs::path bad_file = sa / "corrupt.bank";
    check(write_bytes(bank_file, build_pcm16_fsb5(3, 2048)), "wrote valid test bank");
    check(write_bytes(bad_file, {'N', 'O', 'P', 'E', 1, 2, 3, 4}), "wrote corrupt test bank");

    player::state.streaming_assets_path = sa.string();
    player::state.data_path = tmp.path.string();

    // 1. Pre-start WAV capture policy must choose synchronous from_sound().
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

    // 2. Pre-start RADICAL_AUDIO_CLOCK=frames with null output must choose synchronous from_sound().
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

    // 3. Pre-start RADICAL_AUDIO_ASYNC_FSB5=0 must choose synchronous from_sound() even on wall-clock null.
    {
        test::set_env("RADICAL_AUDIO", "null");
        test::set_env("RADICAL_AUDIO_CLOCK", "");
        test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "0");
        AudioClip* c = audio::create_fsb5_clip("sfx.bank", 0, false);
        check(c != nullptr, "pre-start ASYNC_FSB5=0 policy: create_fsb5_clip succeeds");
        if (c) {
            auto ca = audio::clip_audio(c);
            check(!c->load_in_background && ca && ca->ready(),
                  "pre-start ASYNC_FSB5=0 policy: non-streaming clip loads synchronously");
            audio::release_fsb5_clip(c);
        }
        audio::clear_fsb5_bank_cache();
    }

    // 4. Pre-start wall-clock null (same policy as Unity AudioClip under RADICAL_FIXED_DT):
    //    defers payload read, preserves synchronous null failures, and loads cleanly on start() with TRACE=1.
    {
        test::set_env("RADICAL_AUDIO", "null");
        test::set_env("RADICAL_AUDIO_CLOCK", "");
        test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "1");
        check(audio::create_fsb5_clip("missing.bank", 0, false) == nullptr,
              "async policy: missing bank fails synchronously with nullptr");
        check(audio::create_fsb5_clip("corrupt.bank", 0, false) == nullptr,
              "async policy: invalid bank header fails synchronously with nullptr");
        check(audio::create_fsb5_clip("sfx.bank", 99, false) == nullptr,
              "async policy: out-of-range subsound fails synchronously with nullptr");
        check(audio::create_fsb5_clip("sfx.bank", -1, false) == nullptr,
              "async policy: negative subsound fails synchronously with nullptr");

        AudioClip* pre = audio::create_fsb5_clip("sfx.bank", 0, false);
        check(pre != nullptr, "pre-start async policy: create_fsb5_clip succeeds");
        std::shared_ptr<const audio::ClipAudio> pre_ca = pre ? audio::clip_audio(pre) : nullptr;
        check(pre && pre->load_in_background && pre_ca && pre_ca->state() == audio::ClipAudio::State::Pending,
              "pre-start async policy: clip is Pending before mixer starts");

        // Starting the mixer installs open_hook_ BEFORE submitting g_background_loads and loads `pre`.
        audio::Mixer* m = audio::mixer();
        check(m != nullptr && !m->config().frame_driven, "real-time wall-clock null mixer started");
        check(wait_ready(pre_ca), "pre-start async clip loaded on background loader after mixer start (TRACE=1)");
        (void)audio::take_frame();  // flushes worker trace lines cleanly

        // 5. Post-start async creation + bank handle release on load completion.
        AudioClip* post = audio::create_fsb5_clip("sfx.bank", 1, false);
        check(post != nullptr, "post-start async policy: create_fsb5_clip succeeds");
        std::shared_ptr<const audio::ClipAudio> post_ca = post ? audio::clip_audio(post) : nullptr;
        check(post && post->load_in_background && wait_ready(post_ca),
              "post-start async clip loads asynchronously to Ready");

        // 6. Post-start RADICAL_AUDIO_ASYNC_FSB5=0 switches back to synchronous from_sound().
        test::set_env("RADICAL_AUDIO_ASYNC_FSB5", "0");
        AudioClip* sync_post = audio::create_fsb5_clip("sfx.bank", 2, false);
        check(sync_post != nullptr, "post-start ASYNC_FSB5=0: create_fsb5_clip succeeds");
        if (sync_post) {
            auto sync_ca = audio::clip_audio(sync_post);
            check(!sync_post->load_in_background && sync_ca && sync_ca->ready(),
                  "post-start ASYNC_FSB5=0: loads synchronously via from_sound()");
        }

        // 7. After clear_fsb5_bank_cache(), loaded non-streaming clips retain zero bank file handles,
        //    so removing the bank file succeeds even on Windows (where bank handles lack FILE_SHARE_DELETE)
        //    while the loaded clips remain alive.
        audio::clear_fsb5_bank_cache();
        std::error_code ec;
        const bool removed = fs::remove(bank_file, ec);
        check(removed && !ec,
              "bank handle release: removing bank file succeeds after clear_fsb5_bank_cache() while clips stay alive");

        if (pre) audio::release_fsb5_clip(pre);
        if (post) audio::release_fsb5_clip(post);
        if (sync_post) audio::release_fsb5_clip(sync_post);
        audio::shutdown();
    }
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

    // Pre-start clip in WAV mode must load synchronously.
    AudioClip* pre = audio::create_fsb5_clip("sfx.bank", 0, false);
    check(pre != nullptr, "frame-driven pre-start: create_fsb5_clip succeeds");
    if (pre) {
        auto ca = audio::clip_audio(pre);
        check(!pre->load_in_background && ca && ca->ready(),
              "frame-driven pre-start: clip loads synchronously via from_sound()");
    }

    audio::Mixer* m = audio::mixer();
    check(m != nullptr && m->config().frame_driven, "frame-driven WAV mixer started");

    // Post-start clip in WAV mode must also load synchronously.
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

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "frame-driven") == 0) run_frame_driven_mode();
    else run_default_mode();

    std::printf("fsb5_clip_policy_test: %s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}
