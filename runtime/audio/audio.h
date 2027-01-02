// The audio engine as the player and the bindings see it: the output chosen by RADICAL_AUDIO,
// the mixer, AudioManager settings, the AudioSource component and each AudioClip's data.
//
//   RADICAL_AUDIO=device         the real device (the default, unless RADICAL_WINDOW is set to
//                                something other than normal: then null)
//   RADICAL_AUDIO=null           mix and discard; the DSP clock runs on the wall clock, or on the frames in a
//                                deterministic run (RADICAL_FIXED_DT)
//   RADICAL_AUDIO=wav:<path>     write the mix to a WAV file, fed by the frame loop
//   RADICAL_AUDIO=device-silent  test mode: opens the device muted and writes silence
//   RADICAL_AUDIO_IGNORE_DISABLE=1  ignore AudioManager.m_DisableAudio (for games that ship with Unity's
//                                   built-in audio disabled because they use third-party middleware such as FMOD;
//                                   setting RADICAL_AUDIO explicitly also overrides m_DisableAudio)
//   RADICAL_AUDIO_CLOCK=frames|realtime   who drives the mixer (default: frames for wav, and for null in a
//                                         deterministic run, so when a sound ends falls on the same frame every
//                                         run; realtime otherwise). A device always runs on its own clock.
//                                         A null output on the frames mixes, opens streams and reads the
//                                         loader's clips on the main thread; that time is left out of the
//                                         frame's work (frames.tsv work_ms), since a real-time run does it on
//                                         its own threads. The au_ columns still count the reads and opens.
//   RADICAL_AUDIO_RATE=<hz>      output rate where the output doesn't impose one (null, wav)
//   RADICAL_AUDIO_REAL_VOICES=<n>  override AudioManager real voice limit (1..512; Vita defaults to min(m_RealVoiceCount, 24))
//   RADICAL_AUDIO_PRIME=0        don't prime streaming clips with preloadAudioData (mixer.h, "Priming")
//   RADICAL_AUDIO_PRELOAD=0      disable eager AudioClip m_PreloadAudioData at scene load (clips load lazily on Play)
//   RADICAL_AUDIO_KEEP_COMPRESSED=1  keep DecompressOnLoad AudioClips compressed in memory (CompressedInMemory)
//                                    instead of expanding to PCM16 on load; keeps the decode-once PCM cache active
//                                    unless RADICAL_AUDIO_DECODE_CACHE=0 is also set
//   RADICAL_AUDIO_ASYNC_FSB5=0   read non-streaming CreateFsb5Clip subsounds synchronously on the main thread
//   RADICAL_AUDIO_ASYNC_LAZY=0   read lazy AudioClips (RADICAL_AUDIO_PRELOAD=0 or preloadAudioData=false)
//                                synchronously on the main thread
//   RADICAL_AUDIO_STARTS=1       log each voice's delay to its first sample at shutdown (the summary is
//                                always logged)
//   RADICAL_AUDIO_REVERB=full|off  bus reverbs (Radical.Audio.AddBusReverb) on, or off (their dry level only, no
//                                tail). Default: full; off on the PS Vita
//   RADICAL_AUDIO_DECODE_CACHE=<MiB>  the decode-once budget: a short compressed clip played again is decoded once,
//                                on the loader, and kept as 16-bit samples (ClipAudio::decode_once). Default 8
//                                (20 on PS Vita); 0 off
//   RADICAL_AUDIO_DECODE_SECONDS=<s>  the longest clip decoded once (default 3; 5.5 on PS Vita)
//   RADICAL_AUDIO_MEMORY_BUFFER_MS=<ms>  how far ahead a compressed clip in memory is decoded (real time: 1000, or
//                                500 on PS Vita; at least 250); a file's streams keep 3 s (1.5 s on PS Vita)
//   RADICAL_AUDIO_VORBIS_SHARED=0  each Vorbis decoder builds its own setup's codebook tables (decoder.cpp)
//
// The output opens lazily, on the first audio call. If the device can't open, the engine
// falls back to null, so dspTime keeps running and the game goes on.
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "audio/mixer.h"
#include "core/object.h"

namespace radical {
class AudioClip;
struct NativeAnimationCurve;
}

namespace radical::audio {

inline bool is_source_filter(ClassID id) {
    return id == ClassID::AudioLowPassFilter || id == ClassID::AudioHighPassFilter ||
           id == ClassID::AudioDistortionFilter;
}

class SourceFilter final : public Behaviour {
public:
    explicit SourceFilter(ClassID id);
    ~SourceFilter() override;
    void on_retire() override;
    void set_cutoff(float hz);
    void set_distortion(float level);
    float cutoff;
    float resonance = 1;
    float distortion = 0.5f;
};

// A filter was added, changed, enabled/disabled or removed.
void refresh_filters(GameObject* go);

// Defaults from a new Unity 2020 AudioReverbZone (Generic). Decay and delays use seconds, levels use mB.
struct ZoneSettings {
    float min_distance = 10, max_distance = 15;
    int32_t preset = 1, room = -1000, room_hf = -100, room_lf = 0;
    int32_t reflections = -2602, reverb = 200;
    float decay = 1.49f, ratio = .83f, early = .007f, late = .011f;
    float diffusion = 100, density = 100, hf_ref = 5000, lf_ref = 250;
};

class AudioReverbZone final : public Behaviour {
public:
    AudioReverbZone() : Behaviour(ClassID::AudioReverbZone) {}
    ZoneSettings settings;
};

struct SpatialSettings {
    float blend = 0, spread = 0, doppler_level = 1, zone_mix = 1;
    float min_distance = 1, max_distance = 500;
    int32_t rolloff = 0;  // AudioRolloffMode: logarithmic, linear, custom
    int32_t velocity_mode = 0;  // AudioVelocityUpdateMode: auto, fixed, dynamic
    // Shared by clones. Scalar writes replace the corresponding curve. Spread keys are turns.
    std::shared_ptr<const NativeAnimationCurve> blend_curve, rolloff_curve, spread_curve, zone_curve;
    bool spatial() const { return blend != 0 || blend_curve || zone_curve; }
};

struct SourceMotion {
    int32_t listener_id = 0;
    bool fixed = false;
    Vector3 position{}, velocity{}, listener_position{};
    // Spatial-sync cache: avoids recomputing distance/pan/attenuation/Doppler when neither
    // listener nor source Transform nor spatial settings changed and Doppler is settled at 1.
    bool spatial_cached = false;
    bool cached_fixed_vel = false;
    bool cached_zero_beyond_max = false;
    bool beyond_max_silent = false;
    bool just_started = false;
    uint64_t cached_global_tgen = 0;
    uint64_t listener_pose_version = 0;
    Vector3 cached_src_pos{};
    size_t cached_comp_count = 0;
    float cached_blend = 0, cached_spread = 0, cached_doppler = 1, cached_zone_mix = 1;
    float cached_min_dist = 1, cached_max_dist = 500;
    float cached_spread_eval = -1.0f, cached_spread_cos = 1.0f, cached_spread_sin = 0.0f;
    int32_t cached_rolloff = 0, cached_vel_mode = 0;
    bool cached_bypass_zones = false;
    const NativeAnimationCurve* cached_blend_curve = nullptr;
    const NativeAnimationCurve* cached_rolloff_curve = nullptr;
    const NativeAnimationCurve* cached_spread_curve = nullptr;
    const NativeAnimationCurve* cached_zone_curve = nullptr;
};

// The AudioSource component.
class AudioSourceComponent final : public Behaviour {
public:
    AudioSourceComponent();
    ~AudioSourceComponent() override;
    void on_retire() override;
    Source source;
    SourceFilters port_filters;  // per-source overrides for a port using pooled sources on one GameObject
    bool bypass_effects = false, bypass_listener_effects = false, bypass_reverb_zones = false;
    AudioClip* clip = nullptr;
    // Whether source.clip is `clip`'s data yet: set_source_clip leaves it to the source's first use.
    bool clip_resolved = true;
    SpatialSettings spatial;
    SourceMotion motion;
    // Play On Awake: the source plays when it becomes active and enabled (note_awake queues it, update_frame plays
    // it), unless a script played, stopped or reclipped it in that frame (Unity plays it at that moment, before them).
    bool play_on_awake = true;
    bool awake_queued = false;   // in the Play On Awake queue
    bool awake_touched = false;  // played, stopped or given a clip since it was queued
    // outputAudioMixerGroup: the AudioMixerGroup's instance id (0: none, straight to the listener), and the group the
    // source's bus was last set from (route_source).
    int32_t output_group_id = 0;
    int32_t routed_group_id = 0;
    // O(1) swap-and-pop slots in audio.cpp's dense live-source and active-source lists (-1: not listed).
    int32_t source_list_slot = -1;
    int32_t active_list_slot = -1;
    // True when per-frame 3D spatial sync was skipped while muted/zero-volume with no active one-shots.
    bool spatial_deferred = false;
};

// The mixer, starting the engine on first use. Null only if audio is disabled.
Mixer* mixer();
bool started();
// The clip's playable data, made on first use. A streaming clip's, one that loads in the background, and
// (in real-time runs with a live loader, unless RADICAL_AUDIO_ASYNC_LAZY=0) a lazy clip
// (RADICAL_AUDIO_PRELOAD=0 or preloadAudioData=false) are read later by the mixer's loader thread
// (ClipAudio::deferred; mixer.h, "Opening"): for a streaming clip, its FSB5 bank's header with the
// read-ahead. Any other is read here, the bank whole, as is every clip in frame-driven runs. Main thread
// only. Null if there is no data, or a read here failed, and that is kept: the game's data doesn't change
// while it runs, so a clip that failed is logged once and plays nothing, rather than reading the card again
// at every Play (a clip the loader fails to read is kept as failed the same way).
std::shared_ptr<const ClipAudio> clip_audio(AudioClip* clip);
// Whether clip_audio has made the clip's data (read it, or left it to the loader, or failed); and how many.
bool clip_audio_read(const AudioClip* clip);
uint64_t clip_audio_reads();
// AudioSource.clip (and .resource): the clip the source plays from now on. A different clip stops what
// the source plays (its one-shots go on), and its data isn't read here: source_clip reads it, at the
// source's first Play of it (or AudioSource.time set on it).
void set_source_clip(AudioSourceComponent* s, AudioClip* clip);
// The source's clip's data, read now if set_source_clip left it (clip_audio); also made the mixer's
// source's clip. Null with no clip, or one that can't be played. Main thread.
const std::shared_ptr<const ClipAudio>& source_clip(AudioSourceComponent* s);
// Routes the source into its outputAudioMixerGroup's bus (audio_mixer.h), made now if needed. Sources that never had a
// group keep the bus a port gave them (Radical.Audio.SetSourceBus). Called before a source plays, and when its group
// changes; does nothing before the engine has started (the first Play routes). Main thread.
void route_source(AudioSourceComponent* s);
// A zero cutoff restores that component filter, if any.
void set_source_filters(AudioSourceComponent* s, float low_hz, float low_q, float high_hz, float high_q);
void set_source_three_band_eq(AudioSourceComponent* s, ThreeBandEqParams eq);
// Flushes a deferred 3D spatial sync (e.g. when a muted or zero-volume playing source becomes audible).
void sync_source_spatial(AudioSourceComponent* s);
// Stops any active voice (main and one-shots), cancels queued Play On Awake, and clears spatial motion
// history when an AudioSource is disabled or its GameObject is deactivated. Main thread.
void stop_source(AudioSourceComponent* s);
// A source may have just woken (created, loaded, enabled, or its GameObject activated): with playOnAwake and
// enabled it is queued for update_frame, which plays it if it is still active, enabled, playOnAwake and untouched.
// Costs nothing for sources that never wake with playOnAwake. Main thread.
void note_awake(AudioSourceComponent* s);
// Sample physics-driven emitters once per fixed step, including catch-up steps.
void update_fixed(float delta_time);
// Once a frame on the main thread, after the scripts: advances the AudioMixers' snapshot transitions and plays the
// queued Play On Awake sources.
void update_frame(float delta_time, float unscaled_delta_time);
// Called when an AudioClip is loaded: with preloadAudioData, its data is loaded now (a streaming clip's is
// primed on the mixer's loader thread once the engine has started; audio.cpp, clip_loaded).
void clip_loaded(AudioClip* clip);
// UnityEngine.AudioDataLoadState values.
enum class AudioDataLoadState : int32_t { Unloaded = 0, Loading = 1, Loaded = 2, Failed = 3 };
// Explicit AudioClip.LoadAudioData(): loads non-streaming clips (async when loadInBackground) and pre-warms
// LoadType::Streaming clips asynchronously (read-ahead + Vorbis setup + compact prefilled Stream) in real-time runs.
bool load_clip_data(AudioClip* clip);
// Explicit AudioClip.UnloadAudioData(): drops any pre-warmed stream, queued load, and cached ClipAudio data so
// memory and read-ahead budget are reclaimed; loadState returns to Unloaded.
bool unload_clip_data(AudioClip* clip);
// AudioClip.loadState: reflects Unloaded, Loading (pending read or in-flight streaming pre-warm), Loaded, or Failed.
AudioDataLoadState clip_load_state(const AudioClip* clip);
// Called when an AudioClip is destroyed: removes it from the prime queues and the clip map. Main thread.
void clip_gone(AudioClip* clip);
// preloadAudioData streaming clips waiting to be handed to the mixer's loader (the probe's check). Main thread.
size_t primes_waiting();

// Creates a runtime AudioClip backed by `subsound_index` of an FSB5 or RIFF FEV/SND `.bank` file at
// `bank_path` (sandboxed to the game's StreamingAssets / data directories). Parses and caches the
// bank's FSB5 header table and resolved `(bank_path, streaming_dir, data_dir)` lookup once until
// clear_fsb5_bank_cache() is called; each clip reads or streams only its own subsound slice.
// Once the audio engine has started with a confirmed real-time loader thread (and unless
// RADICAL_AUDIO_ASYNC_FSB5=0), non-streaming clips defer only the payload read to the background
// loader at low priority (promoted on Play()); pre-start clips, frame-driven runs (such as
// RADICAL_AUDIO=wav:...), and startup-failure fallbacks always read synchronously via from_sound().
// Main thread only. Returns null on invalid path, parse error, or out-of-range index.
AudioClip* create_fsb5_clip(const std::string& bank_path, int32_t subsound_index, bool stream);
// Opens the bank `name` under StreamingAssets ("Ghost.bank") and parses its FSB5 header table into the cache
// create_fsb5_clip uses, as its first clip would; no sound data is read. The first-use list's preload calls it
// during a scene's load for the banks its routes first opened on a game frame. header_bytes: what the bank's
// header table holds in memory. False if the bank can't be opened or parsed (logged). Main thread.
bool preopen_fsb5_bank(const std::string& name, size_t* header_bytes = nullptr);
// Releases a runtime AudioClip created by create_fsb5_clip(), clearing its managed wrapper and
// dropping its ClipAudio reference. Safe to call with null or already-released pointers. Main thread.
void release_fsb5_clip(AudioClip* clip);
// Clears cached FSB5 bank path resolutions, header tables, and bank file handles (existing streaming
// clips and unread deferred clips retain their own SharedFile references until loaded or destroyed;
// non-streaming clips drop their deferred opener and release the bank handle once loaded). Main thread.
void clear_fsb5_bank_cache();
// Sets or clears (when empty) the optional FSB5 XOR+bit-reverse decryption key. Never logs or prints
// the key. Invalidates the cached FSB5 bank table whenever the key changes. Main thread.
void set_fsb5_key(std::string_view key);

// While a clip forget batch is open, clip_gone() only records retiring AudioClips; when the last batch closes,
// sources, prime queues, and background loads are swept once for all of them.
void begin_clip_forget_batch();
void end_clip_forget_batch();
struct ClipForgetBatch {
    explicit ClipForgetBatch(bool on) : on_(on) {
        if (on_) begin_clip_forget_batch();
    }
    ~ClipForgetBatch() {
        if (on_) end_clip_forget_batch();
    }
    ClipForgetBatch(const ClipForgetBatch&) = delete;
    ClipForgetBatch& operator=(const ClipForgetBatch&) = delete;
private:
    bool on_;
};

// Frame-driven runs: mixes the frame's share of samples (unscaled delta time). Call once per
// frame from the player loop; does nothing in real-time modes.
void end_frame(double unscaled_delta_time);
// Stops the output thread and closes the WAV file. Logs the mixer's counters.
void shutdown();
// Whether the mixer follows the frames (true) or the wall clock, for an output kind ("device", "device-silent",
// "null", "wav") and RADICAL_AUDIO_CLOCK's value ("" when unset): the defaults at the top of this file.
// `deterministic` is player::timing::deterministic().
bool frame_driven_clock(const std::string& kind, const std::string& clock, bool deterministic);
// Resolves the audio output kind ("device", "device-silent", "null", "wav") from AudioManager.m_DisableAudio and
// the RADICAL_AUDIO / RADICAL_WINDOW / RADICAL_AUDIO_IGNORE_DISABLE env values.
std::string resolve_output_kind(bool disable_audio, const std::string& audio_env, const std::string& window_env,
                                bool ignore_disable_env, std::string* wav_path_out = nullptr, bool log_warnings = false);

// Platform-specific audio decode cache, ring buffer, and real-voice cap defaults (desktop vs PS Vita).
struct PlatformAudioDefaults {
    double decode_cache_mib;
    double decode_seconds;
    int memory_buffer_ms;
    int stream_buffer_ms;
    int max_real_voices;  // 0 = no platform cap (honor AudioManager m_RealVoiceCount)
};
constexpr PlatformAudioDefaults kDesktopAudioDefaults{8.0, 3.0, 1000, 3000, 0};
constexpr PlatformAudioDefaults kVitaAudioDefaults{32.0, 5.5, 500, 1500, 24};
inline constexpr PlatformAudioDefaults default_audio_policy(bool vita
#if defined(__vita__)
                                                            = true
#else
                                                            = false
#endif
) {
    return vita ? kVitaAudioDefaults : kDesktopAudioDefaults;
}

struct ResolvedAudioPolicy {
    uint64_t decode_cache_bytes = 0;
    double decode_seconds = 0.0;
    int memory_buffer_ms = 0;
    int stream_buffer_ms = 0;
};
ResolvedAudioPolicy resolve_audio_policy(bool vita, bool frame_driven, const std::string& decode_cache_env,
                                         const std::string& decode_seconds_env, const std::string& memory_buffer_env,
                                         const std::string& stream_buffer_env, bool log_warnings = true);
// Tests: force the real-time output thread startup to fail in start().
void set_fail_output_thread_start_for_tests(bool fail);

struct MemoryStats {
    size_t clips_ready = 0;
    uint64_t in_memory_bytes = 0;
    uint64_t read_ahead_bytes = 0;
    size_t fsb5_banks = 0;
    uint64_t fsb5_bank_bytes = 0;  // the open banks' header tables (their sounds and seek tables)
    uint64_t reverb_bytes = 0;     // the bus reverbs' delay lines (none with RADICAL_AUDIO_REVERB=off)
};
MemoryStats memory_stats();

// What audio cost since the last take_frame, for frames.tsv (player/stats.h takes it once a frame).
// Every audio icall is timed on the main thread (two clock reads), so the figures are always there.
// RADICAL_AUDIO_TRACE=1 also logs each clip read and each stream opened, with the frame and where
// the time went.
struct FrameFigures {
    int plays = 0;             // Play, PlayDelayed, PlayScheduled and PlayOneShot calls
    int clip_reads = 0;        // clips whose data was read on the main thread (each clip's first use)
    int opens = 0;             // voices' streams opened on the main thread
    double main_seconds = 0;   // the main thread's time in audio icalls (the engine's start included)
    double start_seconds = 0;  // the engine's start: the output, its thread and the mixer (the first audio call)
    double read_seconds = 0;   // reading clips on the main thread: the file's open, the bank, decoding on load
    double open_seconds = 0;   // opening streams on the main thread: the decoder (and its Vorbis setup), the seek
                               // and the first part of the sound decoded
    double file_seconds = 0;   // of read_seconds and open_seconds, the file's open and reads
    int worker_reads = 0;      // clips read, and streams opened, on the streamer thread
    int worker_opens = 0;
    double worker_seconds = 0;  // the streamer's time on them
    int starts = 0;            // voices that started sounding
    double start_delay_max = 0;  // the longest delay among them, in seconds: from the Play call (its scheduled
                                 // time for PlayScheduled and PlayDelayed) to the voice's first output sample
    int waiting = 0;           // voices at the frame's end that were played and wait for their data
    int primes = 0;            // clips primed on the loader thread (preloadAudioData; Mixer::prime_clip)
    int out_gaps = 0;          // grains the output handed over after the device ran dry (output.h, OutputFigures)
    double out_gap_seconds = 0;  // the silence they made
    double mix_max_seconds = 0;  // the output thread's longest mixer call
    double mix_seconds = 0;      // and all its mixer calls' time
};
FrameFigures take_frame();

// Times an audio icall on the main thread (the outermost one: nested calls aren't counted twice).
class MainCall {
public:
    explicit MainCall(bool play = false);
    ~MainCall();
    MainCall(const MainCall&) = delete;
    MainCall& operator=(const MainCall&) = delete;

private:
    double t0_;
    bool outer_;
};

}  // namespace radical::audio

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(audio::AudioReverbZone, ClassID::AudioReverbZone);
RADICAL_OBJECT_CAST_CLASS_ID(audio::AudioSourceComponent, ClassID::AudioSource);
RADICAL_OBJECT_CAST_PRED(audio::SourceFilter, audio::is_source_filter);
}  // namespace radical
