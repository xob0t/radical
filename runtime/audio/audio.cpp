#include "audio/audio.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "audio/audio_mixer.h"
#include "audio/bank_io.h"
#include "audio/output.h"
#include "audio/reverb.h"
#include "audio/worker_log.h"
#include "core/animation_curve.h"
#include "core/class_cache.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/platform.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "player/first_use.h"
#include "player/player.h"
#include "player/timing.h"
#include "serialize/asset_db.h"
#include "serialize/io.h"
#include "core/mutex.h"

namespace radical::audio {

namespace {

namespace ser = serialize;

// AudioManager (globalgamemanagers, class 11): the fields the mixer uses.
struct AudioManagerData {
    float volume = 1;
    float rolloff_scale = 1, doppler_factor = 1;
    int32_t sample_rate = 0;
    int32_t dsp_buffer_size = 0;
    int32_t virtual_voices = 512;
    int32_t real_voices = 32;
    bool disable_audio = false;
};
#define AF(path, kind, member) \
    ser::Field { path, ser::FieldKind::kind, static_cast<uint32_t>(offsetof(AudioManagerData, member)), nullptr, nullptr, true }
const ser::Field kAudioManagerFields[] = {
    AF("m_Volume", F32, volume),
    AF("Rolloff Scale", F32, rolloff_scale),
    AF("Doppler Factor", F32, doppler_factor),
    AF("m_SampleRate", I32, sample_rate),
    AF("m_DSPBufferSize", I32, dsp_buffer_size),
    AF("m_VirtualVoiceCount", I32, virtual_voices),
    AF("m_RealVoiceCount", I32, real_voices),
    AF("m_DisableAudio", Bool, disable_audio),
};
#undef AF
const ser::FieldTable kAudioManagerTable = {"AudioManager", kAudioManagerFields,
                                            sizeof(kAudioManagerFields) / sizeof(kAudioManagerFields[0])};
constexpr int32_t kAudioManagerClassId = 11;

AudioManagerData read_audio_manager() {
    AudioManagerData d;
    if (!assets::is_open()) return d;
    ser::SerializedFile* ggm = assets::db().file("globalgamemanagers");
    if (!ggm) return d;
    for (const ser::ObjectInfo& o : ggm->objects())
        if (ggm->object_class_id(o) == kAudioManagerClassId) {
            if (!assets::db().load_into(ser::ObjectHandle{ggm, &o}, kAudioManagerTable, &d))
                RWARN("audio", "AudioManager unreadable; defaults");
            break;
        }
    return d;
}

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

struct Engine {
    bool tried = false;
    std::array<float, 14> zone_values{};
    float rolloff_scale = 1, doppler_factor = 1;
    bool frame_driven = false;
    // A frame-driven null output: what a real-time run does off the main thread (the mix, opening streams, reading
    // the clips its loader reads) is left out of the frame's work (end_frame), so a deterministic run's frame times
    // stay those of the game's own work.
    bool off_main_excluded = false;
    std::string mode;
    std::unique_ptr<Mixer> mixer;
    std::unique_ptr<Output> output;  // frame-driven runs; real-time outputs live on the thread
    platform::NativeThread thread;  // the output's; never runs managed code: not a GC thread on the Vita
    std::atomic<bool> quit{false};
    double frame_time = 0;
    double started_at = 0;  // platform::now() at the engine's start
    int64_t frames_fed = 0;
    std::vector<float> buf;
    ~Engine() {
        quit.store(true);
        thread.join();
        if (mixer) mixer->stop_workers();
    }
};

struct CachedFsb5Bank {
    std::shared_ptr<SharedFile> file;
    Fsb5Location location;
    Fsb5Bank bank;
    std::shared_ptr<const std::vector<uint8_t>> decrypt_key;
};

struct Fsb5BankPathKey {
    std::string raw_path;  // the paths resolve_bank_path tries, in order: one key for one bank however it's spelled
    std::string streaming_dir;
    std::string data_dir;
    bool operator==(const Fsb5BankPathKey& o) const {
        return raw_path == o.raw_path && streaming_dir == o.streaming_dir && data_dir == o.data_dir;
    }
};

struct Fsb5BankPathKeyHash {
    size_t operator()(const Fsb5BankPathKey& k) const noexcept {
        size_t h = std::hash<std::string>{}(k.raw_path);
        h ^= std::hash<std::string>{}(k.streaming_dir) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<std::string>{}(k.data_dir) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

struct CachedFsb5BankPath {
    std::string canonical_path;
    std::shared_ptr<const CachedFsb5Bank> bank;
};

struct Fsb5ClipMeta {
    std::string bank_path;
    int32_t subsound_index = 0;
    bool stream = false;
};

struct PendingVorbisPrewarm {
    int channels = 0;
    int rate = 0;
    uint32_t crc = 0;
};

std::unordered_map<const AudioClip*, std::shared_ptr<const ClipAudio>> g_clips;
std::unordered_set<AudioClip*> g_owned_fsb5_clips;  // runtime clips owned by create_fsb5_clip(); main thread
std::unordered_map<const AudioClip*, Fsb5ClipMeta> g_fsb5_clip_meta;  // reload metadata after UnloadAudioData()
std::vector<PendingVorbisPrewarm> g_pending_vorbis_prewarms;  // Vorbis setups seen before engine start
std::vector<AudioSourceComponent*> g_sources;         // live AudioSourceComponents (dense, O(1) swap-and-pop); main thread
std::vector<AudioSourceComponent*> g_active_sources;  // playing/paused/recently-routed sources; main thread
std::vector<AudioSourceComponent*> g_awake_queue;     // Play On Awake candidates since the last update_frame; main thread
uint64_t g_clip_reads = 0;
std::unordered_map<std::string, std::shared_ptr<SharedFile>> g_files;  // under g_files_mutex: the loader opens them
platform::Mutex g_files_mutex;
std::unordered_map<std::string, std::shared_ptr<const CachedFsb5Bank>> g_fsb5_banks;  // under g_fsb5_banks_mutex
std::unordered_map<Fsb5BankPathKey, CachedFsb5BankPath, Fsb5BankPathKeyHash> g_fsb5_bank_paths;  // under g_fsb5_banks_mutex
platform::Mutex g_fsb5_banks_mutex;
std::atomic<int> g_frame_no{0};  // the frame, for the worker threads' trace lines
platform::Mutex g_trace_mutex;
std::vector<std::string> g_trace_lines;  // the worker threads' trace lines, logged by take_frame

std::vector<std::shared_ptr<const ClipAudio>> g_background_loads;  // loadInBackground clips loaded before the engine
std::vector<AudioClip*> g_background_primes;  // preloadAudioData streaming clips loaded before the engine
// Those, and the ones loaded since the engine's start, not yet handed to the mixer (feed_primes), the shortest last;
// main thread.
std::vector<AudioClip*> g_prime_backlog;
bool g_clip_tables_alive = true;
struct ClipTablesGuard {
    ~ClipTablesGuard() { g_clip_tables_alive = false; }
} g_clip_tables_guard;  // destroyed before g_prime_backlog, g_background_primes and g_clips

// RADICAL_AUDIO_PRIME=0 turns priming off (comparisons).
bool priming() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_AUDIO_PRIME");
        return !(v && *v == '0');
    }();
    return on;
}

// RADICAL_AUDIO_PRELOAD=0 disables eager AudioClip m_PreloadAudioData at scene load so clips load lazily on first Play.
bool preload_audio_enabled() {
    return env_switch("RADICAL_AUDIO_PRELOAD", true);
}

// RADICAL_AUDIO_KEEP_COMPRESSED=1 keeps DecompressOnLoad AudioClips in their compressed format (CompressedInMemory)
// instead of expanding them to PCM16 on load, cutting C-heap audio memory on constrained targets like the PS Vita.
bool keep_compressed_audio() {
    return env_switch("RADICAL_AUDIO_KEEP_COMPRESSED", false);
}

// RADICAL_AUDIO_ASYNC_FSB5=0 restores synchronous main-thread reads for non-streaming CreateFsb5Clip() (comparisons).
bool async_fsb5_enabled() {
    return env_switch("RADICAL_AUDIO_ASYNC_FSB5", true);
}

// RADICAL_AUDIO_ASYNC_LAZY=0 restores synchronous main-thread reads for lazy AudioClips (comparisons).
bool async_lazy_enabled() {
    return env_switch("RADICAL_AUDIO_ASYNC_LAZY", true);
}

FrameFigures g_frame;  // since the last take_frame; main thread
int g_call_depth = 0;  // MainCall nesting

// After what its threads use (the files, the trace, the clips): static teardown destroys it first, so the output,
// the streamer and the loader have stopped before those go, even without a shutdown().
Engine g;

bool trace() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_AUDIO_TRACE");
        return v && *v == '1';
    }();
    return on;
}

int frame_now() { return int(player::state.frame_count); }

const char* load_type_name(LoadType t) {
    switch (t) {
        case LoadType::DecompressOnLoad: return "decompress on load";
        case LoadType::CompressedInMemory: return "compressed in memory";
        case LoadType::Streaming: return "streaming";
    }
    return "?";
}

}  // namespace

bool frame_driven_clock(const std::string& kind, const std::string& clock, bool deterministic) {
    if (kind == "device" || kind == "device-silent") return false;  // a device keeps its own time
    if (!clock.empty()) return clock == "frames";
    return kind == "wav" || (kind == "null" && deterministic);
}

ResolvedAudioPolicy resolve_audio_policy(bool vita, bool frame_driven, const std::string& decode_cache_env,
                                         const std::string& decode_seconds_env, const std::string& memory_buffer_env,
                                         const std::string& stream_buffer_env, bool log_warnings) {
    auto parse_strict_int = [](const std::string& s, int min_v, int max_v, int& out) -> bool {
        if (s.empty() || s[0] < '0' || s[0] > '9') return false;
        errno = 0;
        char* end = nullptr;
        const long long val = std::strtoll(s.c_str(), &end, 10);
        if (errno != 0 || end != s.c_str() + s.size()) return false;
        if (val < min_v || val > max_v) return false;
        out = int(val);
        return true;
    };
    const PlatformAudioDefaults defaults = default_audio_policy(vita);
    ResolvedAudioPolicy out;
    out.stream_buffer_ms = frame_driven ? 500 : defaults.stream_buffer_ms;
    if (!stream_buffer_env.empty()) {
        int ms = 0;
        if (parse_strict_int(stream_buffer_env, 500, 10000, ms))
            out.stream_buffer_ms = ms;
        else if (log_warnings)
            RWARN("audio", "RADICAL_AUDIO_STREAM_BUFFER_MS=%s: expected 500..10000 ms; the default (%d) holds",
                  stream_buffer_env.c_str(), out.stream_buffer_ms);
    }
    out.memory_buffer_ms = frame_driven ? 0 : defaults.memory_buffer_ms;
    if (!memory_buffer_env.empty()) {
        int ms = 0;
        if (parse_strict_int(memory_buffer_env, 0, 10000, ms) && (ms == 0 || ms >= 250))
            out.memory_buffer_ms = ms;
        else if (log_warnings)
            RWARN("audio", "RADICAL_AUDIO_MEMORY_BUFFER_MS=%s: expected 0 or 250..10000 ms; the default (%d) holds",
                  memory_buffer_env.c_str(), out.memory_buffer_ms);
    }

    constexpr double kMaxDecodeCacheMiB = 1024.0;
    constexpr double kMaxDecodeSeconds = 3600.0;
    double mib = defaults.decode_cache_mib;
    if (!decode_cache_env.empty()) {
        char* end = nullptr;
        const double d = std::strtod(decode_cache_env.c_str(), &end);
        if (end != decode_cache_env.c_str() && *end == '\0' && std::isfinite(d) && d >= 0.0)
            mib = std::min(d, kMaxDecodeCacheMiB);
        else if (log_warnings)
            RWARN("audio", "RADICAL_AUDIO_DECODE_CACHE=%s: not a size in MiB; the default (%.1f) holds",
                  decode_cache_env.c_str(), defaults.decode_cache_mib);
    }
    double longest = defaults.decode_seconds;
    if (!decode_seconds_env.empty()) {
        char* end = nullptr;
        const double d = std::strtod(decode_seconds_env.c_str(), &end);
        if (end != decode_seconds_env.c_str() && *end == '\0' && std::isfinite(d) && d >= 0.0)
            longest = std::min(d, kMaxDecodeSeconds);
        else if (log_warnings)
            RWARN("audio", "RADICAL_AUDIO_DECODE_SECONDS=%s: not a duration in seconds; the default (%.1f) holds",
                  decode_seconds_env.c_str(), defaults.decode_seconds);
    }
    out.decode_cache_bytes = uint64_t(mib * 1024.0 * 1024.0);
    out.decode_seconds = longest;
    return out;
}

std::string resolve_output_kind(bool disable_audio, const std::string& audio_env, const std::string& window_env,
                                bool ignore_disable_env, std::string* wav_path_out, bool log_warnings) {
    if (wav_path_out) wav_path_out->clear();
    std::string spec = audio_env;
    const bool explicit_audio = !spec.empty();
    if (!explicit_audio) {
        // A run nobody watches (agents, tests) is one nobody should hear: without an explicit
        // RADICAL_AUDIO, a window other than the normal one means null.
        spec = window_env.empty() || window_env == "normal" ? "device" : "null";
        if (log_warnings && spec == "null")
            RLOG("audio", "RADICAL_WINDOW=%s and no RADICAL_AUDIO: audio goes to null", window_env.c_str());
    }
    std::string kind = spec;
    if (spec.compare(0, 4, "wav:") == 0) {
        kind = "wav";
        if (wav_path_out) *wav_path_out = spec.substr(4);
    }
    if (kind != "device" && kind != "null" && kind != "wav" && kind != "device-silent") {
        if (log_warnings) RWARN("audio", "RADICAL_AUDIO=%s not understood; using null", spec.c_str());
        kind = "null";
    }
    const bool ignore_disable = ignore_disable_env || explicit_audio;
    if (disable_audio && !ignore_disable) {
        if (log_warnings) RLOG("audio", "AudioManager.m_DisableAudio is set: mixing to null");
        kind = "null";
    } else if (disable_audio && log_warnings) {
        RLOG("audio", "AudioManager.m_DisableAudio is set, overridden by %s: output %s",
             explicit_audio ? "RADICAL_AUDIO" : "RADICAL_AUDIO_IGNORE_DISABLE=1", kind.c_str());
    }
    return kind;
}

namespace {

struct OutputConfig {
    std::string kind;
    std::string wav_path;
    bool frame_driven = false;
};

OutputConfig resolve_output_config(const AudioManagerData& am, bool log_warnings) {
    OutputConfig out;
    out.kind = resolve_output_kind(am.disable_audio, env("RADICAL_AUDIO"), env("RADICAL_WINDOW"),
                                   env("RADICAL_AUDIO_IGNORE_DISABLE") == "1", &out.wav_path, log_warnings);
    const std::string clock = env("RADICAL_AUDIO_CLOCK");
    const bool deterministic = player::timing::deterministic();
    out.frame_driven = frame_driven_clock(out.kind, clock, deterministic);
    if (log_warnings && clock == "frames" && !out.frame_driven)
        RWARN("audio", "RADICAL_AUDIO_CLOCK=frames needs null or wav output; using the real-time clock");
    if (log_warnings && clock.empty() && out.kind == "null" && deterministic)
        RLOG("audio", "deterministic run (RADICAL_FIXED_DT): the null mixer follows the frames "
                      "(RADICAL_AUDIO_CLOCK=realtime for the wall clock)");
    return out;
}

std::atomic<bool> g_fail_output_thread_for_tests{false};

// Policy for non-streaming CreateFsb5Clip() payload reads, matching Unity AudioClip's deferred path (#40/#42):
// - Pre-start clips (before start() has confirmed a running loader) always load synchronously via
//   ClipAudio::from_sound() so they never stay Pending if start() falls back to frame-driven or fails
//   to start its output, streamer, or loader thread.
// - Frame-driven runs (RADICAL_AUDIO=wav:..., RADICAL_AUDIO_CLOCK=frames, RADICAL_AUDIO=null in a deterministic
//   run, or a mixer that fell back to frame-driven / has no loader) and RADICAL_AUDIO_ASYNC_FSB5=0 always load
//   synchronously.
// - Wall-clock real-time runs with a confirmed loader thread (device, device-silent, RADICAL_AUDIO=null outside a
//   deterministic run, or with RADICAL_AUDIO_CLOCK=realtime) defer only the subsound payload read to loader_.
bool use_async_fsb5() {
    if (!async_fsb5_enabled()) return false;
    return g.mixer != nullptr && !g.frame_driven && !g.mixer->config().frame_driven && g.mixer->has_loader();
}

// Policy for lazy non-streaming AudioClip reads (RADICAL_AUDIO_PRELOAD=0 or preloadAudioData=false):
// - In wall-clock real-time runs with a confirmed loader thread (and unless RADICAL_AUDIO_ASYNC_LAZY=0),
//   defer the clip's file read to the mixer's loader thread instead of blocking the main game thread on
//   the first Play()/PlayOneShot().
// - Pre-start calls (before start() confirms a loader), frame-driven runs (RADICAL_AUDIO=wav:...,
//   RADICAL_AUDIO_CLOCK=frames, deterministic RADICAL_FIXED_DT with null output), startup-failure
//   fallbacks, and RADICAL_AUDIO_ASYNC_LAZY=0 stay synchronous so deterministic runs remain bit-identical.
bool use_async_lazy(const AudioClip* clip) {
    if (!clip) return false;
    if (preload_audio_enabled() && clip->preload_audio_data) return false;
    if (!async_lazy_enabled()) {
        RLOG_ONCE("audio", "async lazy clip loading off (RADICAL_AUDIO_ASYNC_LAZY=0)");
        return false;
    }
    return g.mixer != nullptr && !g.frame_driven && !g.mixer->config().frame_driven && g.mixer->has_loader();
}

void start() {
    g.tried = true;
    const double t_start = platform::now();
    struct Timed {
        double t0;
        ~Timed() { g_frame.start_seconds += platform::now() - t0; }
    } timed{t_start};
    const AudioManagerData am = read_audio_manager();
    if (std::isfinite(am.rolloff_scale)) g.rolloff_scale = std::max(am.rolloff_scale, 0.0f);
    if (std::isfinite(am.doppler_factor)) g.doppler_factor = std::max(am.doppler_factor, 0.0f);
    const OutputConfig out_cfg = resolve_output_config(am, true);
    const std::string& kind = out_cfg.kind;
    const std::string& wav_path = out_cfg.wav_path;
    g.frame_driven = out_cfg.frame_driven;
    g.off_main_excluded = out_cfg.frame_driven && kind == "null";
    g.mode = kind;

    MixerConfig cfg;
    cfg.trace_underruns = env_switch("RADICAL_AUDIO_UNDERRUNS", false);
    cfg.rate = 48000;
    if (am.sample_rate > 0) cfg.rate = am.sample_rate;
    if (int r = std::atoi(env("RADICAL_AUDIO_RATE").c_str()); r >= 8000 && r <= 192000) cfg.rate = r;
    cfg.block = am.dsp_buffer_size > 0 ? am.dsp_buffer_size : 1024;
    cfg.real_voices = am.real_voices > 0 ? am.real_voices : 32;
#if defined(__vita__)
    // Desktop Unity scenes commonly ship m_RealVoiceCount=32..64. Core 1 audio_out has headroom for
    // 24 real voices (~18-26% CPU on PS Vita), eliminating virtual-voice thrash during dense bursts
    // while still capping excessive counts to O(1) virtual cursor advance and zero decode CPU.
    constexpr int kVitaMaxRealVoices = kVitaAudioDefaults.max_real_voices;
    if (cfg.real_voices > kVitaMaxRealVoices) cfg.real_voices = kVitaMaxRealVoices;
#endif
    if (const std::string rv = env("RADICAL_AUDIO_REAL_VOICES"); !rv.empty()) {
        const int n = std::atoi(rv.c_str());
        if (n >= 1 && n <= 512) cfg.real_voices = n;
    }
    cfg.virtual_voices = std::max(cfg.real_voices, am.virtual_voices > 0 ? am.virtual_voices : 512);
    cfg.frame_driven = g.frame_driven;
    // Bus reverbs (reverb.h) on, or off (their dry level only). Off on the PS Vita by default: in Rubinite's church
    // (its always-on SFX reverb and the room's hall) they took the mixer from 4.7 to 7.6 ms per 1024-frame block
    // (docs/vita-game.md).
#if defined(__vita__)
    cfg.reverbs_off = true;
#endif
    if (const std::string rv = env("RADICAL_AUDIO_REVERB"); rv == "off") cfg.reverbs_off = true;
    else if (rv == "full") cfg.reverbs_off = false;
    // Real-time runs buffer 3 s on desktop (1.5 s on PS Vita, still 70+ DSP blocks to absorb ux0: stalls while
    // halving per-stream ring RAM and initial decode bursts) and keep up to 256 KiB of each played streaming clip
    // (40 MiB total, 16 MiB of it for primes) so short/medium SFX sit completely in RAM on MemWorker / mixer thread
    // and long streams ride smoothly through storage stalls on PS Vita ux0:. RADICAL_AUDIO_STREAM_BUFFER_MS=<ms>
    // overrides the stream buffer length (500..10000 ms). A prime keeps a stream's first part, 16 KiB for 16-bit
    // stereo PCM, so 16 MiB primes about 1,000 such clips; a clip left unprimed is read from the card at its first
    // play, which starts late. Primes and upgrades also leave the C heap a reserve (ClipAudio::set_read_ahead's
    // notes), so a title with little heap to spare primes fewer.
    //
    // A compressed clip in memory decodes on its own worker, which never waits for the card: 1 s ahead on desktop
    // (0.5 s on PS Vita, still 23+ mixer blocks at 21.3 ms/block while halving per-stream RAM and wasted pre-decode
    // on short/stolen voices). RADICAL_AUDIO_MEMORY_BUFFER_MS=<ms> sets it (250 at least).
    //
    // Short compressed clips are decoded once, when repeated within ClipAudio::kDecodeRepeatWindowSeconds, and kept
    // as 16-bit samples (ClipAudio::decode_once): a sound effect a fight plays hundreds of times is decoded once, not
    // once a play. Defaults: 8 MiB / 3.0 s on desktop; 32 MiB / 5.5 s on PS Vita (still guarded by the C-heap
    // headroom probe so dense combat banks stay cached without thrashing). RADICAL_AUDIO_DECODE_CACHE=<MiB> sets
    // the budget, 0 turns it off; RADICAL_AUDIO_DECODE_SECONDS=<s> the longest clip.
#if defined(__vita__)
    constexpr bool kIsVita = true;
#else
    constexpr bool kIsVita = false;
#endif
    const ResolvedAudioPolicy policy = resolve_audio_policy(
        kIsVita, g.frame_driven, env("RADICAL_AUDIO_DECODE_CACHE"), env("RADICAL_AUDIO_DECODE_SECONDS"),
        env("RADICAL_AUDIO_MEMORY_BUFFER_MS"), env("RADICAL_AUDIO_STREAM_BUFFER_MS"), true);
    cfg.stream_buffer_ms = policy.stream_buffer_ms;
    cfg.memory_buffer_ms = policy.memory_buffer_ms;
    if (!g.frame_driven) {
        ClipAudio::set_read_ahead(256 * 1024, 40 * 1024 * 1024, 16 * 1024 * 1024);
        ClipAudio::set_c_heap_probe(&platform::c_heap_free_bytes);
    }
    ClipAudio::set_decode_cache(policy.decode_cache_bytes, policy.decode_seconds);

    auto make = [kind, wav_path, block = cfg.block]() -> std::unique_ptr<Output> {
        if (kind == "wav") return make_wav_output(wav_path);
        if (kind == "device") return make_device_output(false, block);
        if (kind == "device-silent") return make_device_output(true, block);
        return make_null_output();
    };

    if (g.frame_driven) {
        g.output = make();
        int rate = cfg.rate;
        if (!g.output || !g.output->open(rate)) {
            RWARN("audio", "%s output failed to open; mixing to null", kind.c_str());
            g.output = make_null_output();
            g.mode = "null (fallback)";
        }
        g.mixer = std::make_unique<Mixer>(cfg);
    } else {
        // The output opens on its own thread (COM stays off the main thread); the mixer's
        // rate is the one the output ends up with. That thread runs at Realtime priority so hardware
        // audio grains never glitch, while the decode workers run at Low priority (below the main
        // thread) so background Vorbis decode bursts never preempt gameplay/render frames.
        std::promise<std::pair<int, std::string>> rate_promise;
        std::promise<Mixer*> mixer_promise;
        std::future<std::pair<int, std::string>> rate_future = rate_promise.get_future();
        std::shared_future<Mixer*> mixer_future = mixer_promise.get_future().share();
        const int preferred = cfg.rate;
        const bool started =
            !g_fail_output_thread_for_tests.load(std::memory_order_acquire) &&
            g.thread.start("radical_audio_out", [make, preferred, kind, rate_promise = std::move(rate_promise),
                                                 mixer_future]() mutable {
            std::unique_ptr<Output> out = make();
            int rate = preferred;
            bool fallback = false;
            if (!out || !out->open(rate)) {
                RWARN("audio", "%s output failed to open; mixing to null on the wall clock", kind.c_str());
                out = make_null_output();
                rate = preferred;
                fallback = true;
                out->open(rate);
            }
            rate_promise.set_value({rate, std::string(out->name()) + (fallback ? " (fallback)" : "")});
            Mixer* m = mixer_future.get();
            if (m) out->run(*m, g.quit);
            out->close();
        }, platform::NativeThread::kDefaultStack, kAudioOutThread.priority, kAudioOutThread.affinity);
        if (!started) {
            RERROR("audio", "no thread for the %s output: no audio", kind.c_str());
            g.mode = "none";
            return;
        }
        auto [rate, name] = rate_future.get();
        cfg.rate = rate;
#if defined(__vita__)
        // Keep DSP block duration at ~21.3 ms (512 frames @ 24 kHz) when VitaOutput 2x-upsamples a half-rate mix
        // into a 1024-frame 48 kHz hardware grain, so every grain mixes exactly one block with no alternating spikes.
        if (cfg.rate <= 24000 && cfg.block >= 1024) cfg.block /= 2;
#endif
        g.mode = name;
        g.mixer = std::make_unique<Mixer>(cfg);
        mixer_promise.set_value(g.mixer.get());
    }
    g.started_at = platform::now();
    g.buf.resize(4096 * 2);
    if (am.volume != 1.0f) g.mixer->set_listener_volume(am.volume);
    // Install the trace hook before submitting any background loads or primes so loader_/streamer_
    // never race on Mixer::open_hook_.
    if (trace())
        g.mixer->set_open_hook([](const OpenTimes& o) {
            // The worker threads' lines name the frame the main thread was in, about. They are kept for
            // the main thread to log at the frame's end (take_frame): even with the async log writer, a
            // full queue (or RADICAL_LOG_SYNC=1) can block the caller, and the workers must not wait on
            // logging while voices play.
            const int frame = o.worker ? g_frame_no.load(std::memory_order_relaxed) : frame_now();
            const ClipAudio* c = o.clip;
            char line[512];
            if (o.clip_read)
                std::snprintf(line, sizeof line, "trace: frame %d %s clip '%s' (%s, %s %d ch %d Hz, %llu bytes read "
                              "ahead) on the loader thread in %.2f ms: the file's open and reads %.2f ms%s", frame,
                              o.prime ? "primes" : "reads",
                              c->name().c_str(), load_type_name(c->load_type()),
                              o.ok ? codec_name(c->codec()) : "unreadable", c->channels(), c->rate(),
                              (unsigned long long)c->read_ahead_bytes(), o.decoder_seconds * 1000,
                              o.file_seconds * 1000, o.ok ? "" : "; it failed");
            else {
                const char* opener_name = o.opener == OpenTimes::Opener::MemWorker ? "in-memory worker"
                                          : o.opener == OpenTimes::Opener::Streamer ? "streamer"
                                                                                    : "main";
                std::snprintf(line, sizeof line, "trace: frame %d opens '%s' at clip frame %lld on the %s thread: decoder "
                              "%.2f ms, first %u frames %.2f ms; of it the file %.2f ms%s", frame,
                              c ? c->name().c_str() : "?", (long long)o.frame, opener_name,
                              o.decoder_seconds * 1000, unsigned(o.frames), o.fill_seconds * 1000,
                              o.file_seconds * 1000, o.ok ? "" : "; it failed");
            }
            if (!o.worker) {
                RLOG("audio", "%s", line);
                return;
            }
            std::lock_guard<platform::Mutex> lock(g_trace_mutex);
            g_trace_lines.emplace_back(line);
        });
    // loadInBackground clips loaded before the engine: queued at low priority so
    // any Play() promotes its clip ahead of them (frame-driven: read here synchronously).
    for (const auto& c : g_background_loads) g.mixer->load_clip(c, Mixer::LoadPriority::Background);
    g_background_loads.clear();
    if (!g.frame_driven && g.mixer->has_loader()) {
        for (const PendingVorbisPrewarm& vp : g_pending_vorbis_prewarms)
            g.mixer->prewarm_vorbis_setup(vp.channels, vp.rate, vp.crc);
    }
    g_pending_vorbis_prewarms.clear();
    // preloadAudioData streaming clips loaded before the engine: primed in real-time runs (frame-driven ones read at
    // the Play, as before, and so make nothing here). Their data is made at the frames' ends, a few at a time, the
    // shortest first (feed_primes): making 841 at once cost T2D's frame 392 53 ms on a PS Vita. (No log line here
    // either: shutdown sums the primes up.)
    if (!g.frame_driven && priming() && !g_background_primes.empty()) {
        g_prime_backlog = std::move(g_background_primes);
        std::stable_sort(g_prime_backlog.begin(), g_prime_backlog.end(),
                         [](const AudioClip* a, const AudioClip* b) { return a->length > b->length; });
    }
    g_background_primes.clear();
    RLOG("audio", "engine: output %s, %s clock, %d Hz stereo, DSP block %d, %d real / %d virtual voices%s%s; started in "
         "%.1f ms", g.mode.c_str(), g.frame_driven ? "frame-driven" : "real-time", cfg.rate, cfg.block, cfg.real_voices,
         cfg.virtual_voices, g.mode == "wav" ? ", file " : "", g.mode == "wav" ? wav_path.c_str() : "",
         (platform::now() - t_start) * 1000);
}

// The data folder's file a StreamRef names, once per name (a game's clips share a few). Main thread (the asset
// database).
const std::string& resource_path(const std::string& stream_path) {
    static std::unordered_map<std::string, std::string> paths;
    auto it = paths.find(stream_path);
    if (it != paths.end()) return it->second;
    const std::string name = ser::AssetDatabase::external_name(stream_path);
    std::string full = assets::db().data_dir();
    if (!full.empty() && full.back() != '/' && full.back() != '\\') full += '/';
    return paths[stream_path] = full + name;
}

// A preloadAudioData streaming clip waits in the backlog to be handed to the mixer, in its place by length. Main
// thread.
void queue_prime(AudioClip* clip) {
    auto at = std::upper_bound(g_prime_backlog.begin(), g_prime_backlog.end(), clip,
                               [](const AudioClip* a, const AudioClip* b) { return a->length > b->length; });
    g_prime_backlog.insert(at, clip);
}

// Hands the waiting primes to the mixer, as many as fit in 0.5 ms of the frame (one at least), the shortest first,
// from kPrimeDelay after the engine's start: a game's first audio call tends to come as a scene starts, when the
// frame reads the most (T2D's frame 393 read its pages 4-8 ms slower on a PS Vita while the first primes went to
// the card). The same for every clip with the flag, loaded before the engine's start or after it: a scene that
// loads many makes their data a few at a time too. Main thread, at each frame's end.
constexpr double kPrimeDelay = 1.0;
void feed_primes() {
    if (g_prime_backlog.empty() || !g.mixer || platform::now() < g.started_at + kPrimeDelay) return;
    const double end = platform::now() + 0.0005;
    do {
        AudioClip* c = g_prime_backlog.back();
        g_prime_backlog.pop_back();
        g.mixer->prime_clip(clip_audio(c));
    } while (!g_prime_backlog.empty() && platform::now() < end);
}

// Opened once, and shared by every clip in it. Any thread: the loader's (a prime's read) among them, so the lock is
// never held over the file's open or a log line, and the line never waits (worker_log.h): a resource that can't be
// opened for a clip nobody played doesn't hold a play's read of another file.
std::shared_ptr<SharedFile> shared_file(const std::string& full) {
    {
        std::lock_guard<platform::Mutex> lock(g_files_mutex);
        auto it = g_files.find(full);
        if (it != g_files.end()) return it->second;
    }
    std::unique_ptr<ser::IFile> f = ser::default_file_system().open(full);
    // Opened again for a read that finds the file busy (SharedFile): the loader's read of one clip's bank
    // doesn't hold the streamer's refill of another clip in the same file.
    std::shared_ptr<SharedFile> file =
        f ? std::make_shared<SharedFile>(std::move(f), [full] { return ser::default_file_system().open(full); }) : nullptr;
    bool first = false;
    {
        std::lock_guard<platform::Mutex> lock(g_files_mutex);
        auto [it, added] = g_files.emplace(full, file);
        if (!added) return it->second;  // another thread opened it meanwhile: one SharedFile a path
        first = true;
    }
    if (!file && first) AUDIO_LOG(Error, "cannot open %s", full.c_str());
    return file;
}

// Bank path resolution `(raw_path, streaming_dir, data_dir) -> (canonical_path, CachedFsb5Bank)` is
// cached after the first sandboxed open until clear_fsb5_bank_cache() is called (game bank files do not
// change on disk during a run; callers replacing bank files or roots must call clear_fsb5_bank_cache()).
std::shared_ptr<const CachedFsb5Bank> open_fsb5_bank_cached(const std::string& raw_path,
                                                            const std::string& streaming_dir,
                                                            const std::string& data_dir, std::string& matched_path,
                                                            std::string* error) {
    // The key is the lexical resolution (separators, "." segments), so a game's "<StreamingAssets>\\Ghost.bank" finds
    // the bank the first-use preload opened as "<StreamingAssets>/Ghost.bank".
    std::vector<std::string> candidates;
    if (!resolve_bank_path(raw_path, streaming_dir, data_dir, candidates, error)) return nullptr;
    std::string resolved;
    for (const std::string& c : candidates) resolved += c + '\n';
    const Fsb5BankPathKey path_key{std::move(resolved), streaming_dir, data_dir};
    const bool cache_path = async_fsb5_enabled();
    if (cache_path) {
        std::lock_guard<platform::Mutex> lock(g_fsb5_banks_mutex);
        auto pit = g_fsb5_bank_paths.find(path_key);
        if (pit != g_fsb5_bank_paths.end()) {
            matched_path = pit->second.canonical_path;
            return pit->second.bank;
        }
    }

    // Resolve and verify containment on the opened OS handle in strict precedence order
    // (StreamingAssets before data_dir) so an earlier absolute-path hit in data_dir can never
    // shadow a StreamingAssets bank and symlinks/junctions outside the roots are always blocked.
    // A bank's first open on a game frame is a first-use trace row of its own ("bank"; its reads are its).
    std::string traced_name;
    if (first_use::tracing_variants() && !bank_path_relative(raw_path, streaming_dir, traced_name)) traced_name.clear();
    first_use::BankScope traced(traced_name);
    SandboxedBankFile opened;
    if (!open_sandboxed_bank(raw_path, streaming_dir, data_dir, opened, error)) return nullptr;
    matched_path = opened.canonical_path;

    {
        std::lock_guard<platform::Mutex> lock(g_fsb5_banks_mutex);
        auto it = g_fsb5_banks.find(opened.cache_key);
        if (it != g_fsb5_banks.end()) {
            if (cache_path) g_fsb5_bank_paths.emplace(path_key, CachedFsb5BankPath{opened.canonical_path, it->second});
            return it->second;
        }
    }

    const uint64_t key_gen = fsb5_decrypt_key_generation();
    const std::shared_ptr<const std::vector<uint8_t>> decrypt_key = fsb5_decrypt_key();
    const std::string_view key_view =
        (decrypt_key && !decrypt_key->empty())
            ? std::string_view(reinterpret_cast<const char*>(decrypt_key->data()), decrypt_key->size())
            : std::string_view{};

    auto cached = std::make_shared<CachedFsb5Bank>();
    cached->file = std::move(opened.file);
    FileBytes whole(cached->file, 0, cached->file->size());
    if (!parse_fsb5_bank(whole, cached->bank, key_view, error, &cached->location)) return nullptr;
    if (cached->location.encrypted) cached->decrypt_key = decrypt_key;
    traced.done(uint32_t(cached->bank.sounds.size()));

    std::lock_guard<platform::Mutex> lock(g_fsb5_banks_mutex);
    if (fsb5_decrypt_key_generation() != key_gen) return cached;
    auto [it, added] = g_fsb5_banks.emplace(opened.cache_key, std::move(cached));
    if (cache_path) g_fsb5_bank_paths.emplace(path_key, CachedFsb5BankPath{opened.canonical_path, it->second});
    return it->second;
}

// What a bank's parsed header table holds in memory: its sounds and their Vorbis seek tables.
size_t bank_header_bytes(const CachedFsb5Bank& b) {
    size_t n = sizeof(CachedFsb5Bank) + b.bank.sounds.capacity() * sizeof(Fsb5Sound);
    for (const Fsb5Sound& s : b.bank.sounds) n += s.vorbis_seek.capacity() * sizeof(VorbisSeekEntry);
    return n;
}

std::string bank_basename(const std::string& path) {
    const size_t slash = path.find_last_of("/\\:");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

void queue_vorbis_prewarm(int channels, int rate, uint32_t crc) {
    if (channels < 1 || channels > kMaxChannels || rate <= 0 || rate > kMaxSampleRate) return;
    if (vorbis_setup_cached(channels, rate, crc)) return;
    if (g.mixer && !g.frame_driven && g.mixer->has_loader()) {
        g.mixer->prewarm_vorbis_setup(channels, rate, crc);
        return;
    }
    if (!g.tried) {
        for (const PendingVorbisPrewarm& vp : g_pending_vorbis_prewarms)
            if (vp.channels == channels && vp.rate == rate && vp.crc == crc) return;
        g_pending_vorbis_prewarms.push_back(PendingVorbisPrewarm{channels, rate, crc});
    }
}

bool make_fsb5_clip_audio(const std::string& bank_path, int32_t subsound_index, bool stream,
                          std::shared_ptr<const ClipAudio>& audio_out, Fsb5Sound& sound_out, std::string& name_out,
                          bool& async_payload_out) {
    if (subsound_index < 0) {
        RWARN("audio", "CreateFsb5Clip('%s', %d): negative subsound index", bank_path.c_str(), subsound_index);
        return false;
    }
    const std::string& streaming_dir = player::state.streaming_assets_path;
    const std::string data_dir = !player::state.data_path.empty() ? player::state.data_path
                                                                  : (assets::is_open() ? assets::db().data_dir() : "");
    std::string err;
    std::string matched;
    std::shared_ptr<const CachedFsb5Bank> bank =
        open_fsb5_bank_cached(bank_path, streaming_dir, data_dir, matched, &err);
    if (!bank) {
        RWARN("audio", "CreateFsb5Clip('%s', %d): %s", bank_path.c_str(), subsound_index, err.c_str());
        return false;
    }
    if (size_t(subsound_index) >= bank->bank.sounds.size()) {
        RWARN("audio", "CreateFsb5Clip('%s', %d): subsound index out of range (bank has %zu)", matched.c_str(),
              subsound_index, bank->bank.sounds.size());
        return false;
    }

    const Fsb5Sound& s = bank->bank.sounds[size_t(subsound_index)];
    if (!can_decode(s.codec)) {
        RWARN("audio", "CreateFsb5Clip('%s', %d): codec %s is not decoded", matched.c_str(), subsound_index,
              codec_name(s.codec));
        return false;
    }
    const uint64_t payload_offset = bank->location.offset + s.data_offset;
    const uint64_t payload_size = s.data_size;
    if (payload_offset > bank->file->size() || payload_size > bank->file->size() - payload_offset) {
        RWARN("audio", "CreateFsb5Clip('%s', %d): subsound data range out of bounds", matched.c_str(), subsound_index);
        return false;
    }

    constexpr uint64_t kMaxInMemorySoundBytes = 32u * 1024u * 1024u;
    if (!stream && payload_size > kMaxInMemorySoundBytes) {
        RWARN("audio", "CreateFsb5Clip('%s', %d): non-streaming subsound exceeds in-memory size limit", matched.c_str(),
              subsound_index);
        return false;
    }

    name_out = bank_basename(matched) + "#" + std::to_string(subsound_index);
    sound_out = s;
    const LoadType load_type = stream ? LoadType::Streaming : LoadType::CompressedInMemory;
    // Decide sync vs async before creating the clip: pre-start clips (before start() confirms a live
    // loader), frame-driven runs (RADICAL_AUDIO=wav:..., RADICAL_AUDIO_CLOCK=frames, a deterministic null),
    // startup-failure fallbacks, and RADICAL_AUDIO_ASYNC_FSB5=0 all use synchronous ClipAudio::from_sound(). Bank open,
    // header, bounds, and size validation above stays synchronous in all modes; only the payload read
    // is deferred once a real-time loader is running.
    async_payload_out = !stream && use_async_fsb5();
    const bool deferred = stream || async_payload_out;
    const bool encrypted = bank->location.encrypted && bank->decrypt_key && !bank->decrypt_key->empty();
    const uint64_t sub_bank_offset = s.data_offset;
    if (deferred) {
        std::shared_ptr<SharedFile> file = bank->file;
        std::shared_ptr<const std::vector<uint8_t>> key = encrypted ? bank->decrypt_key : nullptr;
        audio_out = ClipAudio::deferred_sound(
            name_out, s, load_type,
            [file = std::move(file), key = std::move(key), encrypted, payload_offset, payload_size,
             sub_bank_offset](std::string* err_out, double*) -> std::shared_ptr<Bytes> {
                try {
                    std::shared_ptr<Bytes> slice = std::make_shared<FileBytes>(file, payload_offset, payload_size);
                    if (encrypted && key && !key->empty()) {
                        slice = std::make_shared<Fsb5DecryptBytes>(std::move(slice), 0, payload_size, key,
                                                                   sub_bank_offset);
                    }
                    return slice;
                } catch (const std::bad_alloc&) {
                    if (err_out) *err_out = "out of memory";
                    return nullptr;
                }
            });
    } else {
        std::shared_ptr<Bytes> slice;
        try {
            slice = std::make_shared<FileBytes>(bank->file, payload_offset, payload_size);
            if (encrypted) {
                slice = std::make_shared<Fsb5DecryptBytes>(std::move(slice), 0, payload_size, bank->decrypt_key,
                                                           sub_bank_offset);
            }
        } catch (const std::bad_alloc&) {
            RWARN("audio", "CreateFsb5Clip('%s', %d): out of memory", matched.c_str(), subsound_index);
            return false;
        }
        const double t0 = platform::now();
        audio_out = ClipAudio::from_sound(name_out, s, std::move(slice), load_type, &err);
        // A real-time run's loader reads this payload (use_async_fsb5): not the frame's work (Engine).
        if (g.off_main_excluded && g.mixer && async_fsb5_enabled())
            player::timing::exclude_from_frame_work(platform::now() - t0);
        if (!audio_out) {
            RWARN("audio", "CreateFsb5Clip('%s', %d): %s", matched.c_str(), subsound_index, err.c_str());
            return false;
        }
    }
    return true;
}

}  // namespace

namespace {

// AudioSource from a scene or a prefab: the fields the mixer plays by. Unity 6.3 keeps the clip in m_Resource (an
// AudioResource), earlier versions in m_audioClip.
using AudioKeys = std::vector<NativeKeyframe>;
const ser::Field kAudioKeyFields[] = {
    RADICAL_SER_FIELD(NativeKeyframe, "time", F32, time),
    RADICAL_SER_FIELD(NativeKeyframe, "value", F32, value),
    RADICAL_SER_FIELD(NativeKeyframe, "inSlope", F32, in_tangent),
    RADICAL_SER_FIELD(NativeKeyframe, "outSlope", F32, out_tangent),
    RADICAL_SER_FIELD_OPT(NativeKeyframe, "weightedMode", I32, weighted_mode),
    RADICAL_SER_FIELD_OPT(NativeKeyframe, "inWeight", F32, in_weight),
    RADICAL_SER_FIELD_OPT(NativeKeyframe, "outWeight", F32, out_weight),
};
const ser::FieldTable kAudioKey = {"Keyframe", kAudioKeyFields, std::size(kAudioKeyFields)};
const ser::ArrayOps kAudioKeys = {&kAudioKey, ser::vec_resize<AudioKeys>, ser::vec_at<AudioKeys>};

std::shared_ptr<const NativeAnimationCurve> audio_curve(AudioKeys keys) {
    auto curve = std::make_shared<NativeAnimationCurve>();
    curve->keys = std::move(keys);
    return curve;
}

struct SourceData {
    ser::unity::PPtr game_object;
    bool enabled = true;
    ser::unity::PPtr output_group, clip, resource;
    bool play_on_awake = true;
    float volume = 1, pitch = 1, pan = 0, doppler = 1;
    float min_distance = 1, max_distance = 500;
    int32_t rolloff = 0;
    AudioKeys blend_keys, rolloff_keys, spread_keys, zone_keys;
    bool bypass_listener = false, bypass_zones = false;
    bool loop = false, mute = false, bypass_effects = false;
    int32_t priority = 128;
};
#define SF(path, kind, member) RADICAL_SER_FIELD_OPT(SourceData, path, kind, member)
#define SP(path, member) RADICAL_SER_STRUCT_OPT(SourceData, path, member, &ser::unity::PPtr::kFields)
const ser::Field kSourceFields[] = {
    SP("m_GameObject", game_object),
    SF("m_Enabled", Bool, enabled),
    SP("OutputAudioMixerGroup", output_group),
    SP("m_audioClip", clip),
    SP("m_Resource", resource),
    SF("m_PlayOnAwake", Bool, play_on_awake),
    SF("m_Volume", F32, volume),
    SF("m_Pitch", F32, pitch),
    SF("Loop", Bool, loop),
    SF("Mute", Bool, mute),
    SF("BypassEffects", Bool, bypass_effects),
    SF("BypassListenerEffects", Bool, bypass_listener),
    SF("BypassReverbZones", Bool, bypass_zones),
    {"reverbZoneMixCustomCurve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(SourceData, zone_keys), nullptr,
     &kAudioKeys, true},
    SF("Priority", I32, priority),
    SF("DopplerLevel", F32, doppler),
    SF("MinDistance", F32, min_distance),
    SF("MaxDistance", F32, max_distance),
    SF("rolloffMode", I32, rolloff),
    {"panLevelCustomCurve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(SourceData, blend_keys), nullptr,
     &kAudioKeys, true},
    {"rolloffCustomCurve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(SourceData, rolloff_keys), nullptr,
     &kAudioKeys, true},
    {"spreadCustomCurve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(SourceData, spread_keys), nullptr,
     &kAudioKeys, true},
    SF("Pan2D", F32, pan),
};
#undef SF
#undef SP
const ser::FieldTable kSourceTable = {"AudioSource", kSourceFields, sizeof(kSourceFields) / sizeof(kSourceFields[0])};

Object* load_audio_source(ser::ObjectHandle h) {
    SourceData d;
    if (!assets::db().load_into(h, kSourceTable, &d)) return nullptr;
    auto* s = new AudioSourceComponent();
    s->managed_class = assets::engine_class(int32_t(ClassID::AudioSource));
    s->enabled = d.enabled;
    s->source.volume = std::isfinite(d.volume) ? std::clamp(d.volume, 0.0f, 1.0f) : 1.0f;
    s->source.pitch = std::isfinite(d.pitch) ? std::clamp(d.pitch, -3.0f, 3.0f) : 1.0f;
    s->source.pan = std::isfinite(d.pan) ? std::clamp(d.pan, -1.0f, 1.0f) : 0.0f;
    s->source.loop = d.loop;
    s->source.mute = d.mute;
    s->bypass_effects = d.bypass_effects;
    s->bypass_listener_effects = d.bypass_listener;
    s->bypass_reverb_zones = d.bypass_zones;
    s->source.priority = std::clamp<int32_t>(d.priority, 0, 256);
    auto& p = s->spatial;
    p.doppler_level = std::isfinite(d.doppler) ? std::clamp(d.doppler, 0.0f, 5.0f) : 1.0f;
    p.rolloff = d.rolloff;
    if (!d.zone_keys.empty() && std::isfinite(d.zone_keys.front().value))
        p.zone_mix = std::clamp(d.zone_keys.front().value, 0.f, 1.1f);
    if (d.zone_keys.size() > 1) p.zone_curve = audio_curve(std::move(d.zone_keys));
    if (std::isfinite(d.max_distance)) p.max_distance = std::max(0.0f, d.max_distance);
    if (std::isfinite(d.min_distance)) p.min_distance = std::clamp(d.min_distance, 0.0f, p.max_distance);
    if (!d.blend_keys.empty() && std::isfinite(d.blend_keys.front().value))
        p.blend = std::clamp(d.blend_keys.front().value, 0.0f, 1.0f);
    if (d.blend_keys.size() > 1) p.blend_curve = audio_curve(std::move(d.blend_keys));
    if (!d.spread_keys.empty() && std::isfinite(d.spread_keys.front().value))
        p.spread = 360 * std::clamp(d.spread_keys.front().value, 0.0f, 1.0f);
    if (d.spread_keys.size() > 1) p.spread_curve = audio_curve(std::move(d.spread_keys));
    // Most 2D sources also serialize the default ease-out. Share the implicit curve with AddComponent.
    const auto& keys = d.rolloff_keys;
    const bool default_curve = keys.size() == 2 && keys[0].time == 0 && keys[0].value == 1 &&
        keys[0].out_tangent == 0 && keys[0].weighted_mode == 0 && keys[1].time == 1 &&
        keys[1].value == 0 && keys[1].in_tangent == 0 && keys[1].weighted_mode == 0;
    if (!keys.empty() && !default_curve) p.rolloff_curve = audio_curve(std::move(d.rolloff_keys));
    s->play_on_awake = d.play_on_awake;
    assets::adopt(h, s);
    // The clip: an AudioClip in either field (an AudioRandomContainer resource isn't modelled).
    for (const ser::unity::PPtr* p : {&d.resource, &d.clip}) {
        if (p->null()) continue;
        if (auto* c = fast_object_cast<AudioClip>(assets::load(h.file, *p))) {
            s->clip = c;
            s->clip_resolved = false;  // its data is read at its first Play (set_source_clip)
            break;
        }
    }
    if (!d.output_group.null()) {
        Object* g = assets::load(h.file, d.output_group);
        if (g && g->class_id == ClassID::AudioMixerGroup) s->output_group_id = g->instance_id;
    }
    assets::attach_game_object(h, d.game_object);
    note_awake(s);  // a scene's source wakes with its scene (a prefab asset's is dropped: it has no live GameObject)
    return s;
}

const bool g_source_factory = (assets::register_factory(ClassID::AudioSource, load_audio_source), true);

struct ZoneData {
    ser::unity::PPtr game_object;
    bool enabled = true;
    ZoneSettings settings;
};
#define ZF(path, kind, member) RADICAL_SER_FIELD_OPT(ZoneData, path, kind, settings.member)
const ser::Field kZoneFields[] = {
    RADICAL_SER_STRUCT_OPT(ZoneData, "m_GameObject", game_object, &ser::unity::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(ZoneData, "m_Enabled", Bool, enabled),
    ZF("m_MinDistance", F32, min_distance), ZF("m_MaxDistance", F32, max_distance),
    ZF("m_ReverbPreset", I32, preset), ZF("m_Room", I32, room),
    ZF("m_RoomHF", I32, room_hf), ZF("m_RoomLF", I32, room_lf),
    ZF("m_DecayTime", F32, decay), ZF("m_DecayHFRatio", F32, ratio),
    ZF("m_Reflections", I32, reflections), ZF("m_ReflectionsDelay", F32, early),
    ZF("m_Reverb", I32, reverb), ZF("m_ReverbDelay", F32, late),
    ZF("m_Diffusion", F32, diffusion), ZF("m_Density", F32, density),
    ZF("m_HFReference", F32, hf_ref), ZF("m_LFReference", F32, lf_ref),
};
#undef ZF
const ser::FieldTable kZoneTable = {"AudioReverbZone", kZoneFields, std::size(kZoneFields)};

Object* load_zone(ser::ObjectHandle h) {
    ZoneData d;
    if (!assets::db().load_into(h, kZoneTable, &d)) return nullptr;
    auto* z = new AudioReverbZone();
    z->managed_class = assets::engine_class(h.class_id());
    z->enabled = d.enabled;
    z->settings = d.settings;
    assets::adopt(h, z);
    assets::attach_game_object(h, d.game_object);
    return z;
}
const bool g_zone_factory = (assets::register_factory(ClassID::AudioReverbZone, load_zone), true);

// Unity stores low-pass frequency as a normalized distance curve. The 2D mixer uses its near end.
struct FilterKey { float value = 1; };
using FilterKeys = std::vector<FilterKey>;
struct FilterData {
    ser::unity::PPtr game_object;
    bool enabled = true;
    float cutoff = 5000, resonance = 1, distortion = 0.5f;
    FilterKeys keys;
};
const ser::Field kFilterValue[] = {RADICAL_SER_FIELD(FilterKey, "value", F32, value)};
const ser::FieldTable kFilterKey = {"Keyframe", kFilterValue, 1};
const ser::ArrayOps kFilterKeys = {&kFilterKey, ser::vec_resize<FilterKeys>, ser::vec_at<FilterKeys>};
const ser::Field kFilterFields[] = {
    RADICAL_SER_STRUCT_OPT(FilterData, "m_GameObject", game_object, &ser::unity::PPtr::kFields),
    RADICAL_SER_FIELD_OPT(FilterData, "m_Enabled", Bool, enabled),
    RADICAL_SER_FIELD_OPT(FilterData, "m_CutoffFrequency", F32, cutoff),
    RADICAL_SER_FIELD_OPT(FilterData, "m_DistortionLevel", F32, distortion),
    RADICAL_SER_FIELD_OPT(FilterData, "m_HighpassResonanceQ", F32, resonance),
    RADICAL_SER_FIELD_OPT(FilterData, "m_LowpassResonanceQ", F32, resonance),
    {"lowpassLevelCustomCurve.m_Curve", ser::FieldKind::Array, RADICAL_SER_OFF(FilterData, keys), nullptr,
     &kFilterKeys, true},
};
const ser::FieldTable kFilterTable = {"SourceFilter", kFilterFields, std::size(kFilterFields)};

float lowpass_hz(float level) { return 10.0f + 21990.0f * std::clamp(level, 0.0f, 1.0f); }

Object* load_source_filter(ser::ObjectHandle h) {
    FilterData d;
    if (!assets::db().load_into(h, kFilterTable, &d)) return nullptr;
    auto* f = new SourceFilter(ClassID(h.class_id()));
    f->managed_class = assets::engine_class(h.class_id());
    f->enabled = d.enabled;
    f->resonance = d.resonance;
    f->distortion = d.distortion;
    if (f->class_id == ClassID::AudioHighPassFilter) f->cutoff = d.cutoff;
    else if (!d.keys.empty()) f->cutoff = lowpass_hz(d.keys.front().value);
    assets::adopt(h, f);
    assets::attach_game_object(h, d.game_object);
    return f;
}
const bool g_filter_factories = (assets::register_factory(ClassID::AudioLowPassFilter, load_source_filter),
                                 assets::register_factory(ClassID::AudioDistortionFilter, load_source_filter),
                                 assets::register_factory(ClassID::AudioHighPassFilter, load_source_filter), true);

SourceFilters filters_on(const GameObject* go) {
    SourceFilters filters;
    if (!go) return filters;
    for (const Component* c : go->components) {
        const auto* f = fast_object_cast<SourceFilter>(c);
        if (!f || !f->enabled || f->destroyed) continue;
        if (f->class_id == ClassID::AudioDistortionFilter) {
            // The getter retains the raw input. Only the DSP limits the drive.
            filters.distortion = std::isfinite(f->distortion) ? std::clamp(f->distortion, 0.f, 0.9999f) : 0;
            continue;
        }
        const float hz = std::isfinite(f->cutoff) ? std::clamp(f->cutoff, 10.0f, 22000.0f) : 0;
        const float q = std::isfinite(f->resonance) ? std::clamp(f->resonance, 1.0f, 10.0f) : 1;
        if (f->class_id == ClassID::AudioLowPassFilter) {
            filters.low_hz = hz;
            filters.low_q = q;
            filters.low_after = filters.distortion > 0;
        } else {
            filters.high_hz = hz;
            filters.high_q = q;
            filters.high_after = filters.distortion > 0;
        }
    }
    return filters;
}

void sync_filters(AudioSourceComponent* s, SourceFilters next) {
    next.eq = s->port_filters.eq;
    if (s->port_filters.low_hz > 0) {
        next.low_hz = s->port_filters.low_hz;
        next.low_q = s->port_filters.low_q;
    }
    if (s->port_filters.high_hz > 0) {
        next.high_hz = s->port_filters.high_hz;
        next.high_q = s->port_filters.high_q;
    }
    if (s->bypass_effects) next = {};
    auto& current = s->source.filters;
    if (current.low_hz == next.low_hz && current.high_hz == next.high_hz &&
        current.low_q == next.low_q && current.high_q == next.high_q && current.distortion == next.distortion &&
        current.low_after == next.low_after && current.high_after == next.high_after && current.eq == next.eq) return;
    current = next;
    if (g.mixer && (s->source.paused || g.mixer->is_playing(s->source))) g.mixer->update_params(s->source);
}

// Resolve once per frame, and only if a spatial voice needs a listener. Never retain a
// Transform across frames or send scene objects to the mixer thread.
struct Listener {
    int32_t id = 0;
    Vector3 position{}, right{}, forward{};
    uint64_t transform_generation = 0;
    uint64_t pose_version = 0;
};

ClassCache<Behaviour> g_listeners(ClassID::AudioListener);
ClassCache<AudioReverbZone> g_reverb_zones(ClassID::AudioReverbZone);

inline bool vec3_exact(const Vector3& a, const Vector3& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

Listener active_listener() {
    // Select on every call (enable and hierarchy changes need no pose change).
    // Share the pose comparison across emitters, including multiple plays in a frame.
    static Listener last;
    int32_t id = 0;
    Transform* transform = nullptr;
    for (Behaviour* listener : g_listeners.view()) {
        auto* go = listener->game_object;
        if (!listener->enabled || listener->destroying || !go || go->persistent_asset || !go->active_in_hierarchy())
            continue;
        if (id && id < listener->instance_id) continue;
        if (auto* t = go->transform()) {
            id = listener->instance_id;
            transform = t;
        }
    }
    if (!transform) return {};
    const uint64_t generation = transform_change_generation();
    if (id != last.id || generation != last.transform_generation) {
        const auto q = transform->rotation();
        Listener next{id, transform->position(), rotate(q, {1, 0, 0}), rotate(q, {0, 0, 1}),
                      generation, last.pose_version};
        if (id != last.id || !vec3_exact(next.position, last.position) ||
            !vec3_exact(next.right, last.right) || !vec3_exact(next.forward, last.forward))
            ++next.pose_version;
        last = next;
    }
    return last;
}

// Approximation to the normalized Room and Generic impulse norms measured by ZoneProbe.cs.
// The first reflection's delay, in contrast, scales linearly across the transition.
float zone_gain(float weight) {
    constexpr float gains[] = {0, .0157f, .039f, .082f, .128f, .196f, .243f, .43f, 1};
    const float x = weight * 8;
    const int i = std::min(int(x), 7);
    return gains[i] + (x - i) * (gains[i + 1] - gains[i]);
}

void sync_zone(Listener& listener, bool& searched) {
    if (g.mixer->config().reverbs_off) return;
    const auto& zones = g_reverb_zones.view();
    if (zones.empty()) {
        static constexpr std::array<float, 14> kZeroZone{};
        if (g.zone_values != kZeroZone) {
            g.zone_values = kZeroZone;
            g.mixer->set_zone(nullptr);
        }
        return;
    }
    std::array<float, 14> values{};
    // A single shared tank. In overlaps use the strongest zone, breaking ties by instance id.
    float best = 0;
    int32_t id = 0;
    for (AudioReverbZone* zone : zones) {
        auto* go = zone->game_object;
        if (!zone->enabled || zone->destroying || !go || go->persistent_asset || !go->active_in_hierarchy()) continue;
        const auto& p = zone->settings;
        auto* t = go->transform();
        if (!t || !p.preset) continue;
        if (!searched) {
            listener = active_listener();
            searched = true;
        }
        if (!listener.id) break;
        const float distance = unity_math::length(unity_math::sub(t->position(), listener.position));
        if (!(distance < p.max_distance)) continue;
        const float w = distance <= p.min_distance ? 1 : (p.max_distance - distance) / (p.max_distance - p.min_distance);
        if (!(w > 0 && w <= 1) || w < best || (w == best && zone->instance_id > id)) continue;
        best = w;
        id = zone->instance_id;
        // The return has its own -100 dB dry floor in Unity. The original voice stays on its usual bus.
        values = {-10000, p.room + 2000.f * std::log10(zone_gain(w)), float(p.room_hf), p.decay, p.ratio,
                  float(p.reflections), p.early * w, float(p.reverb), p.late * w, p.diffusion, p.density,
                  p.hf_ref, float(p.room_lf), p.lf_ref};
    }
    if (g.zone_values == values) return;
    g.zone_values = values;
    if (best > 0) {
        auto params = unity_reverb_params(values);
        // Approximate late level correction (dB) fitted to ZoneProbe's 0.1 to 5 second decay sweep.
        // Short zones have less tail energy than a bus using the same normalized tank.
        const float decay = std::clamp(params.decay_ms, 100.f, 20000.f) * .001f;
        params.late_db += std::min(0.f, .3f - 1.6f / (.125f + decay));
        g.mixer->set_zone(&params);
    } else {
        g.mixer->set_zone(nullptr);
    }
}

bool fixed_velocity(const AudioSourceComponent& s) {
    if (s.spatial.velocity_mode != 0) return s.spatial.velocity_mode == 1;
    for (auto* c : s.game_object->components)
        if (c && (c->class_id == ClassID::Rigidbody || c->class_id == ClassID::Rigidbody2D)) return true;
    return false;
}

float distance_gain(const SpatialSettings& p, float distance, float normalized) {
    if (p.rolloff == 2) {
        // SpatialSettings curves are immutable shared_ptr<const NativeAnimationCurve>, so evaluate_unlocked()
        // avoids SpinRwMutex atomic lock_shared/unlock_shared on every active 3D source per frame.
        if (p.rolloff_curve) return std::clamp(p.rolloff_curve->evaluate_unlocked(normalized), 0.0f, 1.0f);
        // Default custom curve on AddComponent: two flat tangents, 1 at zero to 0 at max.
        return 1 - normalized * normalized * (3 - 2 * normalized);
    }
    if (p.rolloff == 1) {
        if (distance <= p.min_distance) return 1;
        if (distance >= p.max_distance) return 0;
        return (p.max_distance - distance) / (p.max_distance - p.min_distance);
    }
    // Unity 2020's logarithmic mode continues to fall beyond maxDistance. The project
    // rolloff scale multiplies only the part of the distance beyond minDistance.
    if (p.min_distance == 0) return 0;
    return p.min_distance / (p.min_distance + std::max(0.0f, distance - p.min_distance) * g.rolloff_scale);
}

// Rotate each input direction by half the spread around listener up. Keep the
// vertical component in the distance so an overhead source pans to the centre.
SpatialPan spatial_pan(const Listener& listener, const Vector3& offset, float distance, float blend, float spread,
                       SourceMotion& motion) {
    using namespace unity_math;
    if (!(blend > 0)) return {};
    if (!(distance > 0)) return {blend, 0, 0, spread > 0};
    const float inv_d = 1.0f / distance;
    float x = dot(offset, listener.right) * inv_d, width = 0;
    if (spread > 0) {
        if (spread != motion.cached_spread_eval) {
            const auto half = detmath::sincos(spread * (0.5f * kDeg2Rad));
            motion.cached_spread_eval = spread;
            motion.cached_spread_cos = half.c;
            motion.cached_spread_sin = half.s;
        }
        x *= motion.cached_spread_cos;
        width = dot(offset, listener.forward) * inv_d * motion.cached_spread_sin;
    }
    if (!std::isfinite(x) || !std::isfinite(width)) return {};
    return {blend, x - width, x + width, spread > 0};
}

inline bool spatial_settings_unchanged(const SourceMotion& motion, const AudioSourceComponent& s) {
    const auto& p = s.spatial;
    return motion.cached_blend == p.blend && motion.cached_spread == p.spread &&
           motion.cached_doppler == p.doppler_level && motion.cached_zone_mix == p.zone_mix &&
           motion.cached_min_dist == p.min_distance && motion.cached_max_dist == p.max_distance &&
           motion.cached_rolloff == p.rolloff && motion.cached_vel_mode == p.velocity_mode &&
           motion.cached_bypass_zones == s.bypass_reverb_zones &&
           motion.cached_blend_curve == p.blend_curve.get() &&
           motion.cached_rolloff_curve == p.rolloff_curve.get() &&
           motion.cached_spread_curve == p.spread_curve.get() &&
           motion.cached_zone_curve == p.zone_curve.get() &&
           (p.velocity_mode != 0 || s.game_object->components.size() == motion.cached_comp_count);
}

inline bool computes_zero_beyond_max(const SpatialSettings& p) {
    if (!(p.max_distance > 0.0f) || p.rolloff == 0) return false;  // Logarithmic continues past maxDistance
    const float blend1 = p.blend_curve ? std::clamp(p.blend_curve->evaluate_unlocked(1.0f), 0.0f, 1.0f) : p.blend;
    if (blend1 < 1.0f) return false;
    return distance_gain(p, p.max_distance, 1.0f) <= 0.0f;
}

void add_active_source(AudioSourceComponent* s) {
    if (!s || s->active_list_slot >= 0 || !g_clip_tables_alive) return;
    s->active_list_slot = int32_t(g_active_sources.size());
    g_active_sources.push_back(s);
}

void remove_active_source(AudioSourceComponent* s) {
    if (!s || s->active_list_slot < 0 || !g_clip_tables_alive) return;
    const size_t idx = size_t(s->active_list_slot);
    AudioSourceComponent* back = g_active_sources.back();
    g_active_sources[idx] = back;
    back->active_list_slot = int32_t(idx);
    g_active_sources.pop_back();
    s->active_list_slot = -1;
}

void remove_live_source(AudioSourceComponent* s) {
    if (!s || s->source_list_slot < 0 || !g_clip_tables_alive) return;
    const size_t idx = size_t(s->source_list_slot);
    AudioSourceComponent* back = g_sources.back();
    g_sources[idx] = back;
    back->source_list_slot = int32_t(idx);
    g_sources.pop_back();
    s->source_list_slot = -1;
}

void sync_spatial(AudioSourceComponent& s, const Listener& listener, float dt, bool starting) {
    using namespace unity_math;
    auto& motion = s.motion;
    auto& source = s.source;
    const auto& p = s.spatial;
    auto* t = s.game_object ? s.game_object->transform() : nullptr;
    const bool spatial = p.spatial() && listener.id && t;
    const bool settings_same = motion.spatial_cached && spatial && spatial_settings_unchanged(motion, s);
    // Transform::position already caches the world pose and invalidates descendants
    // on parent changes. Avoid re-hashing the entire chain when an unrelated object moves.
    const uint64_t generation = listener.transform_generation;
    const bool cached = motion.spatial_cached && generation == motion.cached_global_tgen;
    const Vector3 pos = spatial && !cached ? t->position() : motion.cached_src_pos;
    if (!starting && !motion.just_started && settings_same && motion.listener_id == listener.id) {
        if (listener.pose_version == motion.listener_pose_version && source.doppler == 1.0f &&
            (!motion.fixed || (motion.velocity.x == 0.0f && motion.velocity.y == 0.0f && motion.velocity.z == 0.0f)) &&
            (cached || vec3_exact(pos, motion.cached_src_pos))) {
            motion.cached_global_tgen = generation;
            return;
        }
        // Fast silent-beyond-maxDistance cull: if attenuation is already 0 and remains 0 beyond
        // max_distance (Linear/Custom rolloff hitting 0 at normalized=1 with full 3D blend), skip
        // sqrt, curve evaluation, pan/sincos, Doppler, and mixer Command::Params until back in range.
        if (motion.cached_zero_beyond_max && source.attenuation == 0.0f && !g.mixer->has_active_oneshots(source)) {
            const Vector3 off = sub(pos, listener.position);
            const float d2 = dot(off, off);
            if (d2 >= p.max_distance * p.max_distance) {
                motion.beyond_max_silent = true;
                motion.cached_global_tgen = generation;
                motion.cached_src_pos = pos;
                return;
            }
            if (motion.beyond_max_silent) {
                motion.beyond_max_silent = false;
                motion.listener_id = 0;  // re-seed Doppler positions cleanly on re-entry
            }
        }
    }
    float attenuation = 1, doppler = 1, mix = p.zone_mix;
    SpatialPan pan;
    if (spatial) {
        const Vector3 offset = sub(pos, listener.position);
        const float distance = length(offset);
        const float normalized = p.max_distance > 0 ? std::min(distance / p.max_distance, 1.0f) : 1;
        if (p.zone_curve) mix = p.zone_curve->evaluate_unlocked(normalized);
        const float blend = p.blend_curve ? std::clamp(p.blend_curve->evaluate_unlocked(normalized), 0.0f, 1.0f) : p.blend;
        attenuation = (1 - blend) + blend * distance_gain(p, distance, normalized);
        const float spread = p.spread_curve ? 360 * std::clamp(p.spread_curve->evaluate_unlocked(normalized), 0.0f, 1.0f)
                                            : p.spread;
        const bool zero_beyond_max = settings_same ? motion.cached_zero_beyond_max : computes_zero_beyond_max(p);
        pan = spatial_pan(listener, offset, distance, blend, spread, motion);
        const float next_spread_eval = motion.cached_spread_eval;
        const float next_spread_cos = motion.cached_spread_cos;
        const float next_spread_sin = motion.cached_spread_sin;

        const size_t comp_count = s.game_object->components.size();
        bool fixed;
        if (p.velocity_mode != 0) {
            fixed = (p.velocity_mode == 1);
        } else if (motion.spatial_cached && motion.cached_vel_mode == 0 && motion.cached_comp_count == comp_count) {
            fixed = motion.cached_fixed_vel;
        } else {
            fixed = fixed_velocity(s);
        }
        if (motion.beyond_max_silent || motion.listener_id != listener.id || motion.fixed != fixed ||
            (starting && !g.mixer->is_playing(source))) {
            const bool fresh_start = starting && !g.mixer->is_playing(source);
            motion = {};
            motion.listener_id = listener.id;
            motion.fixed = fixed;
            motion.position = pos;
            motion.listener_position = listener.position;
            motion.just_started = fresh_start;
        } else if (starting) {
            // A new one-shot shares the live source's pitch. Don't consume this frame's motion twice.
            doppler = source.doppler;
        } else if (motion.just_started) {
            // First update after Play(): re-seed from the post-spawn/post-teleport transform so pooled
            // emitters moved right after Play() never produce a single-frame teleport velocity spike.
            motion.position = pos;
            motion.listener_position = listener.position;
            motion.velocity = {};
            motion.just_started = false;
        } else {
            if (dt > 0 && distance > 0 && p.doppler_level > 0) {
                const Vector3 velocity = fixed ? motion.velocity : scale(sub(pos, motion.position), 1 / dt);
                const Vector3 listener_velocity = scale(sub(listener.position, motion.listener_position), 1 / dt);
                const float radial = dot(sub(velocity, listener_velocity), offset) / distance;
                // Offline Unity 2020 tone sweeps: linear shift at 340 units/s, scaled by spatial blend,
                // clamped to [0, 3] so extreme relative velocities or teleports never blow up voice pitch.
                doppler = std::clamp(1.0f - radial * (blend * p.doppler_level * g.doppler_factor / 340.0f), 0.0f, 3.0f);
            }
            if (!fixed) motion.position = pos;
            motion.listener_position = listener.position;
        }
        motion.cached_spread_eval = next_spread_eval;
        motion.cached_spread_cos = next_spread_cos;
        motion.cached_spread_sin = next_spread_sin;
        motion.spatial_cached = true;
        motion.cached_fixed_vel = fixed;
        motion.cached_zero_beyond_max = zero_beyond_max;
        motion.beyond_max_silent = false;
        motion.cached_global_tgen = generation;
        motion.cached_src_pos = pos;
        motion.listener_pose_version = listener.pose_version;
        motion.cached_comp_count = comp_count;
        motion.cached_blend = p.blend;
        motion.cached_spread = p.spread;
        motion.cached_doppler = p.doppler_level;
        motion.cached_zone_mix = p.zone_mix;
        motion.cached_min_dist = p.min_distance;
        motion.cached_max_dist = p.max_distance;
        motion.cached_rolloff = p.rolloff;
        motion.cached_vel_mode = p.velocity_mode;
        motion.cached_bypass_zones = s.bypass_reverb_zones;
        motion.cached_blend_curve = p.blend_curve.get();
        motion.cached_rolloff_curve = p.rolloff_curve.get();
        motion.cached_spread_curve = p.spread_curve.get();
        motion.cached_zone_curve = p.zone_curve.get();
    } else {
        motion = {};
    }
    if (!std::isfinite(attenuation)) attenuation = 1;
    if (!std::isfinite(doppler)) doppler = 1;
    // Linear through unity gain. The final 0.1 adds up to 10 dB (AudioRenderer).
    mix = s.bypass_reverb_zones || !std::isfinite(mix) ? 0 : std::clamp(mix, 0.f, 1.1f);
    const float send = mix <= 1 ? mix : std::pow(10.f, 5 * (mix - 1));
    const auto& old = source.spatial_pan;
    const float old_doppler = source.doppler;
    if (source.zone_send == send && source.attenuation == attenuation && old_doppler == doppler &&
        old.blend == pan.blend && old.left == pan.left && old.right == pan.right && old.spread == pan.spread) return;
    source.zone_send = send;
    source.spatial_pan = pan;
    source.attenuation = attenuation;
    source.doppler = doppler;
    // A muted or zero-volume looping source with no active one-shots and unchanged Doppler pitch
    // produces identically zero output regardless of pan/attenuation/zone_send; keeping the fields
    // updated above ensures any subsequent set_volume/set_mute/play_one_shot sends the current values.
    const bool audible_or_pitch_change =
        (old_doppler != doppler) || (!source.mute && source.volume > 0.0f) || g.mixer->has_active_oneshots(source);
    if (audible_or_pitch_change && (!starting || source.paused || g.mixer->is_playing(source))) g.mixer->update_params(source);
}

}  // namespace

void update_fixed(float dt) {
    if (!g.mixer || dt <= 0 || g_active_sources.empty()) return;
    for (auto* s : g_active_sources) {
        auto& m = s->motion;
        if (s->spatial_deferred || !m.fixed || !s->game_object) continue;
        if (auto* t = s->game_object->transform()) {
            const Vector3 pos = t->position();
            if (m.just_started) {
                // First fixed step after Play(): snap to post-spawn/teleport position with zero velocity.
                m.position = pos;
                m.velocity = {};
                m.just_started = false;
            } else {
                m.velocity = unity_math::scale(unity_math::sub(pos, m.position), 1 / dt);
                m.position = pos;
            }
        }
    }
}

void refresh_filters(GameObject* go) {
    if (!go || go->destroyed) return;
    const SourceFilters filters = filters_on(go);
    for (Component* c : go->components)
        if (auto* s = fast_object_cast<AudioSourceComponent>(c); s && !s->destroyed) sync_filters(s, filters);
}

SourceFilter::SourceFilter(ClassID id)
    : Behaviour(id, DeferRegister{}),
      cutoff(id == ClassID::AudioLowPassFilter ? lowpass_hz(5000.0f / 22000.0f) : 5000.0f) {
    register_object();
}

SourceFilter::~SourceFilter() {
    begin_destroy();
    if (!retired_) on_retire();
}

void SourceFilter::on_retire() {
    GameObject* go = game_object;
    Behaviour::on_retire();
    refresh_filters(go);
}

void SourceFilter::set_distortion(float level) {
    if (distortion == level) return;
    distortion = level;
    if (enabled) refresh_filters(game_object);
}

void SourceFilter::set_cutoff(float hz) {
    // Low-pass writes replace the curve with a single normalized key. High-pass stores the raw Hz.
    const float value = class_id == ClassID::AudioLowPassFilter ? lowpass_hz((hz - 10.0f) / 21990.0f) : hz;
    if (cutoff == value) return;
    cutoff = value;
    if (enabled) refresh_filters(game_object);
}

AudioSourceComponent::AudioSourceComponent() : Behaviour(ClassID::AudioSource, DeferRegister{}) {
    register_object();
    if (g_clip_tables_alive) {
        source_list_slot = int32_t(g_sources.size());
        g_sources.push_back(this);
    }
}

namespace {
void forget_awake(AudioSourceComponent* s) {
    if (!s->awake_queued || !g_clip_tables_alive) return;
    s->awake_queued = false;
    g_awake_queue.erase(std::remove(g_awake_queue.begin(), g_awake_queue.end(), s), g_awake_queue.end());
}
}  // namespace

void AudioSourceComponent::on_retire() {
    forget_awake(this);
    remove_active_source(this);
    remove_live_source(this);
    if (g.mixer) g.mixer->stop(source, true);
    Behaviour::on_retire();
}

AudioSourceComponent::~AudioSourceComponent() {
    begin_destroy();
    if (!retired_) {
        forget_awake(this);
        remove_active_source(this);
        remove_live_source(this);
        if (g.mixer) g.mixer->stop(source, true);
    }
}

bool started() { return g.mixer != nullptr; }

Mixer* mixer() {
    if (!g.tried) start();
    return g.mixer.get();
}

std::shared_ptr<const ClipAudio> clip_audio(AudioClip* clip) {
    if (!clip) return nullptr;
    auto it = g_clips.find(clip);
    if (it != g_clips.end()) return it->second;
    g_clip_reads++;
    std::shared_ptr<const ClipAudio> audio;
    if (clip->resource.empty()) {
        if (auto mit = g_fsb5_clip_meta.find(clip); mit != g_fsb5_clip_meta.end()) {
            Fsb5Sound s;
            std::string clip_name;
            bool async_payload = false;
            if (make_fsb5_clip_audio(mit->second.bank_path, mit->second.subsound_index, mit->second.stream, audio, s,
                                     clip_name, async_payload)) {
                g_clips[clip] = audio;
                if (s.codec == Codec::Vorbis) queue_vorbis_prewarm(s.channels, s.rate, s.vorbis_crc);
                if (async_payload && g.mixer) g.mixer->load_clip(audio, Mixer::LoadPriority::Background);
                return audio;
            }
            g_clips[clip] = nullptr;
            return nullptr;
        }
        RWARN("audio", "AudioClip '%s' has no audio data", clip->name.c_str());
        g_clips[clip] = audio;
        return audio;
    }
    LoadType load_type = LoadType(clip->load_type);
    if (load_type == LoadType::DecompressOnLoad && keep_compressed_audio()) load_type = LoadType::CompressedInMemory;
    const std::string path = resource_path(clip->resource.path);
    const uint64_t offset = clip->resource.offset, size = clip->resource.size;
    // Map Unity's AudioCompressionFormat + bits_per_sample when known (0 = PCM, 1 = Vorbis, 2 = ADPCM).
    Codec declared_codec = Codec::None;
    if (clip->compression_format == 0) {
        if (clip->bits_per_sample == 8) declared_codec = Codec::PCM8;
        else if (clip->bits_per_sample == 16) declared_codec = Codec::PCM16;
        else if (clip->bits_per_sample == 24) declared_codec = Codec::PCM24;
        else if (clip->bits_per_sample == 32) declared_codec = Codec::PCM32;
    } else if (clip->compression_format == 1) {
        declared_codec = Codec::Vorbis;
    } else if (clip->compression_format == 2) {
        declared_codec = Codec::IMAADPCM;
    }
    // If the clip came from a mounted or retired AssetBundle that owns the .resource stream,
    // bind the bundle EntryFile on the main thread (EntryFile holds a shared_ptr<Bundle> and
    // supports concurrent reads, so it stays valid across Unload(false) and replacement reloads).
    std::shared_ptr<SharedFile> bundle_shared;
    if (clip->resource_file && assets::is_open()) {
        if (std::unique_ptr<ser::IFile> bf = assets::db().open_bundle_stream(clip->resource_file, clip->resource.path)) {
            bundle_shared = std::make_shared<SharedFile>(std::move(bf));
        }
    }
    // Nothing is read here: the bank is opened and read where the clip is read (ClipAudio::read).
    audio = ClipAudio::deferred(
        clip->name, load_type, clip->channels, clip->frequency,
        int64_t(std::llround(double(clip->length) * double(clip->frequency))),
        [path, offset, size, bundle_shared](std::string* error, double* file_seconds) -> std::shared_ptr<Bytes> {
            const double t0 = now_seconds();
            std::shared_ptr<SharedFile> file = bundle_shared ? bundle_shared : shared_file(path);
            *file_seconds += now_seconds() - t0;  // a card access too
            if (!file) {
                *error = "cannot open " + path;
                return nullptr;
            }
            return std::make_shared<FileBytes>(file, offset, size);
        },
        declared_codec);
    // Where Unity reads a clip's data: a streaming clip's (its header and the start of its sound), one that
    // loads in the background, and (in real-time runs with a live loader, unless RADICAL_AUDIO_ASYNC_LAZY=0)
    // a lazy clip (RADICAL_AUDIO_PRELOAD=0 or preloadAudioData=false) load off the main thread: the mixer's
    // loader reads them when a voice of theirs is opened (or ahead: clip_loaded). Any other clip loads on the
    // main thread at its first use, and in frame-driven runs (a WAV or deterministic null) every clip does,
    // so the mix stays deterministic.
    // A loadInBackground clip loaded before the engine starts waits for it (clip_loaded): only then is it known
    // whether the run is frame-driven.
    const bool lazy_clip = !preload_audio_enabled() || !clip->preload_audio_data;
    const bool async_lazy = use_async_lazy(clip);
    const bool worker = ((load_type == LoadType::Streaming || clip->load_in_background) &&
                         !(g.mixer && g.frame_driven) && !(g.tried && !g.mixer)) ||
                        async_lazy;
    if (!worker) {
        static profile::Counter* const timed_loads = profile::counter("audio: clip read");
        profile::Scope timed(timed_loads);
        ClipAudio::ReadTimes t;
        const bool ok = audio->read(&t);
        // A real-time run's loader reads this one (streaming, loadInBackground, or lazy clip).
        if (g.off_main_excluded && g.mixer &&
            (load_type == LoadType::Streaming || clip->load_in_background || (lazy_clip && async_lazy_enabled())))
            player::timing::exclude_from_frame_work(t.seconds);
        g_frame.clip_reads++;
        g_frame.read_seconds += t.seconds;
        g_frame.file_seconds += t.file_seconds;
        if (trace())
            RLOG("audio", "trace: frame %d reads clip '%s' (%s, %s %d ch %d Hz, bank %llu bytes, %llu read ahead) on "
                 "the main thread in %.2f ms: the file's open and reads %.2f ms", frame_now(), clip->name.c_str(),
                 load_type_name(load_type), ok ? codec_name(audio->codec()) : "unreadable", audio->channels(),
                 audio->rate(), (unsigned long long)size, (unsigned long long)audio->read_ahead_bytes(),
                 t.seconds * 1000, t.file_seconds * 1000);
        if (!ok) audio = nullptr;  // plays nothing; the failure is kept (logged once, by read)
    }
    g_clips[clip] = audio;
    return audio;
}

MainCall::MainCall(bool play) : t0_(platform::now()), outer_(g_call_depth++ == 0) {
    if (play) g_frame.plays++;
}

MainCall::~MainCall() {
    g_call_depth--;
    if (outer_) g_frame.main_seconds += platform::now() - t0_;
}

FrameFigures take_frame() {
    FrameFigures f = g_frame;
    g_frame = FrameFigures();
    g_frame_no.store(frame_now() + 1, std::memory_order_relaxed);
    if (trace()) {
        std::vector<std::string> lines;
        {
            std::lock_guard<platform::Mutex> lock(g_trace_mutex);
            lines.swap(g_trace_lines);
        }
        for (const std::string& l : lines) RLOG("audio", "%s", l.c_str());
    }
    if (g.mixer) {
        g.mixer->take_worker(f.worker_reads, f.worker_opens, f.worker_seconds);
        f.primes = g.mixer->take_primes();
        f.waiting = g.mixer->waiting();
        const Mixer::MainOpens o = g.mixer->take_main_opens();
        f.opens += o.opens;  // with end_frame's, in a frame-driven null run
        f.open_seconds += o.seconds;
        f.file_seconds += o.file_seconds;
        int64_t delay = 0;
        g.mixer->take_starts(f.starts, delay);
        f.start_delay_max = double(delay) / double(g.mixer->rate());
        const OutputFigures o2 = take_output_figures();
        f.out_gaps = int(o2.gaps);
        f.out_gap_seconds = o2.gap_seconds;
        f.mix_max_seconds = o2.mix_max_seconds;
        f.mix_seconds = o2.mix_seconds;
    }
    return f;
}

bool clip_audio_read(const AudioClip* clip) { return g_clips.count(clip) != 0; }

size_t primes_waiting() { return g_prime_backlog.size() + g_background_primes.size(); }

uint64_t clip_audio_reads() { return g_clip_reads; }

void set_source_clip(AudioSourceComponent* s, AudioClip* clip) {
    if (!s || clip == s->clip) return;
    s->clip = clip;
    s->awake_touched = true;
    // A new clip starts from its beginning. Reset here, not only in Mixer::set_clip: that returns early while the
    // source has no clip data yet (a clone whose copied clip was never resolved), which would carry the old clip's
    // copied seek position over to the new one.
    s->source.start_frame = 0;
    Mixer* m = mixer();
    if (!m) return;
    // What the source played stops now, as Unity's does; the new clip's data waits for source_clip.
    m->set_clip(s->source, nullptr);
    s->clip_resolved = clip == nullptr;
}

const std::shared_ptr<const ClipAudio>& source_clip(AudioSourceComponent* s) {
    if (!s->clip_resolved) {
        s->clip_resolved = true;
        if (Mixer* m = mixer()) {
            // Preserve a cloned AudioSource's copied seek position across lazy clip attachment
            // (set_source_clip already resets start_frame to 0 when a clip changes).
            const int64_t saved_start = s->source.start_frame;
            m->set_clip(s->source, clip_audio(s->clip));
            if (saved_start > 0 && s->source.clip) m->set_position(s->source, saved_start);
        }
    }
    return s->source.clip;
}

void set_source_filters(AudioSourceComponent* s, float low_hz, float low_q, float high_hz, float high_q) {
    if (!s) return;
    auto hz = [](float v) { return std::isfinite(v) && v > 0 ? std::clamp(v, 10.0f, 22000.0f) : 0.0f; };
    auto q = [](float v) { return std::isfinite(v) ? std::clamp(v, 1.0f, 10.0f) : 1.0f; };
    s->port_filters.low_hz = hz(low_hz);
    s->port_filters.low_q = q(low_q);
    s->port_filters.high_hz = hz(high_hz);
    s->port_filters.high_q = q(high_q);
    sync_filters(s, filters_on(s->game_object));
}

void set_source_three_band_eq(AudioSourceComponent* s, ThreeBandEqParams eq) {
    if (!s) return;
    s->port_filters.eq = eq;
    sync_filters(s, filters_on(s->game_object));
}

void route_source(AudioSourceComponent* s) {
    if (!s || !g.mixer) return;
    add_active_source(s);
    s->spatial_deferred = false;
    // First play picks up scene and clone components in either attachment order.
    sync_filters(s, filters_on(s->game_object));
    sync_spatial(*s, s->spatial.spatial() ? active_listener() : Listener{}, 0, true);
    if (s->output_group_id == s->routed_group_id) return;
    s->routed_group_id = s->output_group_id;
    g.mixer->set_source_bus(s->source, bus_for_group(s->output_group_id), 1.0f);
}

void sync_source_spatial(AudioSourceComponent* s) {
    if (!s || !s->spatial_deferred || !g.mixer) return;
    s->spatial_deferred = false;
    s->motion.listener_id = 0;  // re-seed positions cleanly without a teleport Doppler spike
    if (s->spatial.spatial()) sync_spatial(*s, active_listener(), 0, true);
}

void stop_source(AudioSourceComponent* s) {
    if (!s) return;
    forget_awake(s);
    s->awake_touched = true;
    s->motion = {};
    s->spatial_deferred = false;
    s->source.attenuation = s->source.doppler = 1.0f;
    s->source.spatial_pan = {};
    remove_active_source(s);
    if (g.mixer) g.mixer->stop(s->source, true);
}

void note_awake(AudioSourceComponent* s) {
    if (!s || !s->play_on_awake || !s->enabled || s->awake_queued || s->destroying || s->destroyed ||
        !g_clip_tables_alive)
        return;
    s->awake_queued = true;
    s->awake_touched = false;
    g_awake_queue.push_back(s);
}

void update_frame(float delta_time, float unscaled_delta_time) {
    static profile::Counter* const prof_mixers = profile::counter("audio: update_mixers");
    static profile::Counter* const prof_zone = profile::counter("audio: sync_zone");
    static profile::Counter* const prof_active = profile::counter("audio: active_sources");
    static profile::Counter* const prof_awake = profile::counter("audio: awake_queue");
    {
        profile::Scope t(prof_mixers);
        update_mixers(delta_time, unscaled_delta_time);
    }
    if (g.mixer) g.mixer->flush_staged();  // the frame's bus effect edits, each whole
    if (g.mixer) {
        Listener listener;
        bool searched = false;
        {
            profile::Scope t(prof_zone);
            sync_zone(listener, searched);
        }
        if (!g_active_sources.empty()) {
            profile::Scope t(prof_active);
            g.mixer->begin_batch();
            for (size_t i = 0; i < g_active_sources.size();) {
                AudioSourceComponent* s = g_active_sources[i];
                if (!s->source.paused && !g.mixer->is_playing(s->source)) {
                    s->motion = {};
                    s->spatial_deferred = false;
                    s->source.attenuation = s->source.doppler = 1;
                    s->source.spatial_pan = {};
                    remove_active_source(s);
                    continue;
                }
                ++i;
                if (!s->spatial.spatial() && !s->motion.listener_id) continue;
                // A muted or zero-volume source with no active one-shots produces zero output;
                // defer 3D pan/attenuation/Doppler computation until it becomes audible again.
                if ((s->source.mute || s->source.volume <= 0.0f) && !g.mixer->has_active_oneshots(s->source)) {
                    s->spatial_deferred = true;
                    s->motion.spatial_cached = false;
                    continue;
                }
                if (!searched) {
                    listener = active_listener();
                    searched = true;
                }
                const bool was_deferred = s->spatial_deferred;
                if (was_deferred) {
                    s->spatial_deferred = false;
                    s->motion.listener_id = 0;
                }
                sync_spatial(*s, listener, (s->source.paused || was_deferred) ? 0 : unscaled_delta_time, was_deferred);
            }
            g.mixer->end_batch();
        }
    }
    // Play On Awake. Unity plays a source when it is added to the audio manager (created, enabled or activated);
    // scripts that then play, stop or reclip it override that, which awake_touched stands for here. The queue holds
    // only sources that woke since the last frame, so a frame where none did costs nothing.
    if (g_awake_queue.empty()) return;
    profile::Scope t_awake(prof_awake);
    std::vector<AudioSourceComponent*> wake;
    wake.swap(g_awake_queue);
    // In a fixed order, so a frame-driven run mixes the same way every time.
    std::sort(wake.begin(), wake.end(),
              [](const AudioSourceComponent* a, const AudioSourceComponent* b) { return a->instance_id < b->instance_id; });
    Mixer* m = nullptr;
    for (AudioSourceComponent* s : wake) {
        s->awake_queued = false;
        const bool play = !s->awake_touched && s->play_on_awake && s->clip && s->enabled && !s->destroying &&
                          !s->destroyed && s->game_object && !s->game_object->persistent_asset &&
                          s->game_object->active_in_hierarchy();
        s->awake_touched = false;
        if (!play) continue;
        if (!m && !(m = mixer())) continue;
        MainCall timed(true);
        route_source(s);
        source_clip(s);
        m->play(s->source);
    }
    // Keep capacity for the next group of sources, preserving any newly queued entries.
    wake.clear();
    if (g_awake_queue.empty()) wake.swap(g_awake_queue);
}

// preloadAudioData: the clip's data loads with it.
//
// A streaming clip's data is its bank's header and the start of its sound (the read-ahead): the stream's
// opening. Nothing is read at its load: on a PS Vita's card each read took about 5.7 ms, and T2D loads
// 930 streaming clips at start-up, 5.3 s before its first frame (t2d-radical docs/vita.md). It is primed
// instead (Mixer::prime_clip; mixer.h, "Priming"): read on the mixer's loader thread at low priority, once
// the engine has started, so that its first Play opens from memory. Before the engine starts it waits for
// it (the AudioClip, not its data: whether the run is frame-driven isn't known yet), and a frame-driven
// run (a WAV) doesn't prime, so its output doesn't move. A streaming clip without the flag is read at its
// first Play (or PlayOneShot, or AudioSource.time set on it), on the loader thread: assigning it to an
// AudioSource doesn't read it (set_source_clip).
//
// A clip that loads in the background (Unity's loadInBackground) is queued for the mixer's loader.
// Loading a clip doesn't start the audio engine (as on main): a frame-driven run starts its clock at the
// first audio call. A background clip loaded before the engine waits for it: then the loader reads it,
// or in a frame-driven run the engine's start does.
void clip_loaded(AudioClip* clip) {
    if (!clip || !clip->preload_audio_data || !preload_audio_enabled()) return;
    if (LoadType(clip->load_type) == LoadType::Streaming) {
        if (!priming() || clip->resource.empty()) return;
        if (!g.tried) g_background_primes.push_back(clip);
        else if (g.mixer && !g.frame_driven) queue_prime(clip);  // handed over at a frame's end (feed_primes)
        return;
    }
    std::shared_ptr<const ClipAudio> audio = clip_audio(clip);
    if (!audio || audio->state() != ClipAudio::State::Pending) return;
    if (g.mixer) g.mixer->load_clip(audio, Mixer::LoadPriority::Background);
    else if (!g.tried) g_background_loads.push_back(audio);
}

namespace {
int g_clip_forget_batch = 0;
std::vector<AudioClip*> g_clips_to_forget;
}  // namespace

void begin_clip_forget_batch() { g_clip_forget_batch++; }

void end_clip_forget_batch() {
    if (g_clip_forget_batch <= 0 || --g_clip_forget_batch > 0) return;
    std::vector<AudioClip*> clips;
    clips.swap(g_clips_to_forget);
    if (clips.empty() || !g_clip_tables_alive) return;
    std::sort(clips.begin(), clips.end(), std::less<AudioClip*>{});
    clips.erase(std::unique(clips.begin(), clips.end()), clips.end());
    const AudioClip* lo = clips.front();
    const AudioClip* hi = clips.back();
    const std::less<const AudioClip*> lt;
    auto gone = [&](const AudioClip* c) {
        return c && !lt(c, lo) && !lt(hi, c) &&
               std::binary_search(clips.begin(), clips.end(), const_cast<AudioClip*>(c), lt);
    };
    for (AudioSourceComponent* s : g_sources) {
        if (gone(s->clip)) {
            s->clip = nullptr;
            s->clip_resolved = true;
            if (g.mixer) g.mixer->set_clip(s->source, nullptr);
        }
    }
    if (!g_background_primes.empty()) {
        g_background_primes.erase(
            std::remove_if(g_background_primes.begin(), g_background_primes.end(), gone),
            g_background_primes.end());
    }
    if (!g_prime_backlog.empty()) {
        g_prime_backlog.erase(
            std::remove_if(g_prime_backlog.begin(), g_prime_backlog.end(), gone),
            g_prime_backlog.end());
    }
    std::vector<const ClipAudio*> dead_audio;
    for (AudioClip* clip : clips) {
        if (auto it = g_clips.find(clip); it != g_clips.end()) {
            if (it->second) {
                if (g.mixer) {
                    g.mixer->cancel_prewarm(it->second);
                    g.mixer->cancel_load(it->second);
                }
                if (!g_background_loads.empty()) dead_audio.push_back(it->second.get());
            }
            g_clips.erase(it);
        }
        g_owned_fsb5_clips.erase(clip);
        g_fsb5_clip_meta.erase(clip);
    }
    if (!dead_audio.empty() && !g_background_loads.empty()) {
        const std::less<const ClipAudio*> audio_lt;
        std::sort(dead_audio.begin(), dead_audio.end(), audio_lt);
        dead_audio.erase(std::unique(dead_audio.begin(), dead_audio.end()), dead_audio.end());
        g_background_loads.erase(
            std::remove_if(g_background_loads.begin(), g_background_loads.end(),
                           [&](const std::shared_ptr<const ClipAudio>& ca) {
                               return ca && std::binary_search(dead_audio.begin(), dead_audio.end(), ca.get(), audio_lt);
                           }),
            g_background_loads.end());
    }
}

void clip_gone(AudioClip* clip) {
    if (!clip || !g_clip_tables_alive) return;
    if (g_clip_forget_batch > 0) {
        g_clips_to_forget.push_back(clip);
        return;
    }
    for (AudioSourceComponent* s : g_sources) {
        if (s->clip == clip) {
            s->clip = nullptr;
            s->clip_resolved = true;
            if (g.mixer) g.mixer->set_clip(s->source, nullptr);
        }
    }
    g_background_primes.erase(std::remove(g_background_primes.begin(), g_background_primes.end(), clip),
                              g_background_primes.end());
    g_prime_backlog.erase(std::remove(g_prime_backlog.begin(), g_prime_backlog.end(), clip), g_prime_backlog.end());
    if (auto it = g_clips.find(clip); it != g_clips.end()) {
        if (it->second) {
            if (g.mixer) {
                g.mixer->cancel_prewarm(it->second);
                g.mixer->cancel_load(it->second);
            }
            if (!g_background_loads.empty()) {
                g_background_loads.erase(
                    std::remove(g_background_loads.begin(), g_background_loads.end(), it->second),
                    g_background_loads.end());
            }
        }
        g_clips.erase(it);
    }
    g_owned_fsb5_clips.erase(clip);
    g_fsb5_clip_meta.erase(clip);
}

bool load_clip_data(AudioClip* clip) {
    if (!clip) return false;
    auto data = clip_audio(clip);
    if (!data || data->state() == ClipAudio::State::Failed) return false;
    if (data->load_type() == LoadType::Streaming) {
        if (Mixer* m = mixer(); m && !g.frame_driven && m->has_loader()) return m->prewarm_stream(data);
        if (!data->ready() && !data->read()) return false;
        return true;
    }
    if (data->ready()) {
        if (data->codec() == Codec::Vorbis && data->vorbis_crc() != 0)
            queue_vorbis_prewarm(data->channels(), data->rate(), data->vorbis_crc());
        return true;
    }
    // Explicit loads wait even for lazy clips unless the asset requests background loading.
    if (clip->load_in_background) {
        if (Mixer* m = mixer()) {
            m->load_clip(data, Mixer::LoadPriority::Background);
            return data->state() != ClipAudio::State::Failed;
        }
    }
    return data->read();
}

bool unload_clip_data(AudioClip* clip) {
    if (!clip || !g_clip_tables_alive) return false;
    g_background_primes.erase(std::remove(g_background_primes.begin(), g_background_primes.end(), clip),
                              g_background_primes.end());
    g_prime_backlog.erase(std::remove(g_prime_backlog.begin(), g_prime_backlog.end(), clip), g_prime_backlog.end());
    std::shared_ptr<const ClipAudio> unloaded_data;
    if (auto it = g_clips.find(clip); it != g_clips.end()) {
        unloaded_data = std::move(it->second);
        g_clips.erase(it);
    }
    // Unity's AudioClip.UnloadAudioData() stops any AudioSource playing or paused on this clip and drops its
    // backing ClipAudio/Stream references while keeping AudioSource.clip assigned so later LoadAudioData/Play works.
    for (AudioSourceComponent* s : g_sources) {
        if (s->clip == clip || (unloaded_data && s->source.clip == unloaded_data)) {
            if (g.mixer) {
                g.mixer->stop(s->source, false);
                g.mixer->set_clip(s->source, nullptr);
            } else {
                s->source.clip.reset();
                s->source.stream.reset();
                s->source.active = false;
                s->source.paused = false;
                s->source.start_frame = 0;
            }
            if (s->clip == clip) s->clip_resolved = false;
        }
    }
    if (unloaded_data) {
        if (g.mixer) {
            g.mixer->cancel_prewarm(unloaded_data);
            g.mixer->stop_clip_voices(unloaded_data);
            g.mixer->cancel_load(unloaded_data);
        }
        if (!g_background_loads.empty()) {
            g_background_loads.erase(
                std::remove(g_background_loads.begin(), g_background_loads.end(), unloaded_data),
                g_background_loads.end());
        }
    }
    return true;
}

AudioDataLoadState clip_load_state(const AudioClip* clip) {
    if (!clip || !g_clip_tables_alive) return AudioDataLoadState::Unloaded;
    auto it = g_clips.find(clip);
    if (it == g_clips.end()) return AudioDataLoadState::Unloaded;
    const std::shared_ptr<const ClipAudio>& data = it->second;
    if (!data) {
        return (clip->resource.empty() && g_fsb5_clip_meta.find(clip) == g_fsb5_clip_meta.end())
                   ? AudioDataLoadState::Unloaded
                   : AudioDataLoadState::Failed;
    }
    switch (data->state()) {
        case ClipAudio::State::Failed: return AudioDataLoadState::Failed;
        case ClipAudio::State::Pending:
            if (g.mixer) {
                const Mixer::PrewarmStatus ps = g.mixer->prewarm_status(data);
                if (ps == Mixer::PrewarmStatus::Failed) return AudioDataLoadState::Failed;
                if (ps == Mixer::PrewarmStatus::Pending) return AudioDataLoadState::Loading;
            }
            if (data->load_queued()) return AudioDataLoadState::Loading;
            return AudioDataLoadState::Unloaded;
        case ClipAudio::State::Ready:
            if (data->load_type() == LoadType::Streaming && g.mixer) {
                const Mixer::PrewarmStatus ps = g.mixer->prewarm_status(data);
                if (ps == Mixer::PrewarmStatus::Failed) return AudioDataLoadState::Failed;
                if (ps == Mixer::PrewarmStatus::Pending) return AudioDataLoadState::Loading;
            }
            return AudioDataLoadState::Loaded;
    }
    return AudioDataLoadState::Unloaded;
}

AudioClip* create_fsb5_clip(const std::string& bank_path, int32_t subsound_index, bool stream) {
    std::shared_ptr<const ClipAudio> audio;
    Fsb5Sound s;
    std::string clip_name;
    bool async_payload = false;
    if (!make_fsb5_clip_audio(bank_path, subsound_index, stream, audio, s, clip_name, async_payload)) return nullptr;

    const LoadType load_type = stream ? LoadType::Streaming : LoadType::CompressedInMemory;
    auto* clip = new AudioClip();
    clip->name = clip_name;
    clip->hide_flags = 32;  // HideFlags.DontUnloadUnusedAsset: explicitly owned via release_fsb5_clip()
    clip->load_type = int32_t(load_type);
    clip->channels = s.channels;
    clip->frequency = s.rate;
    clip->length = s.rate > 0 ? float(double(s.samples) / double(s.rate)) : 0.0f;
    clip->bits_per_sample = s.codec == Codec::PCM8    ? 8
                            : s.codec == Codec::PCM16 ? 16
                            : s.codec == Codec::PCM24 ? 24
                            : (s.codec == Codec::PCM32 || s.codec == Codec::PCMFloat) ? 32
                                                                                      : 0;
    clip->compression_format = s.codec == Codec::Vorbis ? 1 : s.codec == Codec::IMAADPCM ? 2 : 0;
    clip->preload_audio_data = false;
    clip->load_in_background = async_payload;
    clip->set_samples(s.samples);
    g_owned_fsb5_clips.insert(clip);
    g_fsb5_clip_meta[clip] = Fsb5ClipMeta{bank_path, subsound_index, stream};
    g_clips[clip] = audio;
    if (s.codec == Codec::Vorbis) queue_vorbis_prewarm(s.channels, s.rate, s.vorbis_crc);
    if (async_payload) {
        // use_async_fsb5() guarantees g.mixer is live with a confirmed loader thread.
        g.mixer->load_clip(audio, Mixer::LoadPriority::Background);
    }
    return clip;
}

bool preopen_fsb5_bank(const std::string& name, size_t* header_bytes) {
    if (header_bytes) *header_bytes = 0;
    const std::string& streaming_dir = player::state.streaming_assets_path;
    if (streaming_dir.empty() || name.empty()) return false;
    const std::string data_dir = !player::state.data_path.empty() ? player::state.data_path
                                                                  : (assets::is_open() ? assets::db().data_dir() : "");
    std::string raw = streaming_dir;
    if (raw.back() != '/' && raw.back() != '\\') raw += '/';
    raw += name;
    // Only a name under StreamingAssets ("Ghost.bank", "Banks/Ghost.bank"): no "..", no absolute path.
    std::string rel;
    if (!bank_path_relative(raw, streaming_dir, rel)) return false;
    std::string err, matched;
    std::shared_ptr<const CachedFsb5Bank> bank = open_fsb5_bank_cached(raw, streaming_dir, data_dir, matched, &err);
    if (!bank) {
        RWARN("audio", "preopening bank '%s': %s", name.c_str(), err.c_str());
        return false;
    }
    if (header_bytes) *header_bytes = bank_header_bytes(*bank);
    for (const Fsb5Sound& s : bank->bank.sounds) {
        if (s.codec == Codec::Vorbis) queue_vorbis_prewarm(s.channels, s.rate, s.vorbis_crc);
    }
    return true;
}

void release_fsb5_clip(AudioClip* clip) {
    if (!clip || !g_clip_tables_alive) return;
    if (g_owned_fsb5_clips.erase(clip) == 0) return;
    retire_object(clip);  // freed at the next safe point (core/object.h): a source may still hold it this frame
}

void clear_fsb5_bank_cache() {
    std::lock_guard<platform::Mutex> lock(g_fsb5_banks_mutex);
    g_fsb5_banks.clear();
    g_fsb5_bank_paths.clear();
}

void set_fsb5_key(std::string_view key) {
    if (set_fsb5_decrypt_key(key)) clear_fsb5_bank_cache();
}

void end_frame(double dt) {
    if (!g.mixer) return;
    g.mixer->flush_staged();  // bus effect edits made after update_frame
    if (!g.frame_driven) {
        g.mixer->collect();
        feed_primes();
        // Decoded clips give their memory back when the C heap runs short (twice a second at 60 fps).
        static int frames = 0;
        if (++frames % 30 == 0) ClipAudio::evict_decoded_for_heap();
        return;
    }
    const double t0 = platform::now();
    // The frame's Play calls opened their streams on the main thread (the streamer's work in a real-time run). Their
    // figures go to this frame's record (take_frame); those the mix opens below are timed as part of the mix.
    if (g.off_main_excluded) {
        const Mixer::MainOpens o = g.mixer->take_main_opens();
        g_frame.opens += o.opens;
        g_frame.open_seconds += o.seconds;
        g_frame.file_seconds += o.file_seconds;
        player::timing::exclude_from_frame_work(o.seconds);
    }
    g.frame_time += dt;
    const int64_t target = int64_t(std::llround(g.frame_time * g.mixer->rate()));
    while (g.frames_fed < target) {
        const int n = int(std::min<int64_t>(target - g.frames_fed, 4096));
        g.mixer->render(g.buf.data(), n);
        g.output->write(g.buf.data(), n);
        g.frames_fed += n;
    }
    g.mixer->collect();
    if (g.off_main_excluded) player::timing::exclude_from_frame_work(platform::now() - t0);  // the output thread's mix
}

// The run's delays from a Play (or its scheduled time) to the voice's first sample, from the mixer's start records:
// the clips' first plays and the later ones, each in all and by codec format (PCM, Vorbis, other). With
// RADICAL_AUDIO_STARTS=1 (or RADICAL_AUDIO_TRACE=1) each voice too. Logged at shutdown, so the run's frames don't
// pay for the lines.
namespace {

void log_starts(const Mixer& m) {
    const std::vector<Mixer::StartRecord>& recs = m.start_records();
    if (recs.empty()) return;
    auto quantile = [](std::vector<double> v, double q) {
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, size_t(q * double(v.size() - 1) + 0.5))];
    };
    // A record without a delay sounded if the mixer says so: its delay was dropped (the ring was full), not waited for.
    auto lost = [&](const Mixer::StartRecord& r) { return r.delay_seconds < 0 && m.start_sounded(size_t(&r - recs.data())); };
    auto line = [&](const char* what, auto keep) {
        std::vector<double> d;
        size_t silent = 0, unknown = 0, cached = 0;
        for (const Mixer::StartRecord& r : recs) {
            if (!keep(r)) continue;
            if (r.delay_seconds >= 0) d.push_back(r.delay_seconds * 1000);
            else if (lost(r)) unknown++;
            else silent++;
            cached += r.start_cached;
        }
        if (d.empty() && !silent && !unknown) return;
        std::string rest;
        if (unknown) rest += ", " + std::to_string(unknown) + " sounded with their delay lost";
        if (silent) rest += ", " + std::to_string(silent) + " never sounded";
        if (d.empty()) {
            RLOG("audio", "starts, %s: none with a delay%s", what, rest.c_str());
            return;
        }
        RLOG("audio", "starts, %s: %zu sounded, delay p50 %.1f / p95 %.1f / max %.1f ms; %zu with their start in memory "
             "at the Play%s", what, d.size(), quantile(d, 0.5), quantile(d, 0.95), quantile(d, 1.0), cached, rest.c_str());
    };
    if (m.starts_unrecorded() || m.start_delays_lost())
        RLOG("audio", "starts: partial figures: the first %zu plays recorded, %llu later not; %llu delays lost (the "
             "mixer's ring was full; those plays sounded)", recs.size(), (unsigned long long)m.starts_unrecorded(),
             (unsigned long long)m.start_delays_lost());
    auto codec_of = [](const Mixer::StartRecord& r) {
        if (auto c = r.clip.lock()) return c->ready() ? c->codec() : Codec::None;
        return r.clip_codec;
    };
    auto is_pcm = [](Codec c) {
        return c == Codec::PCM8 || c == Codec::PCM16 || c == Codec::PCM24 || c == Codec::PCM32 || c == Codec::PCMFloat;
    };
    for (int first = 1; first >= 0; first--) {
        const char* kind = first ? "first plays" : "later plays";
        auto is = [first](const Mixer::StartRecord& r) { return r.first == bool(first); };
        line(kind, is);
        const std::string pcm = std::string(kind) + " of PCM clips";
        const std::string vorbis = std::string(kind) + " of Vorbis clips";
        const std::string other = std::string(kind) + " of other-codec clips";
        line(pcm.c_str(), [&](const Mixer::StartRecord& r) { return is(r) && is_pcm(codec_of(r)); });
        line(vorbis.c_str(), [&](const Mixer::StartRecord& r) { return is(r) && codec_of(r) == Codec::Vorbis; });
        line(other.c_str(), [&](const Mixer::StartRecord& r) {
            const Codec c = codec_of(r);
            return is(r) && c != Codec::None && !is_pcm(c) && c != Codec::Vorbis;
        });
    }
    static const bool each = [] {
        const char* v = std::getenv("RADICAL_AUDIO_STARTS");
        return (v && *v == '1') || trace();
    }();
    if (!each) return;
    for (const Mixer::StartRecord& r : recs)
        RLOG("audio", "start: '%s' %s%s%s at dspTime %.3f: %s; %s", r.clip_name.c_str(), r.first ? "first play" : "play",
             r.oneshot ? " (one-shot)" : "", r.scheduled ? " (scheduled)" : "", r.due,
             r.delay_seconds >= 0 ? (std::to_string(int(std::lround(r.delay_seconds * 1000))) + " ms").c_str()
             : lost(r)            ? "sounded, delay lost"
                                  : "never sounded",
             r.start_cached ? "its start in memory" : r.clip_ready ? "clip read, its start not in memory" : "clip not read");
}

void log_underruns(const Mixer& m) {
    if (!m.config().trace_underruns) return;
    const auto& rows = m.underrun_records();
    const auto& starts = m.start_records();
    RLOG("audio", "stream underruns: recorded=%zu dropped=%llu", rows.size(),
         (unsigned long long)(m.stats().underruns.load() - rows.size()));
    for (const auto& r : rows) {
        const char* clip = r.start ? starts[r.start - 1].clip_name.c_str() : "<unrecorded>";
        const char* owner = r.mixer_fills ? "mixer" : r.owner == Stream::Owner::MemWorker ? "memory" : "streamer";
        RLOG("audio", "stream underrun: dsp_frame=%lld dspTime=%.6f voice=%llu start=%u clip='%s' owner=%s "
             "rate=%d cursor=%lld missing_delta=%lld missing=%lld ring=%zu/%zu bus=%d dry_gain=%.7g "
             "seek=%u stream_start=%lld last_resync_dsp=%lld resync_available=%zu",
             (long long)r.dsp_frame, double(r.dsp_frame) / m.rate(), (unsigned long long)r.voice, r.start, clip, owner,
             r.clip_rate, (long long)r.cursor, (long long)r.missing_delta, (long long)r.missing,
             r.available, r.capacity, r.bus, r.dry_gain, r.seek, (long long)r.stream_start, (long long)r.last_resync_dsp,
             r.resync_available);
    }
}

}  // namespace

void set_fail_output_thread_start_for_tests(bool fail) {
    g_fail_output_thread_for_tests.store(fail, std::memory_order_release);
}

void shutdown() {
    if (g.mixer) {
        g.quit.store(true);
        g.thread.join();
        g.mixer->stop_workers();  // before the files, the clips and the trace they use go
        if (g.output) g.output->close();
        g.mixer->collect();
        log_starts(*g.mixer);
        log_underruns(*g.mixer);
        const Mixer::PrimeStats ps = g.mixer->prime_stats();
        if (ps.queued || !g_prime_backlog.empty())
            RLOG("audio", "primes: %llu queued, %llu primed (their start kept), %llu left for their first play (no room for "
                 "their start; %llu of them read to know it), %llu read for a play first, %llu left; the loader's reads "
                 "%.0f ms, its waits before them %.0f ms; read-ahead %.2f MiB, of it primes %.2f MiB%s",
                 (unsigned long long)ps.queued, (unsigned long long)ps.primed, (unsigned long long)ps.no_room,
                 (unsigned long long)ps.no_room_reads, (unsigned long long)ps.played_first,
                 (unsigned long long)(ps.queued - ps.primed - ps.no_room - ps.played_first), ps.seconds * 1000,
                 ps.gave_way_seconds * 1000, double(ClipAudio::read_ahead_used()) / (1024.0 * 1024.0),
                 double(ClipAudio::read_ahead_primed()) / (1024.0 * 1024.0),
                 g_prime_backlog.empty() ? "" : (", " + std::to_string(g_prime_backlog.size()) + " never queued").c_str());
        const Mixer::Stats& s = g.mixer->stats();
        RLOG("audio", "mixer: %llu blocks (dspTime %.3f s), %llu voices started, %llu ended, peak %llu at once, "
             "%llu underruns, %llu blocks over the real-voice limit, %llu stolen; longest start delay %.1f ms",
             (unsigned long long)s.blocks.load(), g.mixer->dsp_time(), (unsigned long long)s.voices_started.load(),
             (unsigned long long)s.voices_ended.load(), (unsigned long long)s.peak_voices.load(),
             (unsigned long long)s.underruns.load(), (unsigned long long)s.virtual_blocks.load(),
             (unsigned long long)s.stolen.load(), double(s.start_delay_max.load()) * 1000.0 / double(g.mixer->rate()));
        const DecodeTally& dt = decode_tally();
        if (dt.frames.load())
            RLOG("audio", "decoding: %llu compressed streams, %.1f s of audio decoded by the workers in %.0f ms, %.1f s of "
                 "it (%.1f%%) never played",
                 (unsigned long long)dt.streams.load(), double(dt.frames.load()) / 1e6, double(dt.ns.load()) / 1e6,
                 double(dt.unplayed.load()) / 1e6, 100.0 * double(dt.unplayed.load()) / double(dt.frames.load()));
        const OutputFigures o = output_totals();
        if (!g.frame_driven)
            RLOG("audio", "output: %llu grains, %llu after the device ran dry (%.1f ms of silence); longest mixer call %.2f ms, "
                 "mean %.3f ms over %llu calls; longest time between grains %.2f ms",
                 (unsigned long long)o.grains, (unsigned long long)o.gaps, o.gap_seconds * 1000, o.mix_max_seconds * 1000,
                 o.mixes ? o.mix_seconds * 1000 / double(o.mixes) : 0.0, (unsigned long long)o.mixes,
                 o.interval_max_seconds * 1000);
        uint64_t memory = 0, ahead = 0;
        size_t loaded = 0;
        for (auto& [clip, audio] : g_clips)
            if (audio && audio->ready()) memory += audio->memory_bytes(), ahead += audio->read_ahead_bytes(), loaded++;
        RLOG("audio", "clips: %zu with data, %.1f MiB of it in memory, %.1f MiB read ahead", loaded,
             double(memory) / (1024.0 * 1024.0), double(ahead) / (1024.0 * 1024.0));
        const ClipAudio::DecodeCacheFigures dc = ClipAudio::decode_cache_figures();
        RLOG("audio", "decoded once: %u clips, %.2f of %.2f MiB held, in %.1f ms; %u left out for the budget or the "
             "heap, %u failed, %u let go",
             dc.clips, double(dc.used_bytes) / (1024.0 * 1024.0), double(dc.budget_bytes) / (1024.0 * 1024.0),
             dc.seconds * 1000, dc.no_room, dc.failed, dc.evicted);
        const RingBufferPool::Stats rp = g.mixer->ring_pool_stats();
        const VorbisDspPoolStats vp = vorbis_dsp_pool_stats();
        if (rp.acquires || vp.acquires)
            RLOG("audio",
                 "pools: rings %llu/%llu hits (%llu returns, %llu full, %llu oversize); "
                 "vorbis dsp %llu/%llu hits (%llu returns, %llu evicted, %llu full, %llu failed)",
                 (unsigned long long)rp.hits, (unsigned long long)rp.acquires, (unsigned long long)rp.returns,
                 (unsigned long long)rp.dropped_full, (unsigned long long)rp.dropped_oversize,
                 (unsigned long long)vp.hits, (unsigned long long)vp.acquires, (unsigned long long)vp.returns,
                 (unsigned long long)vp.evicted, (unsigned long long)vp.dropped_full,
                 (unsigned long long)vp.dropped_failed);
        clear_vorbis_dsp_pool();
    }
    while (!g_owned_fsb5_clips.empty()) {
        auto it = g_owned_fsb5_clips.begin();
        AudioClip* c = *it;
        g_owned_fsb5_clips.erase(it);
        delete c;
    }
    g_fsb5_clip_meta.clear();
    g_pending_vorbis_prewarms.clear();
    set_fsb5_decrypt_key({});
    clear_fsb5_bank_cache();
    {
        std::lock_guard<platform::Mutex> lock(g_files_mutex);
        g_files.clear();
    }
}

MemoryStats memory_stats() {
    MemoryStats m;
    if (g_clip_tables_alive) {
        for (const auto& [clip, audio] : g_clips) {
            if (audio && audio->ready()) {
                m.clips_ready++;
                m.in_memory_bytes += audio->memory_bytes();
                m.read_ahead_bytes += audio->read_ahead_bytes();
            }
        }
        std::lock_guard<platform::Mutex> lock(g_fsb5_banks_mutex);
        m.fsb5_banks = g_fsb5_banks.size();
        for (const auto& [key, bank] : g_fsb5_banks)
            if (bank) m.fsb5_bank_bytes += bank_header_bytes(*bank);
    }
    m.reverb_bytes = Reverb::live_bytes();
    return m;
}

}  // namespace radical::audio
