#include "audio/audio.h"

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <future>
#include <string>
#include <unordered_map>
#include <utility>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "audio/output.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/platform.h"
#include "core/profile.h"
#include "player/player.h"
#include "serialize/io.h"

namespace radical::audio {

namespace {

namespace ser = serialize;

// AudioManager (globalgamemanagers, class 11): the fields the mixer uses.
struct AudioManagerData {
    float volume = 1;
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
        if (o.class_id == kAudioManagerClassId) {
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
    bool frame_driven = false;
    std::string mode;
    std::unique_ptr<Mixer> mixer;
    std::unique_ptr<Output> output;  // frame-driven runs; real-time outputs live on the thread
    platform::NativeThread thread;  // the output's; never runs managed code: not a GC thread on the Vita
    std::atomic<bool> quit{false};
    double frame_time = 0;
    int64_t frames_fed = 0;
    std::vector<float> buf;
    ~Engine() {
        quit.store(true);
        thread.join();
    }
};
Engine g;

std::unordered_map<const AudioClip*, std::shared_ptr<const ClipAudio>> g_clips;
uint64_t g_clip_reads = 0;
std::unordered_map<std::string, std::shared_ptr<SharedFile>> g_files;

FrameFigures g_frame;  // since the last take_frame; main thread
int g_call_depth = 0;  // MainCall nesting

bool trace() {
    static const bool on = [] {
        const char* v = std::getenv("RADICAL_AUDIO_TRACE");
        return v && *v == '1';
    }();
    return on;
}

int frame_now() { return int(player::state.frame_count); }

void start() {
    g.tried = true;
    const double t_start = platform::now();
    struct Timed {
        double t0;
        ~Timed() { g_frame.start_seconds += platform::now() - t0; }
    } timed{t_start};
    const AudioManagerData am = read_audio_manager();
    std::string spec = env("RADICAL_AUDIO");
    if (spec.empty()) {
        // A run nobody watches (agents, tests) is one nobody should hear: without an explicit
        // RADICAL_AUDIO, a window other than the normal one means null.
        const std::string window = env("RADICAL_WINDOW");
        spec = window.empty() || window == "normal" ? "device" : "null";
        if (spec == "null") RLOG("audio", "RADICAL_WINDOW=%s and no RADICAL_AUDIO: audio goes to null", window.c_str());
    }
    std::string wav_path;
    std::string kind = spec;
    if (spec.compare(0, 4, "wav:") == 0) {
        kind = "wav";
        wav_path = spec.substr(4);
    }
    if (kind != "device" && kind != "null" && kind != "wav" && kind != "device-silent") {
        RWARN("audio", "RADICAL_AUDIO=%s not understood; using null", spec.c_str());
        kind = "null";
    }
    if (am.disable_audio) {
        RLOG("audio", "AudioManager.m_DisableAudio is set: mixing to null");
        kind = "null";
    }
    const std::string clock = env("RADICAL_AUDIO_CLOCK");
    g.frame_driven = clock == "frames" || (clock.empty() && kind == "wav");
    if (g.frame_driven && (kind == "device" || kind == "device-silent")) {
        RWARN("audio", "RADICAL_AUDIO_CLOCK=frames needs null or wav output; using the real-time clock");
        g.frame_driven = false;
    }
    g.mode = kind;

    MixerConfig cfg;
    cfg.rate = 48000;
    if (am.sample_rate > 0) cfg.rate = am.sample_rate;
    if (int r = std::atoi(env("RADICAL_AUDIO_RATE").c_str()); r >= 8000 && r <= 192000) cfg.rate = r;
    cfg.block = am.dsp_buffer_size > 0 ? am.dsp_buffer_size : 1024;
    cfg.real_voices = am.real_voices > 0 ? am.real_voices : 32;
    cfg.virtual_voices = std::max(cfg.real_voices, am.virtual_voices > 0 ? am.virtual_voices : 512);
    cfg.frame_driven = g.frame_driven;

    auto make = [kind, wav_path]() -> std::unique_ptr<Output> {
        if (kind == "wav") return make_wav_output(wav_path);
        if (kind == "device") return make_device_output(false);
        if (kind == "device-silent") return make_device_output(true);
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
        // rate is the one the output ends up with.
        std::promise<std::pair<int, std::string>> rate_promise;
        std::promise<Mixer*> mixer_promise;
        std::future<std::pair<int, std::string>> rate_future = rate_promise.get_future();
        std::shared_future<Mixer*> mixer_future = mixer_promise.get_future().share();
        const int preferred = cfg.rate;
        const bool started = g.thread.start("radical_audio_out", [make, preferred, kind, rate_promise = std::move(rate_promise),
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
        });
        if (!started) {
            RERROR("audio", "no thread for the %s output: no audio", kind.c_str());
            g.mode = "none";
            return;
        }
        auto [rate, name] = rate_future.get();
        cfg.rate = rate;
        g.mode = name;
        g.mixer = std::make_unique<Mixer>(cfg);
        mixer_promise.set_value(g.mixer.get());
    }
    if (am.volume != 1.0f) g.mixer->set_listener_volume(am.volume);
    g.buf.resize(4096 * 2);
    if (trace())
        g.mixer->set_open_hook([](const OpenTimes& o) {
            RLOG("audio", "trace: frame %d opens '%s' at clip frame %lld on the %s thread: decoder %.2f ms, first %zu "
                 "frames %.2f ms; of it the file %.2f ms", frame_now(), o.clip ? o.clip->name().c_str() : "?",
                 (long long)o.frame, o.worker ? "streamer" : "main", o.decoder_seconds * 1000, o.frames,
                 o.fill_seconds * 1000, o.file_seconds * 1000);
        });
    RLOG("audio", "engine: output %s, %s clock, %d Hz stereo, DSP block %d, %d real / %d virtual voices%s%s; started in "
         "%.1f ms", g.mode.c_str(), g.frame_driven ? "frame-driven" : "real-time", cfg.rate, cfg.block, cfg.real_voices,
         cfg.virtual_voices, g.mode == "wav" ? ", file " : "", g.mode == "wav" ? wav_path.c_str() : "",
         (platform::now() - t_start) * 1000);
}

std::shared_ptr<SharedFile> shared_file(const std::string& stream_path) {
    const std::string name = ser::AssetDatabase::external_name(stream_path);
    std::string full = assets::db().data_dir();
    if (!full.empty() && full.back() != '/' && full.back() != '\\') full += '/';
    full += name;
    auto it = g_files.find(full);
    if (it != g_files.end()) return it->second;
    std::unique_ptr<ser::IFile> f = ser::default_file_system().open(full);
    if (!f) {
        RERROR("audio", "cannot open %s", full.c_str());
        return g_files[full] = nullptr;
    }
    return g_files[full] = std::make_shared<SharedFile>(std::move(f));
}

}  // namespace

AudioSourceComponent::AudioSourceComponent() : Behaviour(ClassID::AudioSource) {}

AudioSourceComponent::~AudioSourceComponent() {
    if (g.mixer) g.mixer->stop(source, true);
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
    static profile::Counter* const timed_loads = profile::counter("audio: clip bank header read");
    profile::Scope timed(timed_loads);
    const double t0 = platform::now();
    double opened = t0, file_seconds = 0;
    std::shared_ptr<const ClipAudio> audio;
    if (clip->resource.empty()) {
        RWARN("audio", "AudioClip '%s' has no audio data", clip->name.c_str());
    } else if (std::shared_ptr<SharedFile> file = shared_file(clip->resource.path)) {
        opened = platform::now();
        auto bank = std::make_shared<FileBytes>(file, clip->resource.offset, clip->resource.size);
        std::string error;
        audio = ClipAudio::load(clip->name, bank, LoadType(clip->load_type), &error, &file_seconds);
        if (!audio)
            RERROR("audio", "AudioClip '%s': %s", clip->name.c_str(), error.c_str());
        else if (audio->length() > 0 && clip->frequency > 0 &&
                 (audio->channels() != clip->channels || audio->rate() != clip->frequency))
            RWARN("audio", "AudioClip '%s': bank says %d ch %d Hz, clip says %d ch %d Hz", clip->name.c_str(),
                  audio->channels(), audio->rate(), clip->channels, clip->frequency);
    }
    const double t1 = platform::now();
    g_frame.clip_reads++;
    g_frame.read_seconds += t1 - t0;
    // The file's open is timed as the file's: it is a card access too.
    g_frame.file_seconds += file_seconds + (opened - t0);
    if (trace()) {
        static const char* const kLoad[] = {"decompress on load", "compressed in memory", "streaming"};
        RLOG("audio", "trace: frame %d reads clip '%s' (%s, %s %d ch %d Hz, bank %llu bytes) on the main thread in "
             "%.2f ms: the file's open %.2f ms, reads %.2f ms", frame_now(), clip->name.c_str(),
             clip->load_type >= 0 && clip->load_type <= 2 ? kLoad[clip->load_type] : "?",
             audio ? codec_name(audio->codec()) : "unreadable", audio ? audio->channels() : 0, audio ? audio->rate() : 0,
             (unsigned long long)clip->resource.size, (t1 - t0) * 1000, (opened - t0) * 1000,
             file_seconds * 1000);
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
    if (g.mixer) {
        const Mixer::MainOpens o = g.mixer->take_main_opens();
        f.opens = o.opens;
        f.open_seconds = o.seconds;
        f.file_seconds += o.file_seconds;
        int64_t delay = 0;
        g.mixer->take_starts(f.starts, delay);
        f.start_delay_max = double(delay) / double(g.mixer->rate());
    }
    return f;
}

bool clip_audio_read(const AudioClip* clip) { return g_clips.count(clip) != 0; }

uint64_t clip_audio_reads() { return g_clip_reads; }

void set_source_clip(AudioSourceComponent* s, AudioClip* clip) {
    if (!s || clip == s->clip) return;
    s->clip = clip;
    Mixer* m = mixer();
    if (!m) return;
    // What the source played stops now, as Unity's does; the new clip's data waits for source_clip.
    m->set_clip(s->source, nullptr);
    s->clip_resolved = clip == nullptr;
}

const std::shared_ptr<const ClipAudio>& source_clip(AudioSourceComponent* s) {
    if (!s->clip_resolved) {
        s->clip_resolved = true;
        if (Mixer* m = mixer()) m->set_clip(s->source, clip_audio(s->clip));
    }
    return s->source.clip;
}

// preloadAudioData: the clip's data loads with it. A streaming clip keeps none in memory: loading it
// reads its bank's header (a 4 KiB read at the clip's offset in the resource file) and nothing else,
// and that read waits for the clip's first Play (or PlayOneShot, or AudioSource.time set on it), on the
// main thread: assigning it to an AudioSource doesn't read it (set_source_clip). On a PS Vita's card each
// read took about 5.7 ms, and T2D loads 930 streaming clips at start-up: 5.3 s before its first frame
// (t2d-radical docs/vita.md).
void clip_loaded(AudioClip* clip) {
    if (clip && clip->preload_audio_data && LoadType(clip->load_type) != LoadType::Streaming) clip_audio(clip);
}

void end_frame(double dt) {
    if (!g.mixer) return;
    if (!g.frame_driven) {
        g.mixer->collect();
        return;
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
}

void shutdown() {
    if (!g.mixer) return;
    g.quit.store(true);
    g.thread.join();
    if (g.output) g.output->close();
    const Mixer::Stats& s = g.mixer->stats();
    RLOG("audio", "mixer: %llu blocks (dspTime %.3f s), %llu voices started, %llu ended, peak %llu at once, "
         "%llu underruns, %llu blocks over the real-voice limit, %llu stolen; longest start delay %.1f ms",
         (unsigned long long)s.blocks.load(), g.mixer->dsp_time(), (unsigned long long)s.voices_started.load(),
         (unsigned long long)s.voices_ended.load(), (unsigned long long)s.peak_voices.load(),
         (unsigned long long)s.underruns.load(), (unsigned long long)s.virtual_blocks.load(),
         (unsigned long long)s.stolen.load(), double(s.start_delay_max.load()) * 1000.0 / double(g.mixer->rate()));
    uint64_t memory = 0;
    size_t loaded = 0;
    for (auto& [clip, audio] : g_clips)
        if (audio) memory += audio->memory_bytes(), loaded++;
    RLOG("audio", "clips: %zu with data, %.1f MiB of it in memory", loaded, double(memory) / (1024.0 * 1024.0));
}

}  // namespace radical::audio
